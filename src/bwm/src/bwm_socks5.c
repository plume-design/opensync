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

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "const.h"
#include "ds_tree.h"
#include "kconfig.h"
#include "log.h"
#include "memutil.h"
#include "ovsdb_sync.h"
#include "ovsdb_table.h"
#include "ovsdb_update.h"
#include "schema.h"
#include "util.h"

#include "bwm_ppline.h"
#include "bwm_socks5.h"

/* Discovered_Service::protocol of the services we care about */
#define BWM_SOCKS5_SERVICE_PROTOCOL "mdns"

/* Discovered_Service::txt key/value advertising a SOCKS5 backup proxy */
#define BWM_SOCKS5_SERVICE_TXT_KEY   "backupMode"
#define BWM_SOCKS5_SERVICE_TXT_VALUE "socks5"

/* Discovered_Service::txt key with the priority of a SOCKS5 backup proxy: a higher number is a higher priority */
#define BWM_SOCKS5_SERVICE_TXT_PRIORITY_KEY "priority"

/* Name prefix of the SOCKS5_Config rows (and their SOCKS5_State rows) owned by BWM */
#define BWM_SOCKS5_CLIENT_PREFIX "bwm."

/* Firewall mark on the connections of the proxy clients to their proxy servers.
 * When the backup is engaged, a policy routing rule matching this firewall mark
 * makes sure the traffic is not re-routed back into the proxy client interface
 * to prevent looping.
 */
#define BWM_SOCKS5_CLIENT_FWMARK 437

/* An "active" SOCKS5_State::status of a proxy client, i.e. the client is
 * able to reach (and authenticate to) the SOCKS5 proxy server.
 */
#define BWM_SOCKS5_STATE_STATUS_ACTIVE "active"

/* Connectivity_Check::status of a failed main Internet link */
#define BWM_SOCKS5_CC_STATUS_FAILED "nok"

/* Wifi_Inet_Config::if_type of the SOCKS5 proxy client interface */
#define BWM_SOCKS5_UPLINK_IF_TYPE "tunnel"

/* IPv6 over the SOCKS5 backup: when 0, IPv6 is disabled on the backup pipeline
 * and no IPv6 address is set on the proxy client interface.
 *
 * TODO: This should eventually be made a Kconfig knob (but only when we have a
 * way of dynamically detecting IPv6 connectivity working over the backup link)
 */
#define BWM_SOCKS5_BACKUP_IPV6 0

/* SOCKS5 backup configuration: the socks5 relevant part of a Backup_WAN_Policy row */
struct socks5_backup
{
    /* Friendly name of this SOCKS5 backup */
    char name[SCHEMA_COLUMN_SZ(Backup_WAN_Policy, name)];

    bool enabled;

    /* Discovered_Service::source to match for discovered LAN SOCKS5 proxy services */
    char mdns_source[SCHEMA_COLUMN_SZ(Backup_WAN_Policy, discovery_service)];

    /* Connectivity_Check row name to use for main Internet link health evaluation.
     *   - If not set: the traffic is never switched over to a backup. */
    char connectivity_check[SCHEMA_COLUMN_SZ(Backup_WAN_Policy, connectivity_check)];

    /* Optional username and password for SOCKS5 proxy auth */
    char username[SCHEMA_COLUMN_SZ(Backup_WAN_Policy, username)];
    char password[SCHEMA_COLUMN_SZ(Backup_WAN_Policy, password)];

    /* Proxy clients are being configured for the matching services */
    bool applied;

    /* The connectivity check reports the main Internet link as failed */
    bool main_link_failed;

    /* Pipeline of the backup uplink: non-NULL while the backup is engaged, i.e.
     * the traffic is switched over to the interface of a selected proxy client */
    bwm_ppline_t *ppline;
};

/* A discovered SOCKS5 backup proxy service:
 *   - a Discovered_Service row that passed bwm_socks5_service_filter(), keyed by row uuid
 */
struct bwm_socks5_service
{
    struct schema_Discovered_Service ss_row;

    /* Name of the SOCKS5_Config row configured for this service, empty if none */
    char ss_client_name[SCHEMA_COLUMN_SZ(SOCKS5_Config, name)];

    ds_tree_node_t ss_tnode;
};

/* State of a proxy client configured by us: a "bwm." SOCKS5_State row, keyed by name */
struct bwm_socks5_state
{
    struct schema_SOCKS5_State st_row;

