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
#include <sys/socket.h>
#include <time.h>

#include "const.h"
#include "ds_tree.h"
#include "log.h"
#include "memutil.h"
#include "osn_mdns.h"
#include "osn_types.h"
#include "ovsdb_sync.h"
#include "ovsdb_table.h"
#include "ovsdb_update.h"
#include "schema.h"
#include "util.h"

#include "nm2.h"

/* Discovered_Service::protocol value for services found by this module */
#define NM2_MDNS_PROTOCOL "mdns"

/* In-memory copy of an MDNS_Service row, keyed by name (immutable in schema) */
struct nm2_mdns_service_cfg
{
    char sc_name[C_MAXPATH_LEN];                                       /* Friendly name of this service config */
    bool sc_enabled;                                                   /* Whether this service config is enabled */
    char sc_service_type[C_MAXPATH_LEN];                               /* Service type, e.g., "_http._tcp" */
    char sc_interface[C_IFNAME_LEN];                                   /* Network interface to use for this service */
    int sc_addr_family;                                                /* AF_INET, AF_INET6 or AF_UNSPEC for both */
    char sc_txt_filter[OSN_MDNS_TXT_FILTER_MAX][OSN_MDNS_TXT_KEY_LEN]; /* Optional TXT filter keys */
    int sc_txt_filter_len;                                             /* 0: report all TXT keys */

    osn_mdns_t *sc_mdns; /* OSN layer object */

    ds_tree_node_t sc_tnode;
};

/* A discovered service as reported in Discovered_Service,
 * keyed by (name, source, addr_family) of the OSN struct */
struct nm2_mdns_discovered_service
{
    struct osn_mdns_discovered_service ds_service;

    ds_tree_node_t ds_tnode;
};

/* Compare two discovered services by (name, source, addr_family)
 * The same service name could be discoverd by different sources (different interfaces) and
 * with multiple address families. */
static int nm2_mdns_discovered_service_cmp(const void *_a, const void *_b)
{
    const struct osn_mdns_discovered_service *a = _a;
    const struct osn_mdns_discovered_service *b = _b;
    int rc;

    rc = strcmp(a->ms_name, b->ms_name);
    if (rc != 0) return rc;

    rc = strcmp(a->ms_source, b->ms_source);
    if (rc != 0) return rc;

    return a->ms_addr_family - b->ms_addr_family;
}

/* The OVSDB tables handled here */
static ovsdb_table_t table_MDNS_Service;
static ovsdb_table_t table_Discovered_Service;

/* MDNS_Service configs, keyed by name */
static ds_tree_t service_cfgs = DS_TREE_INIT(ds_str_cmp, struct nm2_mdns_service_cfg, sc_tnode);

/* Services discovered by the configs above. Keyed by (name, source, addr_family) */
static ds_tree_t discovered_services =
        DS_TREE_INIT(nm2_mdns_discovered_service_cmp, struct nm2_mdns_discovered_service, ds_tnode);

/* Our service notification callback (called by OSN layer when a service is resolved or removed) */
static osn_mdns_service_notify_fn_t nm2_mdns_service_notify_fn;

/* Create a new (MDNS_Service) service configuration in our internal bookkeeping */
static struct nm2_mdns_service_cfg *nm2_mdns_cfg_new(const char *name)
{
    struct nm2_mdns_service_cfg *cfg;

    cfg = CALLOC(1, sizeof(*cfg));
    STRSCPY_WARN(cfg->sc_name, name);
    cfg->sc_addr_family = AF_UNSPEC;

    /* Create the OSN mDNS object for this service config */
    cfg->sc_mdns = osn_mdns_new(name);
    if (cfg->sc_mdns == NULL)
    {
        LOG(ERR, "nm2_mdns: %s: Error creating OSN mDNS object", name);
        FREE(cfg);
        return NULL;
    }

