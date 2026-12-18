/*
Copyright (c) 2015, Plume Design Inc. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
   1. Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
   2. Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
   3. Neither the name of the Plume Design Inc. nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL Plume Design Inc. BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <stdbool.h>
#include <string.h>

#include "const.h"
#include "ds_tree.h"
#include "log.h"
#include "memutil.h"
#include "osn_socks5_client.h"
#include "ovsdb_sync.h"
#include "ovsdb_table.h"
#include "ovsdb_update.h"
#include "schema.h"
#include "util.h"

#include "nm2.h"

/* In-memory copy of a SOCKS5_Config row, keyed by name */
struct nm2_socks5_client_cfg
{
    char s5c_name[OSN_SOCKS5_CLIENT_NAME_LEN];      /* Unique friendly instance name */
    osn_ipany_addr_t s5c_address;                   /* SOCKS5 proxy IPv4 or IPv6 address */
    int s5c_port;                                   /* SOCKS5 proxy port */
    enum osn_socks5_client_udp_relay s5c_udp_relay; /* UDP relay mode */
    char s5c_username[OSN_SOCKS5_CLIENT_CRED_LEN];  /* Optional username for SOCKS5 authentication */
    char s5c_password[OSN_SOCKS5_CLIENT_CRED_LEN];  /* Optional password for SOCKS5 authentication */
    int s5c_mark;                                   /* Socket mark on the connections to the proxy, 0: none */

    osn_socks5_client_t *s5c_socks5; /* OSN layer object */

    ds_tree_node_t s5c_tnode;
};

/* The OVSDB tables handled here */
static ovsdb_table_t table_SOCKS5_Config;
static ovsdb_table_t table_SOCKS5_State;

/* SOCKS5_Config configs, keyed by name */
static ds_tree_t socks5_client_cfgs = DS_TREE_INIT(ds_str_cmp, struct nm2_socks5_client_cfg, s5c_tnode);

/* Our status notification callback (called by OSN layer when a client status changes) */
static osn_socks5_client_notify_fn_t nm2_socks5_client_notify_fn;

/* Create a new (SOCKS5_Config) config in our internal bookkeeping */
static struct nm2_socks5_client_cfg *nm2_socks5_client_cfg_new(const char *name, const osn_ipany_addr_t *address)
{
    struct nm2_socks5_client_cfg *cfg;

    cfg = CALLOC(1, sizeof(*cfg));
    STRSCPY_WARN(cfg->s5c_name, name);

    /* Create the OSN SOCKS5 client object for this config */
    cfg->s5c_socks5 = osn_socks5_client_new(name, address);
    if (cfg->s5c_socks5 == NULL)
    {
        LOG(ERR, "nm2_socks5_client: %s: Error creating OSN SOCKS5 client object", name);
        FREE(cfg);
        return NULL;
    }

    if (!osn_socks5_client_notify_cb_set(cfg->s5c_socks5, nm2_socks5_client_notify_fn))
    {
        LOG(ERR, "nm2_socks5_client: %s: Error setting OSN SOCKS5 client status notification callback", name);
        osn_socks5_client_del(cfg->s5c_socks5);
        FREE(cfg);
        return NULL;
    }

    ds_tree_insert(&socks5_client_cfgs, cfg, cfg->s5c_name);

    return cfg;
}

/* Delete a (SOCKS5_Config) config and its associated OSN SOCKS5 client object. */
static bool nm2_socks5_client_cfg_del(struct nm2_socks5_client_cfg *cfg)
{
    bool rv = true;

    if (!osn_socks5_client_del(cfg->s5c_socks5))
    {
        LOG(ERR, "nm2_socks5_client: %s: Error destroying OSN SOCKS5 client object", cfg->s5c_name);
        rv = false;
    }

    /* The OSN object may report status stopped while being destroyed above,
     * so we should be removing the config from our bookkeeping only afterwards. */
    ds_tree_remove(&socks5_client_cfgs, cfg);
    FREE(cfg);

    return rv;
}

/* Find a (SOCKS5_Config) config by name */
static struct nm2_socks5_client_cfg *nm2_socks5_client_cfg_get(const char *name)
{
    return ds_tree_find(&socks5_client_cfgs, name);
}

static enum osn_socks5_client_udp_relay nm2_socks5_client_udp_relay_from_schemastr(const char *udp_relay)
{
    if (strcmp(udp_relay, "tcp") == 0) return OSN_SOCKS5_CLIENT_UDP_RELAY_TCP;