    ds_tree_node_t st_tnode;
};

/* The OVSDB tables handled here */
static ovsdb_table_t table_Discovered_Service;
static ovsdb_table_t table_SOCKS5_Config;
static ovsdb_table_t table_SOCKS5_State;
static ovsdb_table_t table_Connectivity_Check;

/* There can only be either 0 or 1 SOCKS5 backup configuration */
static socks5_backup_t *socks5_backup;

/* The services and states are tracked.
 *  - socks5_services: tracks discovered SOCKS5 services
 *  - socks5_states: tracks the state of configured SOCKS5 proxy clients
 */
static ds_tree_t socks5_services = DS_TREE_INIT(ds_str_cmp, struct bwm_socks5_service, ss_tnode);
static ds_tree_t socks5_states = DS_TREE_INIT(ds_str_cmp, struct bwm_socks5_state, st_tnode);

/*
 * ===========================================================================
 *  Discovered SOCKS5 backup proxy services
 * ===========================================================================
 */

/* Is this row a usable SOCKS5 backup proxy service discovered by mDNS?
 *
 * Whether it was discovered by the configured mDNS source is not checked
 * here, see bwm_socks5_service_is_selected(). */
static bool bwm_socks5_service_filter(const struct schema_Discovered_Service *row)
{
    if (strcmp(row->protocol, BWM_SOCKS5_SERVICE_PROTOCOL) != 0) return false;

    /* Most important filter: The TXT record contains "backupMode"="socks5" */
    if (strcmp(SCHEMA_KEY_VAL(row->txt, BWM_SOCKS5_SERVICE_TXT_KEY), BWM_SOCKS5_SERVICE_TXT_VALUE) != 0) return false;

    if (row->port < 1 || row->port > 65535)
    {
        LOG(WARN, "bwm_socks5: %s: Ignoring SOCKS5 backup proxy service with invalid port %d", row->name, row->port);
        return false;
    }

    return true;
}

/* Should a proxy client be configured for this service? */
static bool bwm_socks5_service_is_selected(const socks5_backup_t *self, const struct bwm_socks5_service *service)
{
    if (self == NULL || !self->applied) return false;

    /* The mDNS source must match to be selected */
    return strcmp(service->ss_row.source, self->mdns_source) == 0;
}

/*
 * ===========================================================================
 *  SOCKS5 proxy clients: one SOCKS5_Config row per selected service
 * ===========================================================================
 */

/* Does another service use the same proxy client (SOCKS5_Config row)? */
static bool bwm_socks5_proxy_client_is_shared(const struct bwm_socks5_service *service)
{
    struct bwm_socks5_service *other;

    ds_tree_foreach (&socks5_services, other)
    {
        if (other != service && strcmp(other->ss_client_name, service->ss_client_name) == 0) return true;
    }

    return false;
}

/* Delete the SOCKS5_Config row of this service, if any */
static bool bwm_socks5_proxy_client_delete(struct bwm_socks5_service *service)
{
    if (service->ss_client_name[0] == '\0') return true;

    /* A replacement row (same client name, new uuid) already took the client over */
    if (bwm_socks5_proxy_client_is_shared(service))
    {
        LOG(INFO, "bwm_socks5: %s: Proxy client taken over by another service, not deleting", service->ss_client_name);
        service->ss_client_name[0] = '\0';
        return true;
    }

    if (ovsdb_table_delete_simple(&table_SOCKS5_Config, SCHEMA_COLUMN(SOCKS5_Config, name), service->ss_client_name)
        < 0)
    {
        LOG(ERR, "bwm_socks5: %s: Error deleting SOCKS5_Config row", service->ss_client_name);
        return false;
    }

    LOG(INFO, "bwm_socks5: %s: Deleted proxy client", service->ss_client_name);
    service->ss_client_name[0] = '\0';

    return true;
}