    if (!osn_mdns_notify_service_set(cfg->sc_mdns, nm2_mdns_service_notify_fn))
    {
        LOG(ERR, "nm2_mdns: %s: Error setting OSN mDNS service notification callback", name);
        osn_mdns_del(cfg->sc_mdns);
        FREE(cfg);
        return NULL;
    }

    ds_tree_insert(&service_cfgs, cfg, cfg->sc_name);

    return cfg;
}

/* Delete a (MDNS_Service) service configuration and its associated OSN mDNS object */
static bool nm2_mdns_cfg_del(struct nm2_mdns_service_cfg *cfg)
{
    bool rv = true;

    if (!osn_mdns_del(cfg->sc_mdns))
    {
        LOG(ERR, "nm2_mdns: %s: Error destroying OSN mDNS object", cfg->sc_name);
        rv = false;
    }

    ds_tree_remove(&service_cfgs, cfg);
    FREE(cfg);

    return rv;
}

/* Find a (MDNS_Service) service configuration by name */
static struct nm2_mdns_service_cfg *nm2_mdns_cfg_get(const char *name)
{
    return ds_tree_find(&service_cfgs, name);
}

static int nm2_mdns_addr_family_from_schemastr(const char *addr_family)
{
    if (strcmp(addr_family, "ipv4") == 0) return AF_INET;
    if (strcmp(addr_family, "ipv6") == 0) return AF_INET6;

    return AF_UNSPEC;
}

static const char *nm2_mdns_addr_family_to_str(int addr_family)
{
    switch (addr_family)
    {
        case AF_INET:
            return "ipv4";
        case AF_INET6:
            return "ipv6";
        default:
            return "any";
    }
}

/* Copy the MDNS_Service row to the in-memory config and push it to the OSN layer */
static bool nm2_mdns_cfg_set(struct nm2_mdns_service_cfg *cfg, const struct schema_MDNS_Service *conf)
{
    const char *txt_filter[OSN_MDNS_TXT_FILTER_MAX];
    bool rv = true;
    int i;

    cfg->sc_enabled = conf->enabled;
    STRSCPY_WARN(cfg->sc_service_type, conf->service_type);
    STRSCPY_WARN(cfg->sc_interface, conf->interface);
    cfg->sc_addr_family = conf->addr_family_exists ? nm2_mdns_addr_family_from_schemastr(conf->addr_family) : AF_UNSPEC;

    cfg->sc_txt_filter_len = 0;
    for (i = 0; i < conf->txt_filter_len && i < OSN_MDNS_TXT_FILTER_MAX; i++)
    {
        if (STRSCPY(cfg->sc_txt_filter[i], conf->txt_filter[i]) < 0)
        {
            LOG(ERR, "nm2_mdns: %s: TXT filter key too long: %s", cfg->sc_name, conf->txt_filter[i]);
            return false;
        }
        txt_filter[i] = cfg->sc_txt_filter[i];
        cfg->sc_txt_filter_len++;
    }

    /* Push the configuration to the OSN layer */
    rv &= osn_mdns_service_type_set(cfg->sc_mdns, cfg->sc_service_type);
    rv &= osn_mdns_interface_set(cfg->sc_mdns, cfg->sc_interface);
    rv &= osn_mdns_addr_family_set(cfg->sc_mdns, cfg->sc_addr_family);
    rv &= osn_mdns_txt_filter_set(cfg->sc_mdns, txt_filter, cfg->sc_txt_filter_len);

    return rv;
}

/* Apply the in-memory configuration to the OSN mDNS object */
static bool nm2_mdns_cfg_apply(struct nm2_mdns_service_cfg *cfg)
{
    if (!osn_mdns_enable_set(cfg->sc_mdns, cfg->sc_enabled))
    {
        LOG(ERR, "nm2_mdns: %s: Error %s OSN mDNS object", cfg->sc_name, cfg->sc_enabled ? "enabling" : "disabling");
        return false;
    }

    /* Apply the configuration to the OSN mDNS object */
    return osn_mdns_apply(cfg->sc_mdns);
}

/*
 * ===========================================================================
 *  Discovered services
 * ===========================================================================
 */