    return OSN_SOCKS5_CLIENT_UDP_RELAY_UDP;
}

static const char *nm2_socks5_client_udp_relay_to_str(enum osn_socks5_client_udp_relay udp_relay)
{
    return udp_relay == OSN_SOCKS5_CLIENT_UDP_RELAY_TCP ? "tcp" : "udp";
}

/* Parse the SOCKS5_Config address: a plain IPv4 or IPv6 address */
static bool nm2_socks5_client_address_parse(osn_ipany_addr_t *address, const char *name, const char *str)
{
    /* osn_ipany_addr_from_str() also accepts a prefix and IPv6 lifetimes, a proxy address should have neither */
    if (strpbrk(str, "/,") != NULL || !osn_ipany_addr_from_str(address, str))
    {
        LOG(ERR, "nm2_socks5_client: %s: Invalid proxy address: %s", name, str);
        return false;
    }

    return true;
}

/* Push the SOCKS5_Config row to the OSN layer and, if accepted, copy it to the in-memory config */
static bool nm2_socks5_client_cfg_set(
        struct nm2_socks5_client_cfg *cfg,
        const struct schema_SOCKS5_Config *conf,
        const osn_ipany_addr_t *address)
{
    int port = conf->port_exists ? conf->port : OSN_SOCKS5_CLIENT_DEF_PORT;
    enum osn_socks5_client_udp_relay udp_relay = conf->udp_relay_exists
                                                         ? nm2_socks5_client_udp_relay_from_schemastr(conf->udp_relay)
                                                         : OSN_SOCKS5_CLIENT_UDP_RELAY_UDP;
    const char *username = conf->username_exists ? conf->username : "";
    const char *password = conf->password_exists ? conf->password : "";
    int mark = conf->mark_exists ? conf->mark : 0;
    bool rv = true;

    /* Push the configuration to the OSN layer */
    rv &= osn_socks5_client_address_set(cfg->s5c_socks5, address);
    rv &= osn_socks5_client_port_set(cfg->s5c_socks5, port);
    rv &= osn_socks5_client_udp_relay_set(cfg->s5c_socks5, udp_relay);
    rv &= osn_socks5_client_user_pass_set(cfg->s5c_socks5, username, password);

    /* A refused mark is a config error: without it the proxy connections could loop into the tunnel: */
    if (!osn_socks5_client_mark_set(cfg->s5c_socks5, mark))
    {
        LOG(ERR, "nm2_socks5_client: %s: Mark %d is invalid or not supported by the backend", cfg->s5c_name, mark);
        rv = false;
    }

    /* At any osn set failure: the update is not applied, keep the cached config,
     * it will be reflected in what SOCKS5_State reports */
    if (!rv) return false;

    cfg->s5c_address = *address;
    cfg->s5c_port = port;
    cfg->s5c_udp_relay = udp_relay;
    STRSCPY_WARN(cfg->s5c_username, username);
    STRSCPY_WARN(cfg->s5c_password, password);
    cfg->s5c_mark = mark;

    return true;
}

/* Apply the in-memory configuration to the OSN SOCKS5 client object */
static bool nm2_socks5_client_cfg_apply(struct nm2_socks5_client_cfg *cfg)
{
    return osn_socks5_client_apply(cfg->s5c_socks5);
}

/*
 * ===========================================================================
 *  SOCKS5_State
 * ===========================================================================
 */

/* Upsert the SOCKS5_State row of a config
 *  - status based on the OSN layer,
 *  - the rest copied from the config */
static bool nm2_socks5_client_state_upsert(
        struct nm2_socks5_client_cfg *cfg,
        const struct osn_socks5_client_status_info *status)
{
    char *filter[] = {"-", SCHEMA_COLUMN(SOCKS5_State, name), NULL};
    struct schema_SOCKS5_State row;
    int rc;

    memset(&row, 0, sizeof(row));
    SCHEMA_SET_STR(row.name, cfg->s5c_name);
    SCHEMA_SET_STR_NONEMPTY(row.if_name, status->if_name);
    SCHEMA_SET_STR(row.status, osn_socks5_client_status_to_str(status->status));
    SCHEMA_SET_STR(row.address, FMT_osn_ipany_addr(cfg->s5c_address));
    SCHEMA_SET_INT(row.port, cfg->s5c_port);
    if (cfg->s5c_mark != 0) SCHEMA_SET_INT(row.mark, cfg->s5c_mark);

    /* 'name' is immutable in the schema: update without it, insert if no row exists */
    rc = ovsdb_table_update_simple_f(
            &table_SOCKS5_State,
            SCHEMA_COLUMN(SOCKS5_State, name),
            cfg->s5c_name,
            &row,
            filter);
    if (rc < 0) return false;
    if (rc > 0) return true;

    return ovsdb_table_insert(&table_SOCKS5_State, &row);
}