/* Upsert the SOCKS5_Config row of this service */
static bool bwm_socks5_proxy_client_configure(socks5_backup_t *self, struct bwm_socks5_service *service)
{
    char *filter[] = {"-", SCHEMA_COLUMN(SOCKS5_Config, name), NULL};
    const struct schema_Discovered_Service *ds = &service->ss_row;
    struct schema_SOCKS5_Config row;
    char name[sizeof(row.name)];
    int rc;

    /* Construct the name as "bwm.<addr_family>.<service_name>".
     *   - The address family is part of the name: a service is (could be)
     *     discovered once per address family
     */
    rc = snprintf(name, sizeof(name), BWM_SOCKS5_CLIENT_PREFIX "%s.%s", ds->addr_family, ds->name);
    if (rc >= (int)sizeof(name))
    {
        LOG(ERR, "bwm_socks5: %s: Service name too long for a SOCKS5_Config name, no proxy client", ds->name);
        bwm_socks5_proxy_client_delete(service);
        return false;
    }

    /* The service row changed its name or address family: drop the client with the old name */
    if (strcmp(service->ss_client_name, name) != 0)
    {
        /* On failure keep the old name, so that the old client is not forgotten */
        if (!bwm_socks5_proxy_client_delete(service)) return false;
    }

    memset(&row, 0, sizeof(row));
    SCHEMA_SET_STR(row.name, name);
    SCHEMA_SET_STR(row.address, ds->address);
    SCHEMA_SET_INT(row.port, ds->port);
    SCHEMA_SET_STR(row.udp_relay, "udp");
    SCHEMA_SET_INT(row.mark, BWM_SOCKS5_CLIENT_FWMARK);
    if (self->username[0] != '\0')
    {
        SCHEMA_SET_STR(row.username, self->username);
        SCHEMA_SET_STR(row.password, self->password);
    }

    /* 'name' is immutable in the schema: update without it, insert if no row exists */
    rc = ovsdb_table_update_simple_f(&table_SOCKS5_Config, SCHEMA_COLUMN(SOCKS5_Config, name), name, &row, filter);
    if (rc < 0 || (rc == 0 && !ovsdb_table_insert(&table_SOCKS5_Config, &row)))
    {
        LOG(ERR, "bwm_socks5: %s: Error upserting SOCKS5_Config row", name);
        return false;
    }

    STRSCPY(service->ss_client_name, name);

    LOG(INFO,
        "bwm_socks5: %s: Configured proxy client: address=%s, port=%d, auth=%s",
        name,
        ds->address,
        ds->port,
        self->username[0] != '\0' ? "yes" : "no");

    return true;
}

/* Configure or delete the proxy client of a single service */
static void bwm_socks5_proxy_client_sync(socks5_backup_t *self, struct bwm_socks5_service *service)
{
    if (bwm_socks5_service_is_selected(self, service))
    {
        bwm_socks5_proxy_client_configure(self, service);
    }
    else
    {
        bwm_socks5_proxy_client_delete(service);
    }
}

/* Bring the proxy clients of all services in line with the SOCKS5 backup configuration */
static void bwm_socks5_proxy_client_sync_all(socks5_backup_t *self)
{
    struct bwm_socks5_service *service;

    /* Delete first: a deselected and a selected service may share the client name */
    ds_tree_foreach (&socks5_services, service)
    {
        if (!bwm_socks5_service_is_selected(self, service)) bwm_socks5_proxy_client_delete(service);
    }

    ds_tree_foreach (&socks5_services, service)
    {
        if (bwm_socks5_service_is_selected(self, service)) bwm_socks5_proxy_client_configure(self, service);
    }
}

/* Delete all "bwm." SOCKS5_Config rows, also the untracked ones: left behind by a
 * previous BWM instance or by a failed delete */
static void bwm_socks5_proxy_client_delete_stale(void)
{
    struct schema_SOCKS5_Config *rows;
    int count;
    int i;

    rows = ovsdb_table_select_where(&table_SOCKS5_Config, NULL, &count);

    for (i = 0; i < count; i++)
    {
        /* BWM_SOCKS5_CLIENT_PREFIX in the name tells us if this was the row we configured. */
        if (strncmp(rows[i].name, BWM_SOCKS5_CLIENT_PREFIX, strlen(BWM_SOCKS5_CLIENT_PREFIX)) != 0) continue;

        LOG(INFO, "bwm_socks5: %s: Deleting stale SOCKS5_Config row", rows[i].name);
        if (ovsdb_table_delete_simple(&table_SOCKS5_Config, SCHEMA_COLUMN(SOCKS5_Config, name), rows[i].name) < 0)
        {
            LOG(ERR, "bwm_socks5: %s: Error deleting stale SOCKS5_Config row", rows[i].name);
        }
    }

    FREE(rows);
}