/* Where clause selecting the Discovered_Service row of a service: the table index */
static json_t *nm2_mdns_discovered_where(const struct osn_mdns_discovered_service *svc)
{
    return ovsdb_where_multi(
            ovsdb_where_simple(SCHEMA_COLUMN(Discovered_Service, name), svc->ms_name),
            ovsdb_where_simple(SCHEMA_COLUMN(Discovered_Service, source), svc->ms_source),
            ovsdb_where_simple(SCHEMA_COLUMN(Discovered_Service, protocol), NM2_MDNS_PROTOCOL),
            ovsdb_where_simple(
                    SCHEMA_COLUMN(Discovered_Service, addr_family),
                    nm2_mdns_addr_family_to_str(svc->ms_addr_family)),
            NULL);
}

/* Upsert a Discovered_Service OVSDB row for the given discovered service. */
static bool nm2_mdns_discovered_ovsdb_upsert(const struct osn_mdns_discovered_service *svc)
{
    struct schema_Discovered_Service row;
    int i;

    memset(&row, 0, sizeof(row));
    SCHEMA_SET_STR(row.name, svc->ms_name);
    SCHEMA_SET_STR(row.protocol, NM2_MDNS_PROTOCOL);
    SCHEMA_SET_STR(row.source, svc->ms_source);
    SCHEMA_SET_STR(row.interface, svc->ms_interface);
    SCHEMA_SET_STR(row.addr_family, nm2_mdns_addr_family_to_str(svc->ms_addr_family));
    SCHEMA_SET_STR_NONEMPTY(row.hostname, svc->ms_hostname);
    SCHEMA_SET_STR(row.address, FMT_osn_ipany_addr(svc->ms_address));
    SCHEMA_SET_INT(row.port, svc->ms_port);
    for (i = 0; i < svc->ms_txt_len; i++)
    {
        SCHEMA_KEY_VAL_APPEND(row.txt, svc->ms_txt[i].key, svc->ms_txt[i].value);
    }
    SCHEMA_SET_INT(row.last_seen, (int)svc->ms_last_seen);

    return ovsdb_table_upsert_where(&table_Discovered_Service, nm2_mdns_discovered_where(svc), &row, false);
}

/* Delete a Discovered_Service OVSDB row for a matching service */
static bool nm2_mdns_discovered_ovsdb_delete(const struct osn_mdns_discovered_service *svc)
{
    return ovsdb_table_delete_where(&table_Discovered_Service, nm2_mdns_discovered_where(svc)) >= 0;
}

/* Our OSN discovered service notification callback.
 * This function is called by the OSN layer whenever a service is resolved or removed.
 * It updates the in-memory view and the Discovered_Service table accordingly.
 */
static void nm2_mdns_service_notify_fn(enum osn_mdns_event event, const struct osn_mdns_discovered_service *svc)
{
    struct nm2_mdns_discovered_service *ds;

    ds = ds_tree_find(&discovered_services, svc);

    switch (event)
    {
        case OSN_MDNS_RESOLVED:
            LOG(INFO,
                "nm2_mdns: %s: Service resolved: name='%s' %s host=%s address=%s port=%d txt_entries=%d",
                svc->ms_source,
                svc->ms_name,
                nm2_mdns_addr_family_to_str(svc->ms_addr_family),
                svc->ms_hostname,
                FMT_osn_ipany_addr(svc->ms_address),
                svc->ms_port,
                svc->ms_txt_len);

            if (ds == NULL)
            {
                ds = CALLOC(1, sizeof(*ds));
                ds->ds_service = *svc;
                ds_tree_insert(&discovered_services, ds, &ds->ds_service);
            }
            else
            {
                ds->ds_service = *svc;
            }

            if (!nm2_mdns_discovered_ovsdb_upsert(svc))
            {
                LOG(ERR,
                    "nm2_mdns: %s: Error upserting Discovered_Service row: name='%s'",
                    svc->ms_source,
                    svc->ms_name);
            }
            break;

        case OSN_MDNS_REMOVED:
            LOG(INFO,
                "nm2_mdns: %s: Service removed: name='%s' %s",
                svc->ms_source,
                svc->ms_name,
                nm2_mdns_addr_family_to_str(svc->ms_addr_family));

            if (ds != NULL)
            {
                ds_tree_remove(&discovered_services, ds);
                FREE(ds);
            }

            if (!nm2_mdns_discovered_ovsdb_delete(svc))
            {
                LOG(ERR,
                    "nm2_mdns: %s: Error deleting Discovered_Service row: name='%s'",
                    svc->ms_source,
                    svc->ms_name);
            }
            break;
    }
}