/* Delete the SOCKS5_State row for a given config name */
static bool nm2_socks5_client_state_delete(const char *name)
{
    return ovsdb_table_delete_simple(&table_SOCKS5_State, SCHEMA_COLUMN(SOCKS5_State, name), name) >= 0;
}

/* Clear all SOCKS5_State rows */
static void nm2_socks5_client_state_clear(void)
{
    int rc;

    rc = ovsdb_table_delete(&table_SOCKS5_State, NULL);
    if (rc < 0)
    {
        LOG(ERR, "nm2_socks5_client: Error deleting stale SOCKS5_State rows");
    }
    else if (rc > 0)
    {
        LOG(INFO, "nm2_socks5_client: Removed %d stale SOCKS5_State rows", rc);
    }
}

/* Our OSN status notification callback.
 *  - This function is called by the OSN layer whenever a SOCKS5 client status changes.
 */
static void nm2_socks5_client_notify_fn(const char *name, const struct osn_socks5_client_status_info *status)
{
    struct nm2_socks5_client_cfg *cfg;

    /* Retrieve the config associated with this status update */
    cfg = nm2_socks5_client_cfg_get(name);
    if (cfg == NULL)
    {
        LOG(WARN, "nm2_socks5_client: %s: Status report for an unknown config. Ignoring.", name);
        return;
    }

    LOG(INFO,
        "nm2_socks5_client: %s: Status changed: status=%s, if_name=%s",
        name,
        osn_socks5_client_status_to_str(status->status),
        status->if_name);

    if (status->status == OSN_SOCKS5_CLIENT_STATUS_STOPPED)
    {
        /* A stopped client should have no SOCKS5_State row */
        if (!nm2_socks5_client_state_delete(name))
        {
            LOG(ERR, "nm2_socks5_client: %s: Error deleting SOCKS5_State row", name);
        }
        return;
    }

    if (!nm2_socks5_client_state_upsert(cfg, status))
    {
        LOG(ERR, "nm2_socks5_client: %s: Error upserting SOCKS5_State row", name);
    }
}

/*
 * OVSDB monitor update callback for SOCKS5_Config
 *
 * Configs are tracked by 'name', which is immutable in the schema.
 *
 * Limitation: a row must NOT be deleted and another row with the same
 * name inserted in the same transaction. Monitor updates within a
 * transaction arrive in arbitrary order, so the NEW may be processed
 * before the DELETE and the new row would be ignored. Use an update, or
 * separate transactions, instead.
 */
void callback_SOCKS5_Config(
        ovsdb_update_monitor_t *mon,
        struct schema_SOCKS5_Config *old,
        struct schema_SOCKS5_Config *new)
{
    struct nm2_socks5_client_cfg *cfg = NULL;
    osn_ipany_addr_t address;

    (void)old;

    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
            LOG(INFO, "nm2_socks5_client: %s: SOCKS5_Config update: NEW row", new->name);

            if (nm2_socks5_client_cfg_get(new->name) != NULL)
            {
                LOG(WARN, "nm2_socks5_client: %s: A config with the same name already exists. Ignoring.", new->name);
                return;
            }

            if (!nm2_socks5_client_address_parse(&address, new->name, new->address)) return;

            cfg = nm2_socks5_client_cfg_new(new->name, &address);
            break;

        case OVSDB_UPDATE_MODIFY:
            LOG(INFO, "nm2_socks5_client: %s: SOCKS5_Config update: MODIFY row", new->name);

            /* Anything invalid after a MODIFY, leave the current config in place */
            if (!nm2_socks5_client_address_parse(&address, new->name, new->address)) return;

            cfg = nm2_socks5_client_cfg_get(new->name);