static void bwm_socks5_proxy_client_delete_all(void)
{
    struct bwm_socks5_service *service;

    ds_tree_foreach (&socks5_services, service)
    {
        bwm_socks5_proxy_client_delete(service);
    }

    bwm_socks5_proxy_client_delete_stale();
}

/*
 * ===========================================================================
 *  Backup engagement: switching the traffic over to a proxy client
 * ===========================================================================
 */

/* Has the associated proxy client evaluated its SOCKS5 proxy server as "active" ? */
static bool bwm_socks5_state_is_active(const struct bwm_socks5_state *state)
{
    return strcmp(state->st_row.status, BWM_SOCKS5_STATE_STATUS_ACTIVE) == 0;
}

/* Priority advertised (in the TXT record) by the specified service.
 *   -  0 (the lowest) is returned if priority missing or invalid */
static long bwm_socks5_service_priority(const struct bwm_socks5_service *service)
{
    const char *str = SCHEMA_KEY_VAL(service->ss_row.txt, BWM_SOCKS5_SERVICE_TXT_PRIORITY_KEY);
    long priority;
    char *end;

    errno = 0;
    priority = strtol(str, &end, 10);
    if (end == str || *end != '\0' || errno == ERANGE || priority < 0) return 0;

    return priority;
}

/*
 * Compare priority of 2 services by address families.
 *
 * A service (with the same name) may be advertised on both IPv4 and IPv6.
 * We currently prefer IPv4.
 *
 * Returns 1 if a is preferred, -1 if b is preferred, 0 if equal. */
static int bwm_socks5_addr_family_cmp(const struct bwm_socks5_service *a, const struct bwm_socks5_service *b)
{
    bool a_ipv4 = strcmp(a->ss_row.addr_family, "ipv4") == 0;
    bool b_ipv4 = strcmp(b->ss_row.addr_family, "ipv4") == 0;

    return (int)a_ipv4 - (int)b_ipv4;
}

/* Find the state of the active proxy client configured for the highest priority service */
static struct bwm_socks5_state *bwm_socks5_get_active_highest_prio(void)
{
    struct bwm_socks5_service *selected_service = NULL;
    struct bwm_socks5_state *selected = NULL;
    struct bwm_socks5_service *service;
    struct bwm_socks5_state *state;
    long selected_priority = 0;
    long priority;

    /* Iterate over all services to find the active proxy client with the highest priority */
    ds_tree_foreach (&socks5_services, service)
    {
        // This service proxy client "state" must be active to be considered
        state = ds_tree_find(&socks5_states, service->ss_client_name);
        if (state == NULL || !bwm_socks5_state_is_active(state)) continue;

        priority = bwm_socks5_service_priority(service);

        if (selected == NULL || priority > selected_priority
            || (priority == selected_priority && bwm_socks5_addr_family_cmp(service, selected_service) > 0))
        {
            selected_service = service;
            selected = state;
            selected_priority = priority;
        }
    }

    return selected;
}

/* Is the backup engaged on a proxy client that is still active? */
static bool bwm_socks5_engaged_proxy_is_active(socks5_backup_t *self)
{
    struct bwm_socks5_state *state;

    if (self->ppline == NULL) return false;

    ds_tree_foreach (&socks5_states, state)
    {
        if (!bwm_socks5_state_is_active(state)) continue;

        if (strcmp(state->st_row.if_name, bwm_ppline_if_name_get(self->ppline)) == 0) return true;
    }

    return false;
}

/* Switch the traffic over to the "active" proxy client of the highest priority service */
/*
 * Set the static addresses of the SOCKS5 tunnel interface:
 *  - IPv4: <CONFIG_MANAGER_BWM_SOCKS5_IP4_ADDR_PREF>.1/32
 *  - IPv6: ULA, interface identifier from the IPv4 address: fd00::<ipv4>/128
 */
static bool bwm_socks5_ppline_addr_set(bwm_ppline_t *ppline)
{
    osn_ip_addr_t ip4;
    osn_ip6_addr_t ip6 = OSN_IP6_ADDR_INIT;

    if (!osn_ip_addr_from_str(&ip4, CONFIG_MANAGER_BWM_SOCKS5_IP4_ADDR_PREF ".1/32"))
    {
        LOG(ERR, "bwm_socks5: Invalid IPv4 address prefix: " CONFIG_MANAGER_BWM_SOCKS5_IP4_ADDR_PREF);
        return false;
    }

    if (!bwm_ppline_set_static_address_ipv4(ppline, ip4))
    {
        return false;
    }

    if (BWM_SOCKS5_BACKUP_IPV6)
    {
        ip6.ia6_addr.s6_addr[0] = 0xfd;
        memcpy(&ip6.ia6_addr.s6_addr[12], &ip4.ia_addr, sizeof(ip4.ia_addr));
        ip6.ia6_prefix = 128;

        return bwm_ppline_set_static_address_ipv6(ppline, ip6);
    }

    return true;
}