/* Clear all discovered services from the OVSDB Discovered_Service table */
static void nm2_mdns_discovered_ovsdb_clear(void)
{
    json_t *where;
    int rc;

    where = ovsdb_where_simple(SCHEMA_COLUMN(Discovered_Service, protocol), NM2_MDNS_PROTOCOL);
    rc = ovsdb_table_delete_where(&table_Discovered_Service, where);
    if (rc < 0)
    {
        LOG(ERR, "nm2_mdns: Error deleting stale Discovered_Service rows");
    }
    else if (rc > 0)
    {
        LOG(INFO, "nm2_mdns: Removed %d stale Discovered_Service rows", rc);
    }
}

/*
 * OVSDB monitor update callback for MDNS_Service
 */
void callback_MDNS_Service(
        ovsdb_update_monitor_t *mon,
        struct schema_MDNS_Service *old,
        struct schema_MDNS_Service *new)
{
    struct nm2_mdns_service_cfg *cfg = NULL;

    (void)old;

    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
            LOG(INFO, "nm2_mdns: %s: MDNS_Service update: NEW row", new->name);

            if (nm2_mdns_cfg_get(new->name) != NULL)
            {
                LOG(WARN, "nm2_mdns: %s: A service config with the same name already exists. Ignoring.", new->name);
                return;
            }

            /* A brand new MDNS_Service config is being added */
            cfg = nm2_mdns_cfg_new(new->name);
            break;

        case OVSDB_UPDATE_MODIFY:
            LOG(INFO, "nm2_mdns: %s: MDNS_Service update: MODIFY row", new->name);

            /* Any services discovered with the previous config are reported as
             * removed by the OSN layer when the new config is applied */
            cfg = nm2_mdns_cfg_get(new->name);
            break;

        case OVSDB_UPDATE_DEL:
            LOG(INFO, "nm2_mdns: %s: MDNS_Service update: DELETE row", new->name);

            cfg = nm2_mdns_cfg_get(new->name);
            if (cfg == NULL)
            {
                LOG(ERR, "nm2_mdns: %s: Cannot delete service config: not found", new->name);
                return;
            }

            /* The OSN layer will report the services of this config as removed */
            if (!nm2_mdns_cfg_del(cfg))
            {
                LOG(ERR, "nm2_mdns: %s: Error deleting service config", new->name);
            }
            return;

        default:
            LOG(ERR, "nm2_mdns: Monitor update error.");
            return;
    }

    if (cfg == NULL)
    {
        LOG(ERR, "nm2_mdns: %s: Could not obtain service config handle", new->name);
        return;
    }

    /* Set the new configuration for this service: from schema to internal bookkeeping */
    if (!nm2_mdns_cfg_set(cfg, new))
    {
        LOG(ERR, "nm2_mdns: %s: Error setting mDNS service config, disabling", new->name);
        cfg->sc_enabled = false;
    }

    /* Apply the new configuration */
    if (!nm2_mdns_cfg_apply(cfg))
    {
        LOG(ERR, "nm2_mdns: %s: Error applying mDNS service config", new->name);
        return;
    }

    LOG(NOTICE,
        "nm2_mdns: %s: Applied config: enabled=%s, type=%s, interface=%s, addr_family=%s, txt_filter keys=%d",
        cfg->sc_name,
        cfg->sc_enabled ? "true" : "false",
        cfg->sc_service_type,
        cfg->sc_interface,
        nm2_mdns_addr_family_to_str(cfg->sc_addr_family),
        cfg->sc_txt_filter_len);
}