            /* This covers the case where the row was malformed on NEW.
             * The next valid MODIFY creates the cfg handle. */
            if (cfg == NULL) cfg = nm2_socks5_client_cfg_new(new->name, &address);
            break;

        case OVSDB_UPDATE_DEL:
            LOG(INFO, "nm2_socks5_client: %s: SOCKS5_Config update: DELETE row", new->name);

            cfg = nm2_socks5_client_cfg_get(new->name);
            if (cfg == NULL)
            {
                LOG(ERR, "nm2_socks5_client: %s: Cannot delete config: not found", new->name);
                return;
            }

            if (!nm2_socks5_client_cfg_del(cfg))
            {
                LOG(ERR, "nm2_socks5_client: %s: Error deleting config", new->name);
            }
            return;

        default:
            LOG(ERR, "nm2_socks5_client: Monitor update error.");
            return;
    }

    if (cfg == NULL)
    {
        LOG(ERR, "nm2_socks5_client: %s: Could not obtain config handle", new->name);
        return;
    }

    /* Set the new configuration: from schema to internal bookkeeping and the OSN layer */
    if (!nm2_socks5_client_cfg_set(cfg, new, &address))
    {
        LOG(ERR, "nm2_socks5_client: %s: Error setting SOCKS5 config", new->name);
        return;
    }

    /* Apply the new configuration */
    if (!nm2_socks5_client_cfg_apply(cfg))
    {
        LOG(ERR, "nm2_socks5_client: %s: Error applying SOCKS5 config", new->name);
        return;
    }

    LOG(NOTICE,
        "nm2_socks5_client: %s: Applied config: address=" PRI_osn_ipany_addr
        ", port=%d, udp_relay=%s, auth=%s, mark=%d",
        cfg->s5c_name,
        FMT_osn_ipany_addr(cfg->s5c_address),
        cfg->s5c_port,
        nm2_socks5_client_udp_relay_to_str(cfg->s5c_udp_relay),
        cfg->s5c_username[0] != '\0' ? "yes" : "no",
        cfg->s5c_mark);
}

/* Initialize the NM2 SOCKS5 client module */
bool nm2_socks5_client_init(void)
{
    LOG(INFO, "nm2_socks5_client: Initializing SOCKS5_Config and SOCKS5_State OVSDB handling");

    OVSDB_TABLE_INIT(SOCKS5_Config, name);
    OVSDB_TABLE_INIT(SOCKS5_State, name);

    nm2_socks5_client_state_clear();

    /* Excluding other_config from monitoring for now, as it is currently not used */
    OVSDB_TABLE_MONITOR_F(SOCKS5_Config, C_VPACK("-", SCHEMA_COLUMN(SOCKS5_Config, other_config)));

    return true;
}

void nm2_socks5_client_fini(void)
{
    struct nm2_socks5_client_cfg *cfg;
    ds_tree_iter_t iter;

    /* Destroying the OSN objects reports them as stopped and the status
     * callback removes their SOCKS5_State rows, so the configs stay registered
     * until then. */
    ds_tree_foreach_iter(&socks5_client_cfgs, cfg, &iter)
    {
        osn_socks5_client_del(cfg->s5c_socks5);
        ds_tree_iremove(&iter);
        FREE(cfg);
    }
}

/* The OSN limits must match the schema columns */
C_STATIC_ASSERT(
        OSN_SOCKS5_CLIENT_NAME_LEN == SCHEMA_COLUMN_SZ(SOCKS5_Config, name),
        "OSN_SOCKS5_CLIENT_NAME_LEN does not match SOCKS5_Config::name");
C_STATIC_ASSERT(
        OSN_SOCKS5_CLIENT_CRED_LEN == SCHEMA_COLUMN_SZ(SOCKS5_Config, username),
        "OSN_SOCKS5_CLIENT_CRED_LEN does not match SOCKS5_Config::username");
C_STATIC_ASSERT(
        OSN_SOCKS5_CLIENT_CRED_LEN == SCHEMA_COLUMN_SZ(SOCKS5_Config, password),
        "OSN_SOCKS5_CLIENT_CRED_LEN does not match SOCKS5_Config::password");
C_STATIC_ASSERT(
        sizeof(((struct osn_socks5_client_status_info *)NULL)->if_name) == SCHEMA_COLUMN_SZ(SOCKS5_State, if_name),
        "osn_socks5_client_status_info::if_name does not match SOCKS5_State::if_name");