static bool bwm_socks5_engage_backup(socks5_backup_t *self)
{
    struct bwm_socks5_state *selected_proxy;

    /* Select the active proxy client of the highest priority service */
    selected_proxy = bwm_socks5_get_active_highest_prio();
    if (selected_proxy == NULL)
    {
        LOG(INFO, "bwm_socks5: %s: Cannot engage backup: no active proxy client", self->name);
        return false;
    }

    /* The backup pipeline runs on the interface the proxy client created.
     *  - Thus we inherently currently only supports SOCKS5 proxy clients implemented
     *    with (tunnel) interfaces. Check if the client is reporting an interface.
     */
    if (!selected_proxy->st_row.if_name_exists)
    {
        LOG(ERR,
            "bwm_socks5: %s: Cannot engage backup: proxy client %s reports no interface. "
            "bwm_socks5 currently only supports SOCKS5 proxy clients implemented with tunnel interfaces",
            self->name,
            selected_proxy->st_row.name);
        return false;
    }

    /* Run bwm_ppline to create the backup pipeline on the selected proxy client's interface */
    self->ppline = bwm_ppline_new(selected_proxy->st_row.if_name, BWM_SOCKS5_UPLINK_IF_TYPE);
    if (self->ppline == NULL)
    {
        LOG(ERR,
            "bwm_socks5: %s: Error creating the backup pipeline on %s",
            self->name,
            selected_proxy->st_row.if_name);
        return false;
    }

    /* The interface is created by the SOCKS5 proxy client, bwm_ppline configures
     * its static addresses and static default routes: */
    bwm_ppline_set_inet_mode(self->ppline, BWM_PPLINE_INET_MODE_STATIC);
    if (!bwm_socks5_ppline_addr_set(self->ppline))
    {
        LOG(ERR, "bwm_socks5: %s: Error setting the addresses of %s", self->name, selected_proxy->st_row.if_name);
        bwm_ppline_del(self->ppline);
        self->ppline = NULL;
        return false;
    }

    /* The proxy client connections to the proxy server must not be routed into its own interface
     *  - Not strictly needed if the proxy servers are on the same LAN subnet as it is the case here.
     *    ("lookup main suppress_prefixlength 0" higher prio policy routing rule would be enough)
     *    Still good to configure anyway.
     */
    bwm_ppline_set_policy_routing_fwmark(self->ppline, BWM_SOCKS5_CLIENT_FWMARK);

    /* The connectivity check "internet probe" is currently ICMP-based but SOCKS5 does not support ICMP.
     *   - Disable CC for SOCKS5 backup pipelines.
     */
    bwm_ppline_set_connectivity_check(self->ppline, false);

    if (!BWM_SOCKS5_BACKUP_IPV6)
    {
        /* The proxy client accepts IPv6 connections even when a proxy server may not have IPv6 connectivity,
         * then resets connections immediately, and clients having IPv6 (e.g. from a former dual stack
         * main uplink) and preferring IPv6 when resolving, may never fall back to IPv4.
         *
         * Until we have a way of dynamically detecting whether the backup link over proxy server
         * has IPv6 connectivity, we disable IPv6 on the backup pipeline: rejecting IPv6 as
         * unreachable makes clients then fall back to IPv4 quickly.
         */
        bwm_ppline_set_ipv6_disable(self->ppline, true);
    }

    /* Start the backup pipeline.
     *
     * In a nutshell, this means configuring routing (policy routing rules, custom routing tables),
     * and a CMU row with proper flags set so that CM as well will connect to the controller over the backup uplink.
     */
    if (!bwm_ppline_start(self->ppline))
    {
        LOG(ERR,
            "bwm_socks5: %s: Error starting the backup pipeline on %s",
            self->name,
            selected_proxy->st_row.if_name);
        bwm_ppline_del(self->ppline);
        self->ppline = NULL;
        return false;
    }

    LOG(NOTICE,
        "bwm_socks5: %s: Backup engaged: proxy client %s, interface %s",
        self->name,
        selected_proxy->st_row.name,
        selected_proxy->st_row.if_name);

    return true;
}