/* Initialize the NM2 mDNS module */
bool nm2_mdns_init(void)
{
    LOG(INFO, "nm2_mdns: Initializing MDNS_Service and Discovered_Service OVSDB handling");

    OVSDB_TABLE_INIT(MDNS_Service, name);
    OVSDB_TABLE_INIT(Discovered_Service, name);

    nm2_mdns_discovered_ovsdb_clear();

    OVSDB_TABLE_MONITOR(MDNS_Service, false);

    return true;
}

void nm2_mdns_fini(void)
{
    struct nm2_mdns_service_cfg *cfg;
    ds_tree_iter_t iter;

    /* When destroying the OSN objects, we  would first get notifications callback
     * about any matching discovered services being removed (and we will update
     * Discovered_Service table in the callback accordingly).
     */
    ds_tree_foreach_iter(&service_cfgs, cfg, &iter)
    {
        ds_tree_iremove(&iter);
        osn_mdns_del(cfg->sc_mdns);
        FREE(cfg);
    }
}

/* The OSN discovered service limits must match the Discovered_Service schema columns */
C_STATIC_ASSERT(
        OSN_MDNS_NAME_LEN == SCHEMA_COLUMN_SZ(Discovered_Service, name),
        "OSN_MDNS_NAME_LEN does not match Discovered_Service::name");
C_STATIC_ASSERT(
        OSN_MDNS_SOURCE_LEN == SCHEMA_COLUMN_SZ(Discovered_Service, source),
        "OSN_MDNS_SOURCE_LEN does not match Discovered_Service::source");
C_STATIC_ASSERT(
        OSN_MDNS_SOURCE_LEN == SCHEMA_COLUMN_SZ(MDNS_Service, name),
        "OSN_MDNS_SOURCE_LEN does not match MDNS_Service::name");
C_STATIC_ASSERT(
        sizeof(((struct osn_mdns_discovered_service *)NULL)->ms_interface)
                == SCHEMA_COLUMN_SZ(Discovered_Service, interface),
        "osn_mdns_discovered_service::ms_interface does not match Discovered_Service::interface");
C_STATIC_ASSERT(
        OSN_MDNS_HOSTNAME_LEN == SCHEMA_COLUMN_SZ(Discovered_Service, hostname),
        "OSN_MDNS_HOSTNAME_LEN does not match Discovered_Service::hostname");
C_STATIC_ASSERT(
        OSN_MDNS_TXT_MAX == ARRAY_LEN(((struct schema_Discovered_Service *)NULL)->txt),
        "OSN_MDNS_TXT_MAX does not match Discovered_Service::txt");
C_STATIC_ASSERT(
        OSN_MDNS_TXT_KEY_LEN == SCHEMA_COLUMN_SZ(Discovered_Service, txt_keys[0]),
        "OSN_MDNS_TXT_KEY_LEN does not match Discovered_Service::txt keys");
C_STATIC_ASSERT(
        OSN_MDNS_TXT_VALUE_LEN == SCHEMA_COLUMN_SZ(Discovered_Service, txt[0]),
        "OSN_MDNS_TXT_VALUE_LEN does not match Discovered_Service::txt values");

/* The OSN TXT filter limits must match the MDNS_Service::txt_filter schema column */
C_STATIC_ASSERT(
        OSN_MDNS_TXT_FILTER_MAX == ARRAY_LEN(((struct schema_MDNS_Service *)NULL)->txt_filter),
        "OSN_MDNS_TXT_FILTER_MAX does not match MDNS_Service::txt_filter");
C_STATIC_ASSERT(
        OSN_MDNS_TXT_KEY_LEN == SCHEMA_COLUMN_SZ(MDNS_Service, txt_filter[0]),
        "OSN_MDNS_TXT_KEY_LEN does not match MDNS_Service::txt_filter");