/* Switch the traffic back to the main link */
static bool bwm_socks5_disengage_backup(socks5_backup_t *self)
{
    if (self->ppline == NULL) return true;

    LOG(NOTICE, "bwm_socks5: %s: Backup disengaged: interface %s", self->name, bwm_ppline_if_name_get(self->ppline));

    bwm_ppline_del(self->ppline);
    self->ppline = NULL;

    return true;
}

/* Engage or disengage the backup, according to the configuration, the main
 * link status and the proxy client states. Called when any of those changes. */
static void bwm_socks5_backup_eval(socks5_backup_t *self)
{
    /* Without a connectivity check configured the traffic is never switched over */
    bool failover = self->applied && self->connectivity_check[0] != '\0' && self->main_link_failed;

    if (!failover)
    {
        bwm_socks5_disengage_backup(self);
        return;
    }

    /* No preemption: stay on the engaged proxy client for as long as it is
     * active, even if the one of a higher priority service turns up active later. */
    if (bwm_socks5_engaged_proxy_is_active(self)) return;

    bwm_socks5_disengage_backup(self);
    bwm_socks5_engage_backup(self);
}

/* Is the specified connectivity check status OK? */
static bool bwm_socks5_cc_status_ok(const struct schema_Connectivity_Check *cc)
{
    /* Only an explicit failure counts as "NOK/faled".
     *  Any other status ("na" or not set), is evaluated as "OK" */
    return !(cc->status_exists && strcmp(cc->status, BWM_SOCKS5_CC_STATUS_FAILED) == 0);
}

/* Read the current status of the main link connectivity check. */
static bool bwm_socks5_main_link_cc_status_get(socks5_backup_t *self)
{
    struct schema_Connectivity_Check cc;

    if (self->connectivity_check[0] == '\0') return true;

    if (!ovsdb_table_select_one(
                &table_Connectivity_Check,
                SCHEMA_COLUMN(Connectivity_Check, name),
                self->connectivity_check,
                &cc))
    {
        return true;
    }

    return bwm_socks5_cc_status_ok(&cc);
}

/* Handle changes in the main link connectivity check status. */
static void bwm_socks5_handle_main_link_cc_status(bool main_link_ok)
{
    socks5_backup_t *self = bwm_socks5_backup_get();

    if (self == NULL) return;  // No backup config, nothing to do

    if (self->main_link_failed != !main_link_ok)
    {
        LOG(NOTICE,
            "bwm_socks5: %s: Main link connectivity check %s changed to: %s",
            self->name,
            self->connectivity_check,
            main_link_ok ? "ok" : "failed");
    }

    self->main_link_failed = !main_link_ok;

    /* Main link connectivity check status changed, reevaluate backup engagement */
    bwm_socks5_backup_eval(self);
}

/*
 * ===========================================================================
 *  OVSDB monitoring
 * ===========================================================================
 */

/*
 * OVSDB monitor update callback for Discovered_Service
 *
 * Keeps track of the SOCKS5 backup proxy services and configures a proxy
 * client for each one discovered by the configured mDNS source.
 */
static void callback_Discovered_Service(
        ovsdb_update_monitor_t *mon,
        struct schema_Discovered_Service *old,
        struct schema_Discovered_Service *new)
{
    struct bwm_socks5_service *service;

    (void)old;

    service = ds_tree_find(&socks5_services, new->_uuid.uuid);

    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
        case OVSDB_UPDATE_MODIFY:
            /* A modified row that no longer passes the filter is handled as deleted */
            if (!bwm_socks5_service_filter(new)) break;

            if (service == NULL)  // NEW service, not seen before
            {
                LOG(INFO,
                    "bwm_socks5: %s: New SOCKS5 backup proxy service: source=%s, %s, address=%s, port=%d",
                    new->name,
                    new->source,
                    new->addr_family,
                    new->address,
                    new->port);

                service = CALLOC(1, sizeof(*service));
                service->ss_row = *new;
                ds_tree_insert(&socks5_services, service, service->ss_row._uuid.uuid);
            }
            else  // MODIFY: Existing service, update with new row
            {
                service->ss_row = *new;
            }

            /* Sync the proxy client configuration with the current service state */
            bwm_socks5_proxy_client_sync(socks5_backup, service);
            return;

        case OVSDB_UPDATE_DEL:
            break;

        default:
            LOG(ERR, "bwm_socks5: Discovered_Service monitor update error.");
            return;
    }

    if (service == NULL) return;

    LOG(INFO, "bwm_socks5: %s: SOCKS5 backup proxy service removed: source=%s", new->name, new->source);

    bwm_socks5_proxy_client_delete(service);
    ds_tree_remove(&socks5_services, service);
    FREE(service);
}

/*
 * OVSDB monitor update callback for SOCKS5_State
 *
 * Keeps track of the state of the proxy clients configured by us.
 */
static void callback_SOCKS5_State(
        ovsdb_update_monitor_t *mon,
        struct schema_SOCKS5_State *old,
        struct schema_SOCKS5_State *new)
{
    struct bwm_socks5_state *state;

    (void)old;

    /* Only the proxy clients configured by us */
    if (strncmp(new->name, BWM_SOCKS5_CLIENT_PREFIX, strlen(BWM_SOCKS5_CLIENT_PREFIX)) != 0) return;

    state = ds_tree_find(&socks5_states, new->name);

    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
        case OVSDB_UPDATE_MODIFY:
            if (state == NULL)  // NEW state, not seen before
            {
                state = CALLOC(1, sizeof(*state));
                state->st_row = *new;
                ds_tree_insert(&socks5_states, state, state->st_row.name);
            }
            else  // MODIFY: Existing state, update with new row
            {
                state->st_row = *new;
            }

            LOG(INFO,
                "bwm_socks5: %s: Proxy client state: status=%s, if_name=%s",
                new->name,
                new->status,
                new->if_name_exists ? new->if_name : "");
            break;

        case OVSDB_UPDATE_DEL:
            if (state == NULL) break;

            LOG(INFO, "bwm_socks5: %s: Proxy client state removed", new->name);

            ds_tree_remove(&socks5_states, state);
            FREE(state);
            break;

        default:
            LOG(ERR, "bwm_socks5: SOCKS5_State monitor update error.");
            return;
    }

    /* A proxy client to engage the backup on may have appeared, or the already engaged
     * one could have changed its status. Do the backup re-eval: */
    if (socks5_backup != NULL)
    {
        bwm_socks5_backup_eval(socks5_backup);
    }
}

/*
 * OVSDB monitor update callback for Connectivity_Check
 *
 * Monitors the status of the connectivity check of the main Internet link.
 */
static void callback_Connectivity_Check(
        ovsdb_update_monitor_t *mon,
        struct schema_Connectivity_Check *old,
        struct schema_Connectivity_Check *new)
{
    socks5_backup_t *self = socks5_backup;

    (void)old;

    /* Only the connectivity check configured for the main link.
     * Renames are not handled: name is the index, immutable per controller contract. */
    if (self == NULL || self->connectivity_check[0] == '\0') return;
    if (strcmp(new->name, self->connectivity_check) != 0) return;

    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
        case OVSDB_UPDATE_MODIFY:
            if (!ovsdb_update_changed(mon, SCHEMA_COLUMN(Connectivity_Check, status))) return;

            /* Evaluate the new status of the main link connectivity check, and handle it. */
            bwm_socks5_handle_main_link_cc_status(bwm_socks5_cc_status_ok(new));
            break;

        case OVSDB_UPDATE_DEL:
            /* Reread: a same-named replacement may exist; if none, assume main link "ok" */
            bwm_socks5_handle_main_link_cc_status(bwm_socks5_main_link_cc_status_get(self));
            break;

        default:
            LOG(ERR, "bwm_socks5: Connectivity_Check monitor update error.");
            break;
    }
}

/*
 * ===========================================================================
 *  Public API
 * ===========================================================================
 */

socks5_backup_t *bwm_socks5_backup_create(const char *name)
{
    if (socks5_backup != NULL)
    {
        LOG(ERR,
            "bwm_socks5: %s: Cannot create SOCKS5 backup: '%s' already exists, there can be only one",
            name,
            socks5_backup->name);
        return NULL;
    }

    socks5_backup = CALLOC(1, sizeof(*socks5_backup));
    STRSCPY_WARN(socks5_backup->name, name);

    return socks5_backup;
}

socks5_backup_t *bwm_socks5_backup_get(void)
{
    return socks5_backup;
}

bool bwm_socks5_backup_enable_set(socks5_backup_t *self, bool enable)
{
    self->enabled = enable;

    return true;
}

bool bwm_socks5_backup_mdns_source_set(socks5_backup_t *self, const char *mdns_source)
{
    return STRSCPY(self->mdns_source, mdns_source != NULL ? mdns_source : "") >= 0;
}

bool bwm_socks5_backup_connectivity_check_set(socks5_backup_t *self, const char *connectivity_check)
{
    return STRSCPY(self->connectivity_check, connectivity_check != NULL ? connectivity_check : "") >= 0;
}

bool bwm_socks5_backup_credentials_set(socks5_backup_t *self, const char *username, const char *password)
{
    if (username == NULL || username[0] == '\0' || password == NULL || password[0] == '\0')
    {
        LOG(ERR, "bwm_socks5: %s: Both username and password must be set", self->name);
        return false;
    }

    if (strlen(username) >= sizeof(self->username) || strlen(password) >= sizeof(self->password))
    {
        LOG(ERR, "bwm_socks5: %s: Username or password too long", self->name);
        return false;
    }

    STRSCPY(self->username, username);
    STRSCPY(self->password, password);

    return true;
}

bool bwm_socks5_backup_credentials_unset(socks5_backup_t *self)
{
    self->username[0] = '\0';
    self->password[0] = '\0';

    return true;
}

bool bwm_socks5_backup_apply(socks5_backup_t *self)
{
    self->applied = self->enabled && self->mdns_source[0] != '\0';

    /* Before the proxy clients get deleted */
    if (!self->applied) bwm_socks5_disengage_backup(self);

    /* Needed when the config changed while the services are already known */
    bwm_socks5_proxy_client_sync_all(self);

    /* The connectivity check to follow may have changed */
    self->main_link_failed = !bwm_socks5_main_link_cc_status_get(self);
    bwm_socks5_backup_eval(self);

    LOG(NOTICE,
        "bwm_socks5: %s: Applied config: enabled=%s, mdns_source=%s, connectivity_check=%s, auth=%s: %s, %s",
        self->name,
        self->enabled ? "true" : "false",
        self->mdns_source,
        self->connectivity_check,
        self->username[0] != '\0' ? "yes" : "no",
        self->applied ? "configuring proxy clients" : "no proxy clients",
        self->ppline != NULL ? "backup engaged" : "backup not engaged");

    return true;
}

bool bwm_socks5_backup_delete(socks5_backup_t *self)
{
    bwm_socks5_disengage_backup(self);
    bwm_socks5_proxy_client_delete_all();

    FREE(self);
    socks5_backup = NULL;

    return true;
}

bool bwm_socks5_init(void)
{
    OVSDB_TABLE_INIT_NO_KEY(Discovered_Service);
    OVSDB_TABLE_INIT(SOCKS5_Config, name);
    OVSDB_TABLE_INIT(SOCKS5_State, name);
    OVSDB_TABLE_INIT(Connectivity_Check, name);

    /* A previous BWM instance may have exited with the backup engaged */
    bwm_ppline_cleanup_stale();

    /* Done regardless of policy state: the policy may have been disabled or removed while BWM was down */
    bwm_socks5_proxy_client_delete_stale();

    /* last_seen changes at each mDNS resolve, not monitored to not rewrite SOCKS5_Config every time. */
    if (!OVSDB_TABLE_MONITOR_F(
                Discovered_Service,
                C_VPACK("-", "_version", SCHEMA_COLUMN(Discovered_Service, last_seen)))
        || !OVSDB_TABLE_MONITOR(SOCKS5_State, false))
    {
        LOG(ERR, "bwm_socks5: Error installing Discovered_Service and SOCKS5_State monitors");
        return false;
    }

    /* The status is all we need to know about a connectivity check */
    if (!OVSDB_TABLE_MONITOR_F(
                Connectivity_Check,
                C_VPACK("+", SCHEMA_COLUMN(Connectivity_Check, name), SCHEMA_COLUMN(Connectivity_Check, status))))
    {
        LOG(ERR, "bwm_socks5: Error installing Connectivity_Check monitor");
        return false;
    }

    return true;
}

void bwm_socks5_fini(void)
{
    if (socks5_backup != NULL) bwm_socks5_disengage_backup(socks5_backup);

    bwm_socks5_proxy_client_delete_all();
}
