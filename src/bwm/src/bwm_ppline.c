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

/*
 * BWM pipeline -- see bwm_ppline.h for the module description.
 *
 * L2/L3 state evaluation follows the same logic as the generic WANO pipeline
 * uses:
 *  - has_L2: Wifi_Master_State:port_state == "active"
 *  - has_L3: has_L2 and a valid IPv4 address in Wifi_Inet_State:inet_addr
 */

#include <stdio.h>
#include <string.h>

#include "const.h"
#include "ds_tree.h"
#include "log.h"
#include "memutil.h"
#include "ovsdb.h"
#include "ovsdb_sync.h"
#include "ovsdb_table.h"
#include "ovsdb_update.h"
#include "schema.h"
#include "util.h"

#include "bwm_ppline.h"

#define MODULE_ID LOG_MODULE_ID_MISC

/* Routing table for the default routes via the backup uplink.
 *  - either the ones received by the DHCP client or the static ones, depending on the inet mode */
#define BWM_PPLINE_ROUTING_TABLE 100
/* Priority of the policy routing rules selecting BWM_PPLINE_ROUTING_TABLE */
#define BWM_PPLINE_ROUTING_TABLE_PRIORITY 100

/* Priorities of the other policy routing rules */
#define BWM_PPLINE_PRR_MAIN_PRIORITY   (BWM_PPLINE_ROUTING_TABLE_PRIORITY - 1)
#define BWM_PPLINE_PRR_OIF_PRIORITY    (BWM_PPLINE_ROUTING_TABLE_PRIORITY - 2)
#define BWM_PPLINE_PRR_FWMARK_PRIORITY (BWM_PPLINE_ROUTING_TABLE_PRIORITY - 3)

/* Name prefixes of the policy routing rules */
#define BWM_PPLINE_PRR_FWMARK_NAME_PREFIX "policy.bwm.fwmark."
#define BWM_PPLINE_PRR_OIF_NAME_PREFIX    "policy.bwm.oif."

/* Connection_Manager_Uplink:if_type of an uplink in static inet mode */
#define BWM_PPLINE_CMU_STATIC_IF_TYPE "backup"

/* Connectivity_Check row parameters for the backup uplink internet probe */
#define BWM_PPLINE_CC_NAME_PREFIX "device.backup_wan."
#define BWM_PPLINE_CC_TARGET      "8.8.8.8"
#define BWM_PPLINE_CC_INTERVAL    5
#define BWM_PPLINE_CC_TIMEOUT     10

struct bwm_ppline
{
    char bpl_if_name[C_IFNAME_LEN];
    char bpl_if_type[C_IFNAME_LEN];
    char bpl_inet_role_str[64 + 1]; /* Wifi_Inet_Config:role to configure (empty = not set) */
    bool bpl_test_connection;       /* Test connections do not insert CMU rows */
    enum bwm_ppline_inet_mode bpl_inet_mode;
    bool bpl_ipaddr_set; /* Static inet mode: bpl_ipaddr is configured */
    osn_ip_addr_t bpl_ipaddr;
    bool bpl_ip6addr_set; /* Static inet mode: bpl_ip6addr is configured */
    osn_ip6_addr_t bpl_ip6addr;
    int bpl_prr_fwmark;          /* Traffic with this mark keeps using the main table, 0: none */
    bool bpl_conn_check_enabled; /* Probe the internet over the uplink once it gets L3 */
    bool bpl_ipv6_disable;       /* IPv6 switchover and oif rules reject instead of using our routing table */
    bwm_ppline_event_cb_fn_t *bpl_event_cb;

    bool bpl_started;
    bool bpl_port_active;  /* Wifi_Master_State:port_state == "active" */
    bool bpl_ipaddr_valid; /* Wifi_Inet_State:inet_addr is a valid address */
    bool bpl_cc_status_ok; /* Connectivity_Check:status == "ok" */
    bool bpl_has_l2;
    bool bpl_has_l3;
    bool bpl_conn_check_ok;      /* Evaluated: bpl_cc_status_ok while L2/L3 up */
    bool bpl_cmu_inserted;       /* Connection_Manager_Uplink row inserted by us */
    bool bpl_conn_check_started; /* Connectivity_Check row inserted by us */
    bool bpl_prr_configured;     /* Switchover policy routing rules installed for us */

    ds_tree_node_t bpl_tnode;
};

static ds_tree_t g_bwm_ppline_list = DS_TREE_INIT(ds_str_cmp, struct bwm_ppline, bpl_tnode);

static ovsdb_table_t table_Wifi_Inet_State;
static ovsdb_table_t table_Wifi_Master_State;
static ovsdb_table_t table_Wifi_Inet_Config;
static ovsdb_table_t table_Wifi_Route_Config;
static ovsdb_table_t table_Wifi_Route6_Config;
static ovsdb_table_t table_Policy_Routing_Rule;
static ovsdb_table_t table_Connectivity_Check;
static ovsdb_table_t table_Connection_Manager_Uplink;
static ovsdb_table_t table_IP_Interface;
static ovsdb_table_t table_IPv6_Address;

/* Address families the policy routing rules and static routes are installed for */
static const char *bwm_ppline_addr_families[] = {"ipv4", "ipv6"};

static bool bwm_ppline_init(void);
static void bwm_ppline_eval(struct bwm_ppline *bpl);
static void bwm_ppline_cmu_sync(struct bwm_ppline *bpl);
static bool bwm_ppline_connectivity_check_start(struct bwm_ppline *bpl);
static bool bwm_ppline_connectivity_check_stop(struct bwm_ppline *bpl);
static void bwm_ppline_wis_cb(
        ovsdb_update_monitor_t *mon,
        struct schema_Wifi_Inet_State *old,
        struct schema_Wifi_Inet_State *new);
static void bwm_ppline_wms_cb(
        ovsdb_update_monitor_t *mon,
        struct schema_Wifi_Master_State *old,
        struct schema_Wifi_Master_State *new);
static void bwm_ppline_cc_cb(
        ovsdb_update_monitor_t *mon,
        struct schema_Connectivity_Check *old,
        struct schema_Connectivity_Check *new);

/* Initialize bwm_ppline module. Done only once. */
static bool bwm_ppline_init(void)
{
    static bool initialized = false;

    if (initialized) return true;

    OVSDB_TABLE_INIT(Wifi_Inet_State, if_name);
    OVSDB_TABLE_INIT(Wifi_Master_State, if_name);
    OVSDB_TABLE_INIT(Wifi_Inet_Config, if_name);
    OVSDB_TABLE_INIT_NO_KEY(Wifi_Route_Config);
    OVSDB_TABLE_INIT_NO_KEY(Wifi_Route6_Config);
    OVSDB_TABLE_INIT(Policy_Routing_Rule, name);
    OVSDB_TABLE_INIT(Connectivity_Check, name);
    OVSDB_TABLE_INIT(Connection_Manager_Uplink, if_name);
    OVSDB_TABLE_INIT(IP_Interface, name);
    OVSDB_TABLE_INIT_NO_KEY(IPv6_Address);

    if (!ovsdb_table_monitor(&table_Wifi_Inet_State, table_cb_cast_Wifi_Inet_State(bwm_ppline_wis_cb), true))
    {
        LOG(ERR, "bwm_ppline: Error monitoring Wifi_Inet_State");
        return false;
    }

    if (!ovsdb_table_monitor(&table_Wifi_Master_State, table_cb_cast_Wifi_Master_State(bwm_ppline_wms_cb), true))
    {
        LOG(ERR, "bwm_ppline: Error monitoring Wifi_Master_State");
        return false;
    }

    if (!ovsdb_table_monitor(&table_Connectivity_Check, table_cb_cast_Connectivity_Check(bwm_ppline_cc_cb), true))
    {
        LOG(ERR, "bwm_ppline: Error monitoring Connectivity_Check");
        return false;
    }

    initialized = true;

    LOG(INFO, "bwm_ppline: Module initialized");
    return true;
}

/* Create a new bwm_ppline object. */
bwm_ppline_t *bwm_ppline_new(const char *if_name, const char *if_type)
{
    struct bwm_ppline *bpl;

    if (!bwm_ppline_init()) return NULL;

    if (ds_tree_find(&g_bwm_ppline_list, (void *)if_name) != NULL)
    {
        LOG(WARN, "bwm_ppline: %s: Pipeline already exists", if_name);
        return NULL;
    }

    bpl = CALLOC(1, sizeof(*bpl));
    STRSCPY(bpl->bpl_if_name, if_name);
    STRSCPY(bpl->bpl_if_type, if_type);
    bpl->bpl_test_connection = false;
    bpl->bpl_inet_mode = BWM_PPLINE_INET_MODE_DHCP;
    bpl->bpl_ipaddr = OSN_IP_ADDR_INIT;
    bpl->bpl_ip6addr = OSN_IP6_ADDR_INIT;
    bpl->bpl_conn_check_enabled = true;
    bpl->bpl_ipv6_disable = false;

    ds_tree_insert(&g_bwm_ppline_list, bpl, bpl->bpl_if_name);

    return bpl;
}

/* Register an optional event reporting callback. Call before _start(). */
void bwm_ppline_event_cb_init(bwm_ppline_t *ppline, bwm_ppline_event_cb_fn_t *cb)
{
    ppline->bpl_event_cb = cb;
}

/* Set the Wifi_Inet_Config:role to configure on the uplink interface. Call before _start(). */
void bwm_ppline_set_inet_role(bwm_ppline_t *ppline, const char *inet_role)
{
    if (inet_role == NULL)
    {
        ppline->bpl_inet_role_str[0] = '\0';
        return;
    }

    STRSCPY(ppline->bpl_inet_role_str, inet_role);
}

/* Mark this pipeline as a "test connection". Call before _start(). */
void bwm_ppline_set_test_connection(bwm_ppline_t *ppline, bool test_connection)
{
    ppline->bpl_test_connection = test_connection;
}

/* Set how the IP configuration of the uplink interface is handled. Call before _start(). */
void bwm_ppline_set_inet_mode(bwm_ppline_t *ppline, enum bwm_ppline_inet_mode inet_mode)
{
    ppline->bpl_inet_mode = inet_mode;
}

/* Set the static IPv4 address of the uplink interface. Call before _start(). */
bool bwm_ppline_set_static_address_ipv4(bwm_ppline_t *ppline, osn_ip_addr_t ip_addr)
{
    if (ip_addr.ia_prefix < 0 || ip_addr.ia_prefix > 32)
    {
        LOG(ERR, "bwm_ppline: %s: Static IPv4 address without a valid prefix", ppline->bpl_if_name);
        return false;
    }

    ppline->bpl_ipaddr = ip_addr;
    ppline->bpl_ipaddr_set = true;
    return true;
}

/* Set the static IPv6 address of the uplink interface. Call before _start(). */
bool bwm_ppline_set_static_address_ipv6(bwm_ppline_t *ppline, osn_ip6_addr_t ip6_addr)
{
    if (ip6_addr.ia6_prefix < 0 || ip6_addr.ia6_prefix > 128)
    {
        LOG(ERR, "bwm_ppline: %s: Static IPv6 address without a valid prefix", ppline->bpl_if_name);
        return false;
    }

    ppline->bpl_ip6addr = ip6_addr;
    ppline->bpl_ip6addr_set = true;
    return true;
}

/* Set the mark of the traffic that keeps using the main routing table. Call before _start(). */
void bwm_ppline_set_policy_routing_fwmark(bwm_ppline_t *ppline, int fwmark)
{
    ppline->bpl_prr_fwmark = fwmark;
}

/* Enable or disable probing the internet over the uplink. Call before _start(). */
void bwm_ppline_set_connectivity_check(bwm_ppline_t *ppline, bool connectivity_check)
{
    ppline->bpl_conn_check_enabled = connectivity_check;
}

/* Disable IPv6 over the uplink. Call before _start(). */
void bwm_ppline_set_ipv6_disable(bwm_ppline_t *ppline, bool disable)
{
    ppline->bpl_ipv6_disable = disable;
}

/* Unregister the pipeline (stopping it first if active) and free it. */
void bwm_ppline_del(bwm_ppline_t *ppline)
{
    if (ppline == NULL) return;

    bwm_ppline_stop(ppline);

    ds_tree_remove(&g_bwm_ppline_list, ppline);
    FREE(ppline);
}

const char *bwm_ppline_if_name_get(const bwm_ppline_t *ppline)
{
    return ppline->bpl_if_name;
}

const char *bwm_ppline_event_str(enum bwm_ppline_event event)
{
    switch (event)
    {
        case BWM_PPLINE_L2_UP:
            return "L2_UP";
        case BWM_PPLINE_L3_UP:
            return "L3_UP";
        case BWM_PPLINE_CONN_CHECK_OK:
            return "CONN_CHECK_OK";
        case BWM_PPLINE_CONN_CHECK_NOK:
            return "CONN_CHECK_NOK";
        case BWM_PPLINE_L3_DOWN:
            return "L3_DOWN";
        case BWM_PPLINE_L2_DOWN:
            return "L2_DOWN";
    }
    return "UNKNOWN";
}

static const char *bwm_ppline_inet_mode_str(enum bwm_ppline_inet_mode inet_mode)
{
    switch (inet_mode)
    {
        case BWM_PPLINE_INET_MODE_DHCP:
            return "dhcp";
        case BWM_PPLINE_INET_MODE_STATIC:
            return "static";
    }
    return "unknown";
}

/* Connection_Manager_Uplink:if_type of the uplink */
static const char *bwm_ppline_cmu_if_type(const struct bwm_ppline *bpl)
{
    if (bpl->bpl_inet_mode == BWM_PPLINE_INET_MODE_STATIC) return BWM_PPLINE_CMU_STATIC_IF_TYPE;
    return bpl->bpl_if_type;
}

/* =========================================================================
 * Inet mode DHCP: Wifi_Inet_Config DHCP configure/deconfigure of the uplink
 * interface. The default routes received by the DHCP client are installed
 * into BWM_PPLINE_ROUTING_TABLE.
 * ======================================================================= */
static bool bwm_ppline_inet_dhcp_configure(struct bwm_ppline *bpl)
{
    struct schema_Wifi_Inet_Config iconf;
    static const int dhcp_req[] = {1, 3, 6, 15, 28, 43};

    MEMZERO(iconf);
    iconf._partial_update = true;
    SCHEMA_SET_STR(iconf.if_name, bpl->bpl_if_name);
    SCHEMA_SET_STR(iconf.if_type, bpl->bpl_if_type);
    SCHEMA_SET_BOOL(iconf.enabled, true);
    SCHEMA_SET_BOOL(iconf.network, true);
    SCHEMA_SET_BOOL(iconf.NAT, true);
    SCHEMA_SET_STR(iconf.ip_assign_scheme, "dhcp");
    for (size_t di = 0; di < ARRAY_LEN(dhcp_req); di++)
        iconf.dhcp_req[iconf.dhcp_req_len++] = dhcp_req[di];
    iconf.dhcp_req_present = true;
    // Routes to be installed into dedicated routing table for the backup uplink
    SCHEMA_SET_INT(iconf.dhcp_route_table, BWM_PPLINE_ROUTING_TABLE);

    /* Optional controller-provisioned interface role (WAN_Config other_config:inet_role), verbatim */
    if (bpl->bpl_inet_role_str[0] != '\0')
    {
        SCHEMA_SET_STR(iconf.role, bpl->bpl_inet_role_str);
    }

    if (!ovsdb_table_upsert_simple(
                &table_Wifi_Inet_Config,
                SCHEMA_COLUMN(Wifi_Inet_Config, if_name),
                (char *)bpl->bpl_if_name,
                &iconf,
                false))
    {
        LOG(ERR, "bwm_ppline: %s: Failed to upsert Wifi_Inet_Config", bpl->bpl_if_name);
        return false;
    }

    LOG(INFO,
        "bwm_ppline: %s: Set WAN inet intent (enabled, network, NAT, dhcp, route table %d) + dhcp_req",
        bpl->bpl_if_name,
        BWM_PPLINE_ROUTING_TABLE);
    return true;
}

/* Revert the Inet_Config of the interface. */
static void bwm_ppline_inet_dhcp_deconfigure(struct bwm_ppline *bpl)
{
    struct schema_Wifi_Inet_Config iconf;

    MEMZERO(iconf);
    iconf._partial_update = true;
    SCHEMA_SET_STR(iconf.if_name, bpl->bpl_if_name);
    SCHEMA_SET_BOOL(iconf.network, false);
    SCHEMA_SET_BOOL(iconf.NAT, false);
    SCHEMA_SET_STR(iconf.ip_assign_scheme, "none");
    // TODO: hardcoded dhcp_req, assuming OpenSync default config,
    // we should probably be saving and restoring the original, whatever it was
    iconf.dhcp_req[0] = 1;  // subnet mask
    iconf.dhcp_req_len = 1;
    iconf.dhcp_req_present = true;
    SCHEMA_UNSET_FIELD(iconf.dhcp_route_table);
    SCHEMA_UNSET_FIELD(iconf.role);

    ovsdb_table_upsert_simple(
            &table_Wifi_Inet_Config,
            SCHEMA_COLUMN(Wifi_Inet_Config, if_name),
            (char *)bpl->bpl_if_name,
            &iconf,
            false);

    LOG(INFO, "bwm_ppline: %s: Reverted inet dhcp config to backhaul mode", bpl->bpl_if_name);
}

/* =========================================================================
 * Inet mode static: the uplink interface is configured in Wifi_Inet_Config
 * with the optional static IPv4 address, the optional static IPv6 address is
 * configured in IPv6_Address (IP_Interface:ipv6_addr) and static default
 * routes via the interface are installed into BWM_PPLINE_ROUTING_TABLE:
 *
 * ip route add default dev <backup uplink> table 100
 * ip -6 route add default dev <backup uplink> table 100   (not if IPv6 disabled)
 *
 * The route rows are inserted first and deleted last, so that their presence
 * tells bwm_ppline_cleanup_stale() that there is something to clean up.
 * ======================================================================= */

/* Where clause selecting the static routes of an interface in our routing table.
 * The same for Wifi_Route_Config and Wifi_Route6_Config. */
static json_t *bwm_ppline_inet_static_routes_where(const char *if_name)
{
    json_int_t table = BWM_PPLINE_ROUTING_TABLE;

    return ovsdb_where_multi(
            ovsdb_where_simple(SCHEMA_COLUMN(Wifi_Route_Config, if_name), if_name),
            ovsdb_where_simple_typed(SCHEMA_COLUMN(Wifi_Route_Config, table), &table, OCLM_INT),
            NULL);
}

/* Delete static default routes for the static uplink interface */
static void bwm_ppline_inet_static_routes_delete(const char *if_name)
{
    ovsdb_table_delete_where(&table_Wifi_Route_Config, bwm_ppline_inet_static_routes_where(if_name));
    ovsdb_table_delete_where(&table_Wifi_Route6_Config, bwm_ppline_inet_static_routes_where(if_name));
}

/* Add static default routes for the static uplink interface */
static bool bwm_ppline_inet_static_routes_add(struct bwm_ppline *bpl)
{
    struct schema_Wifi_Route_Config route4;
    struct schema_Wifi_Route6_Config route6;

    /* There may be stale rows for the interface */
    bwm_ppline_inet_static_routes_delete(bpl->bpl_if_name);

    MEMZERO(route4);
    SCHEMA_SET_STR(route4.if_name, bpl->bpl_if_name);
    SCHEMA_SET_STR(route4.dest_addr, "0.0.0.0");
    SCHEMA_SET_STR(route4.dest_mask, "0.0.0.0");
    SCHEMA_SET_INT(route4.table, BWM_PPLINE_ROUTING_TABLE);

    MEMZERO(route6);
    SCHEMA_SET_STR(route6.if_name, bpl->bpl_if_name);
    SCHEMA_SET_STR(route6.dest_addr, "::/0");
    SCHEMA_SET_INT(route6.table, BWM_PPLINE_ROUTING_TABLE);

    if (!ovsdb_table_insert(&table_Wifi_Route_Config, &route4)
        || (!bpl->bpl_ipv6_disable && !ovsdb_table_insert(&table_Wifi_Route6_Config, &route6)))
    {
        LOG(ERR, "bwm_ppline: %s: Failed to insert static default routes", bpl->bpl_if_name);
        bwm_ppline_inet_static_routes_delete(bpl->bpl_if_name);
        return false;
    }

    return true;
}

/* Delete the static IPv6 addresses (IPv6_Address, origin static) of an interface */
static void bwm_ppline_inet_static_ip6addr_delete(const char *if_name)
{
    struct schema_IP_Interface ipi;
    struct schema_IPv6_Address addr;

    MEMZERO(ipi);
    if (!ovsdb_table_select_one(&table_IP_Interface, SCHEMA_COLUMN(IP_Interface, name), if_name, &ipi)) return;

    for (int i = 0; i < ipi.ipv6_addr_len; i++)
    {
        MEMZERO(addr);
        if (!ovsdb_table_select_one_where(&table_IPv6_Address, ovsdb_where_uuid("_uuid", ipi.ipv6_addr[i].uuid), &addr))
        {
            continue;
        }
        if (strcmp(addr.origin, "static") != 0) continue;

        /* IP_Interface:ipv6_addr is a strong reference, delete via the parent */
        if (ovsdb_table_delete_where_with_parent(
                    &table_IPv6_Address,
                    ovsdb_where_uuid("_uuid", addr._uuid.uuid),
                    SCHEMA_TABLE(IP_Interface),
                    ovsdb_where_uuid("_uuid", ipi._uuid.uuid),
                    SCHEMA_COLUMN(IP_Interface, ipv6_addr))
            <= 0)
        {
            LOG(WARN, "bwm_ppline: %s: Failed to delete IPv6_Address %s", if_name, addr.address);
        }
    }
}

/* Configure the static IPv6 address: IPv6_Address with parent IP_Interface:ipv6_addr */
static bool bwm_ppline_inet_static_ip6addr_configure(struct bwm_ppline *bpl)
{
    struct schema_IP_Interface ipi;
    struct schema_IPv6_Address addr;
    osn_ip6_addr_t prefix;
    bool ipi_exists;

    MEMZERO(ipi);
    ipi_exists = ovsdb_table_select_one(&table_IP_Interface, SCHEMA_COLUMN(IP_Interface, name), bpl->bpl_if_name, &ipi);

    MEMZERO(ipi);
    ipi._partial_update = true;
    /* IP_Interface:name is immutable, set it only on insert */
    if (!ipi_exists) SCHEMA_SET_STR(ipi.name, bpl->bpl_if_name);
    SCHEMA_SET_STR(ipi.if_name, bpl->bpl_if_name);
    SCHEMA_SET_BOOL(ipi.enable, true);

    if (!ovsdb_table_upsert_simple(
                &table_IP_Interface,
                SCHEMA_COLUMN(IP_Interface, name),
                bpl->bpl_if_name,
                &ipi,
                false))
    {
        LOG(ERR, "bwm_ppline: %s: Failed to upsert IP_Interface", bpl->bpl_if_name);
        return false;
    }

    prefix = osn_ip6_addr_subnet(&bpl->bpl_ip6addr);

    MEMZERO(addr);
    SCHEMA_SET_BOOL(addr.enable, true);
    SCHEMA_SET_STR(addr.address, FMT_osn_ip6_addr_nolft(bpl->bpl_ip6addr));
    SCHEMA_SET_STR(addr.prefix, FMT_osn_ip6_addr_nolft(prefix));
    SCHEMA_SET_STR(addr.origin, "static");
    SCHEMA_SET_STR(addr.address_status, "preferred");
    if (bpl->bpl_ip6addr.ia6_pref_lft >= 0)
    {
        SPRINTF(addr.preferred_lifetime, "%d", bpl->bpl_ip6addr.ia6_pref_lft);
        addr.preferred_lifetime_exists = true;
    }
    if (bpl->bpl_ip6addr.ia6_valid_lft >= 0)
    {
        SPRINTF(addr.valid_lifetime, "%d", bpl->bpl_ip6addr.ia6_valid_lft);
        addr.valid_lifetime_exists = true;
    }

    if (!ovsdb_table_upsert_with_parent_where(
                &table_IPv6_Address,
                ovsdb_where_simple(SCHEMA_COLUMN(IPv6_Address, address), addr.address),
                &addr,
                false,
                NULL,
                SCHEMA_TABLE(IP_Interface),
                ovsdb_where_simple(SCHEMA_COLUMN(IP_Interface, name), bpl->bpl_if_name),
                SCHEMA_COLUMN(IP_Interface, ipv6_addr)))
    {
        LOG(ERR, "bwm_ppline: %s: Failed to upsert IPv6_Address %s", bpl->bpl_if_name, addr.address);
        return false;
    }

    return true;
}

static void bwm_ppline_inet_static_deconfigure(const char *if_name)
{
    bwm_ppline_inet_static_ip6addr_delete(if_name);

    ovsdb_table_delete_simple(&table_Wifi_Inet_Config, SCHEMA_COLUMN(Wifi_Inet_Config, if_name), if_name);

    bwm_ppline_inet_static_routes_delete(if_name);

    LOG(INFO, "bwm_ppline: %s: Removed static inet config, addresses and default routes", if_name);
}

/* Configure Inet_Config, the optional static addresses and static default routes for the uplink interface */
static bool bwm_ppline_inet_static_configure(struct bwm_ppline *bpl)
{
    struct schema_Wifi_Inet_Config iconf;

    if (!bwm_ppline_inet_static_routes_add(bpl)) return false;

    MEMZERO(iconf);
    iconf._partial_update = true;
    SCHEMA_SET_STR(iconf.if_name, bpl->bpl_if_name);
    SCHEMA_SET_STR(iconf.if_type, bpl->bpl_if_type);
    SCHEMA_SET_BOOL(iconf.enabled, true);
    SCHEMA_SET_BOOL(iconf.network, true);
    if (bpl->bpl_inet_role_str[0] != '\0')
    {
        SCHEMA_SET_STR(iconf.role, bpl->bpl_inet_role_str);
    }
    if (bpl->bpl_ipaddr_set)
    {
        osn_ip_addr_t addr = bpl->bpl_ipaddr;
        osn_ip_addr_t netmask = osn_ip_addr_from_prefix(bpl->bpl_ipaddr.ia_prefix);
        osn_ip_addr_t bcast = osn_ip_addr_to_bcast(&bpl->bpl_ipaddr);

        addr.ia_prefix = -1; /* inet_addr without the prefix */
        SCHEMA_SET_STR(iconf.ip_assign_scheme, "static");
        SCHEMA_SET_STR(iconf.inet_addr, FMT_osn_ip_addr(addr));
        SCHEMA_SET_STR(iconf.netmask, FMT_osn_ip_addr(netmask));
        SCHEMA_SET_STR(iconf.broadcast, FMT_osn_ip_addr(bcast));
    }

    if (!ovsdb_table_upsert_simple(
                &table_Wifi_Inet_Config,
                SCHEMA_COLUMN(Wifi_Inet_Config, if_name),
                (char *)bpl->bpl_if_name,
                &iconf,
                false))
    {
        LOG(ERR, "bwm_ppline: %s: Failed to upsert Wifi_Inet_Config", bpl->bpl_if_name);
        bwm_ppline_inet_static_deconfigure(bpl->bpl_if_name);
        return false;
    }

    /* After Wifi_Inet_Config: NM2 needs it to apply IP_Interface */
    if (bpl->bpl_ip6addr_set && !bwm_ppline_inet_static_ip6addr_configure(bpl))
    {
        bwm_ppline_inet_static_deconfigure(bpl->bpl_if_name);
        return false;
    }

    LOG(INFO,
        "bwm_ppline: %s: Set static inet config (enabled, network, ipv4 %s, ipv6 %s)"
        " + static default routes (route table %d, %s)",
        bpl->bpl_if_name,
        bpl->bpl_ipaddr_set ? FMT_osn_ip_addr(bpl->bpl_ipaddr) : "none",
        bpl->bpl_ip6addr_set ? FMT_osn_ip6_addr_nolft(bpl->bpl_ip6addr) : "none",
        BWM_PPLINE_ROUTING_TABLE,
        bpl->bpl_ipv6_disable ? "ipv4" : "ipv4 + ipv6");
    return true;
}

/* Configure the uplink interface according to the inet mode */
static bool bwm_ppline_inet_configure(struct bwm_ppline *bpl)
{
    switch (bpl->bpl_inet_mode)
    {
        case BWM_PPLINE_INET_MODE_DHCP:
            return bwm_ppline_inet_dhcp_configure(bpl);
        case BWM_PPLINE_INET_MODE_STATIC:
            return bwm_ppline_inet_static_configure(bpl);
    }
    return false;
}

static void bwm_ppline_inet_deconfigure(struct bwm_ppline *bpl)
{
    switch (bpl->bpl_inet_mode)
    {
        case BWM_PPLINE_INET_MODE_DHCP:
            bwm_ppline_inet_dhcp_deconfigure(bpl);
            break;
        case BWM_PPLINE_INET_MODE_STATIC:
            bwm_ppline_inet_static_deconfigure(bpl->bpl_if_name);
            break;
    }
}

/* =========================================================================
 * Policy routing rules.
 *
 * Essentially, we need something as follows (for both addr families):
 *
 * 0:      from all lookup local
 * 97:     from all fwmark <fwmark> lookup main           (if a fwmark is set)
 * 98:     from all oif <backup uplink> lookup 100        (ipv6: unreachable, if IPv6 disabled)
 * 99:     from all lookup main suppress_prefixlength 0
 * 100:    from all lookup 100                            (ipv6: unreachable, if IPv6 disabled)
 * 32766:  from all lookup main
 * 32767:  from all lookup default
 *
 * Rules 97, 99 and 100 switch general traffic over to the backup uplink.
 * With IPv6 disabled, IPv6 traffic that would use the default route or is
 * bound to the backup uplink is rejected instead, so that clients quickly
 * fall back to IPv4.
 * They are shared by all the pipelines and not installed for test connections.
 * Rule 98 is installed per pipeline.
 * ======================================================================= */

/* Insert a policy routing rule, unless a rule with its name is already configured */
static bool bwm_ppline_prr_add(struct schema_Policy_Routing_Rule *rule)
{
    json_t *rows;
    bool configured;

    rows = ovsdb_sync_select(SCHEMA_TABLE(Policy_Routing_Rule), SCHEMA_COLUMN(Policy_Routing_Rule, name), rule->name);
    configured = (rows != NULL && json_array_size(rows) > 0);
    json_decref(rows);

    if (configured) return true;

    if (!ovsdb_table_insert(&table_Policy_Routing_Rule, rule))
    {
        LOG(ERR, "bwm_ppline: Failed to insert Policy_Routing_Rule %s", rule->name);
        return false;
    }

    return true;
}

static void bwm_ppline_prr_del(const char *name)
{
    ovsdb_sync_delete_where(
            SCHEMA_TABLE(Policy_Routing_Rule),
            ovsdb_where_simple(SCHEMA_COLUMN(Policy_Routing_Rule, name), name));
}

static const struct
{
    const char *name;
    const char *addr_family;
    int priority;
    int lookup_table;
    int suppress_preflen;
} bwm_ppline_prr_switchover_rules[] = {
    {"policy.bwm.ipv4_0", "ipv4", BWM_PPLINE_PRR_MAIN_PRIORITY, 0, 0},
    {"policy.bwm.ipv6_0", "ipv6", BWM_PPLINE_PRR_MAIN_PRIORITY, 0, 0},
    {"policy.bwm.ipv4_1", "ipv4", BWM_PPLINE_ROUTING_TABLE_PRIORITY, BWM_PPLINE_ROUTING_TABLE, -1},
    {"policy.bwm.ipv6_1", "ipv6", BWM_PPLINE_ROUTING_TABLE_PRIORITY, BWM_PPLINE_ROUTING_TABLE, -1},
};

/*
 * Make sure that we have configured policy routing rules to
 * lookup the dedicated routing table for the backup uplink default routes.
 */
static bool bwm_ppline_policy_routing_switchover_configure(const struct bwm_ppline *bpl)
{
    struct schema_Policy_Routing_Rule rule;
    bool success = true;

    for (size_t i = 0; i < ARRAY_LEN(bwm_ppline_prr_switchover_rules); i++)
    {
        MEMZERO(rule);
        SCHEMA_SET_STR(rule.name, bwm_ppline_prr_switchover_rules[i].name);
        SCHEMA_SET_STR(rule.addr_family, bwm_ppline_prr_switchover_rules[i].addr_family);
        SCHEMA_SET_INT(rule.priority, bwm_ppline_prr_switchover_rules[i].priority);
        if (bwm_ppline_prr_switchover_rules[i].lookup_table > 0)
        {
            if (bpl->bpl_ipv6_disable && strcmp(bwm_ppline_prr_switchover_rules[i].addr_family, "ipv6") == 0)
            {
                SCHEMA_SET_STR(rule.action_type, "unreachable");
            }
            else
            {
                SCHEMA_SET_INT(rule.action_lookup_table, bwm_ppline_prr_switchover_rules[i].lookup_table);
            }
        }
        if (bwm_ppline_prr_switchover_rules[i].suppress_preflen >= 0)
        {
            SCHEMA_SET_INT(rule.action_suppress_preflen, bwm_ppline_prr_switchover_rules[i].suppress_preflen);
        }

        success &= bwm_ppline_prr_add(&rule);
    }

    /*
     * Marked traffic keeps using the main table:
     *
     * ip rule add pref 97 fwmark <fwmark> lookup main
     */
    for (size_t i = 0; bpl->bpl_prr_fwmark != 0 && i < ARRAY_LEN(bwm_ppline_addr_families); i++)
    {
        char rule_name[sizeof(BWM_PPLINE_PRR_FWMARK_NAME_PREFIX) + sizeof("ipv6")];

        SPRINTF(rule_name, BWM_PPLINE_PRR_FWMARK_NAME_PREFIX "%s", bwm_ppline_addr_families[i]);

        MEMZERO(rule);
        SCHEMA_SET_STR(rule.name, rule_name);
        SCHEMA_SET_STR(rule.addr_family, bwm_ppline_addr_families[i]);
        SCHEMA_SET_INT(rule.priority, BWM_PPLINE_PRR_FWMARK_PRIORITY);
        SCHEMA_SET_INT(rule.selector_fwmark, bpl->bpl_prr_fwmark);

        success &= bwm_ppline_prr_add(&rule);
    }

    if (!success) return false;

    LOG(NOTICE,
        "bwm_ppline: Policy routing rules for backup uplink switchover installed"
        " (priority %d, lookup table %d, fwmark %d, ipv4 + ipv6%s)",
        BWM_PPLINE_ROUTING_TABLE_PRIORITY,
        BWM_PPLINE_ROUTING_TABLE,
        bpl->bpl_prr_fwmark,
        bpl->bpl_ipv6_disable ? ", ipv6 unreachable" : "");
    return true;
}

/* Remove backup uplink switchover policy routing rules. */
static void bwm_ppline_policy_routing_switchover_deconfigure(void)
{
    char rule_name[sizeof(BWM_PPLINE_PRR_FWMARK_NAME_PREFIX) + sizeof("ipv6")];

    for (size_t i = 0; i < ARRAY_LEN(bwm_ppline_prr_switchover_rules); i++)
    {
        bwm_ppline_prr_del(bwm_ppline_prr_switchover_rules[i].name);
    }

    for (size_t i = 0; i < ARRAY_LEN(bwm_ppline_addr_families); i++)
    {
        SPRINTF(rule_name, BWM_PPLINE_PRR_FWMARK_NAME_PREFIX "%s", bwm_ppline_addr_families[i]);
        bwm_ppline_prr_del(rule_name);
    }

    LOG(NOTICE, "bwm_ppline: Policy routing rules for backup uplink switchover removed");
}

/* Remove the switchover policy routing rules, unless another pipeline still needs them */
static void bwm_ppline_policy_routing_switchover_release(void)
{
    struct bwm_ppline *bpl;

    ds_tree_foreach (&g_bwm_ppline_list, bpl)
    {
        if (bpl->bpl_prr_configured) return;
    }

    bwm_ppline_policy_routing_switchover_deconfigure();
}

/* Name of the output interface policy routing rule of an uplink interface */
static void bwm_ppline_prr_oif_name(const char *if_name, const char *addr_family, char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, BWM_PPLINE_PRR_OIF_NAME_PREFIX "%s.%s", if_name, addr_family);
}

/*
 * Install policy routing rules for the traffic bound to the uplink interface.
 *
 * These are needed so that for instance a Connectivity_Check probe via the
 * backup uplink works regardless if we have switched general traffic over to
 * the backup uplink or not (i.e. in the case of test connections).
 *
 * Example:
 * ip rule add pref 98 oif <backup uplink> lookup 100
 */
static bool bwm_ppline_policy_routing_oif_configure(struct bwm_ppline *bpl)
{
    bool success = true;

    for (size_t i = 0; i < ARRAY_LEN(bwm_ppline_addr_families); i++)
    {
        struct schema_Policy_Routing_Rule rule;
        char rule_name[sizeof(BWM_PPLINE_PRR_OIF_NAME_PREFIX) + C_IFNAME_LEN + sizeof(".ipv6")];

        bwm_ppline_prr_oif_name(bpl->bpl_if_name, bwm_ppline_addr_families[i], rule_name, sizeof(rule_name));

        MEMZERO(rule);
        SCHEMA_SET_STR(rule.name, rule_name);
        SCHEMA_SET_STR(rule.addr_family, bwm_ppline_addr_families[i]);
        SCHEMA_SET_INT(rule.priority, BWM_PPLINE_PRR_OIF_PRIORITY);
        SCHEMA_SET_STR(rule.selector_output_intf, bpl->bpl_if_name);  // match oif <backup uplink intf>
        if (bpl->bpl_ipv6_disable && strcmp(bwm_ppline_addr_families[i], "ipv6") == 0)
        {
            SCHEMA_SET_STR(rule.action_type, "unreachable");
        }
        else
        {
            SCHEMA_SET_INT(rule.action_lookup_table, BWM_PPLINE_ROUTING_TABLE);
        }

        success &= bwm_ppline_prr_add(&rule);
    }

    if (!success) return false;

    LOG(NOTICE,
        "bwm_ppline: %s: Output interface policy routing rules installed"
        " (priority %d, oif %s, lookup table %d, ipv4 + ipv6%s)",
        bpl->bpl_if_name,
        BWM_PPLINE_PRR_OIF_PRIORITY,
        bpl->bpl_if_name,
        BWM_PPLINE_ROUTING_TABLE,
        bpl->bpl_ipv6_disable ? ", ipv6 unreachable" : "");
    return true;
}

/* Remove the output interface policy routing rules of an uplink interface. */
static void bwm_ppline_policy_routing_oif_deconfigure(const char *if_name)
{
    for (size_t i = 0; i < ARRAY_LEN(bwm_ppline_addr_families); i++)
    {
        char rule_name[sizeof(BWM_PPLINE_PRR_OIF_NAME_PREFIX) + C_IFNAME_LEN + sizeof(".ipv6")];

        bwm_ppline_prr_oif_name(if_name, bwm_ppline_addr_families[i], rule_name, sizeof(rule_name));
        bwm_ppline_prr_del(rule_name);
    }

    LOG(NOTICE, "bwm_ppline: %s: Output interface policy routing rules removed", if_name);
}

/* =========================================================================
 * Connectivity check ("internet" probe test) on the backup uplink
 * ======================================================================= */

/* Name of the Connectivity_Check row of an uplink interface */
static void bwm_ppline_cc_name(const char *if_name, char *buf, size_t buf_len)
{
    snprintf(buf, buf_len, BWM_PPLINE_CC_NAME_PREFIX "%s", if_name);
}

/* Start Connectivity_Check probing the internet over the backup uplink */
static bool bwm_ppline_connectivity_check_start(struct bwm_ppline *bpl)
{
    struct schema_Connectivity_Check ccheck;
    char cc_name[C_IFNAME_LEN + sizeof(BWM_PPLINE_CC_NAME_PREFIX)];

    /* Configure only once per pipeline lifetime */
    if (bpl->bpl_conn_check_started) return true;

    bwm_ppline_cc_name(bpl->bpl_if_name, cc_name, sizeof(cc_name));

    MEMZERO(ccheck);
    SCHEMA_SET_STR(ccheck.name, cc_name);
    SCHEMA_SET_BOOL(ccheck.enable, true);
    SCHEMA_SET_STR(ccheck.if_name, bpl->bpl_if_name);
    SCHEMA_SET_STR(ccheck.type, "icmp");
    SCHEMA_SET_STR(ccheck.target, BWM_PPLINE_CC_TARGET);
    SCHEMA_SET_INT(ccheck.interval, BWM_PPLINE_CC_INTERVAL);
    SCHEMA_SET_INT(ccheck.timeout, BWM_PPLINE_CC_TIMEOUT);
    /* Signal to the controller that the device/OpenSync owns this row */
    STRSCPY(ccheck.other_config_keys[0], "owner");
    STRSCPY(ccheck.other_config[0], "device");
    ccheck.other_config_len = 1;
    ccheck.other_config_present = true;

    if (!ovsdb_table_upsert_simple(
                &table_Connectivity_Check,
                SCHEMA_COLUMN(Connectivity_Check, name),
                cc_name,
                &ccheck,
                false))
    {
        LOG(ERR, "bwm_ppline: %s: Failed to upsert Connectivity_Check %s", bpl->bpl_if_name, cc_name);
        return false;
    }

    bpl->bpl_conn_check_started = true;

    LOG(NOTICE,
        "bwm_ppline: %s: Started connectivity check %s (icmp %s, interval %d, timeout %d)",
        bpl->bpl_if_name,
        cc_name,
        BWM_PPLINE_CC_TARGET,
        BWM_PPLINE_CC_INTERVAL,
        BWM_PPLINE_CC_TIMEOUT);
    return true;
}

/* Remove the Connectivity_Check row of an uplink interface */
static bool bwm_ppline_connectivity_check_delete(const char *if_name)
{
    char cc_name[C_IFNAME_LEN + sizeof(BWM_PPLINE_CC_NAME_PREFIX)];

    bwm_ppline_cc_name(if_name, cc_name, sizeof(cc_name));

    return ovsdb_sync_delete_where(
            SCHEMA_TABLE(Connectivity_Check),
            ovsdb_where_simple(SCHEMA_COLUMN(Connectivity_Check, name), cc_name));
}

/* Remove the Connectivity_Check row inserted by this pipeline */
static bool bwm_ppline_connectivity_check_stop(struct bwm_ppline *bpl)
{
    bool deleted;

    if (!bpl->bpl_conn_check_started) return true;

    deleted = bwm_ppline_connectivity_check_delete(bpl->bpl_if_name);
    if (!deleted)
    {
        LOG(WARN, "bwm_ppline: %s: Failed to delete Connectivity_Check", bpl->bpl_if_name);
    }

    bpl->bpl_conn_check_started = false;
    bpl->bpl_cc_status_ok = false;

    LOG(NOTICE, "bwm_ppline: %s: Stopped connectivity check", bpl->bpl_if_name);
    return deleted;
}

/* =========================================================================
 * Connection_Manager_Uplink
 * ======================================================================= */

/* Upsert the Connection_Manager_Uplink row with the evaluated L2/L3 state. */
static bool bwm_ppline_cmu_upsert(struct bwm_ppline *bpl, bool insert)
{
    struct schema_Connection_Manager_Uplink cmu;

    MEMZERO(cmu);
    cmu._partial_update = true;
    SCHEMA_SET_STR(cmu.if_name, bpl->bpl_if_name);
    SCHEMA_SET_BOOL(cmu.has_L2, bpl->bpl_has_l2);
    SCHEMA_SET_BOOL(cmu.has_L3, bpl->bpl_has_l3);
    if (insert)
    {
        SCHEMA_SET_STR(cmu.if_type, bwm_ppline_cmu_if_type(bpl));
        SCHEMA_SET_BOOL(cmu.loop, false);
    }

    return ovsdb_table_upsert_simple(
            &table_Connection_Manager_Uplink,
            SCHEMA_COLUMN(Connection_Manager_Uplink, if_name),
            (char *)bpl->bpl_if_name,
            &cmu,
            false);
}

/* Delete the Connection_Manager_Uplink row of an uplink interface. Returns true if there was one. */
static bool bwm_ppline_cmu_delete(const char *if_name)
{
    return ovsdb_table_delete_simple(
                   &table_Connection_Manager_Uplink,
                   SCHEMA_COLUMN(Connection_Manager_Uplink, if_name),
                   if_name)
           > 0;
}

/* =========================================================================
 * Start/stop
 * ======================================================================= */

/* True if a non-empty inet_addr string is a valid, non-zero IPv4 address */
static bool bwm_ppline_inet_addr_valid(const char *inet_addr)
{
    return inet_addr != NULL && inet_addr[0] != '\0' && strcmp(inet_addr, "0.0.0.0") != 0;
}

/*
 * Seed the L2/L3 state from the current OVSDB contents.
 *  - Needed because rows may have existed in the OVSDB before the pipeline started
 *    and monitor registered.
 */
static void bwm_ppline_state_seed(struct bwm_ppline *bpl)
{
    struct schema_Wifi_Master_State mstate;
    struct schema_Wifi_Inet_State istate;

    MEMZERO(mstate);
    bpl->bpl_port_active = ovsdb_table_select_one(
                                   &table_Wifi_Master_State,
                                   SCHEMA_COLUMN(Wifi_Master_State, if_name),
                                   bpl->bpl_if_name,
                                   &mstate)
                           && mstate.port_state_exists && (strcmp(mstate.port_state, "active") == 0);

    MEMZERO(istate);
    bpl->bpl_ipaddr_valid = ovsdb_table_select_one(
                                    &table_Wifi_Inet_State,
                                    SCHEMA_COLUMN(Wifi_Inet_State, if_name),
                                    bpl->bpl_if_name,
                                    &istate)
                            && istate.inet_addr_exists && bwm_ppline_inet_addr_valid(istate.inet_addr);

    bwm_ppline_eval(bpl);
}

bool bwm_ppline_start(bwm_ppline_t *ppline)
{
    if (ppline->bpl_started) return true;

    if (!bwm_ppline_inet_configure(ppline))
    {
        LOG(ERR, "bwm_ppline: %s: Error configuring the interface, not starting", ppline->bpl_if_name);
        return false;
    }

    /* Make sure traffic bound to the backup uplink uses its routing table. */
    if (!bwm_ppline_policy_routing_oif_configure(ppline))
    {
        LOG(WARN,
            "bwm_ppline: %s: Error configuring output interface policy routing,"
            " the connectivity check may not work",
            ppline->bpl_if_name);
    }

    /* Install policy routing rules to switch default traffic to the backup uplink
     * (unless this is a test connection). */
    if (!ppline->bpl_test_connection)
    {
        if (!bwm_ppline_policy_routing_switchover_configure(ppline))
        {
            LOG(ERR, "bwm_ppline: %s: Error configuring policy routing, not starting", ppline->bpl_if_name);

            /* Remove partially installed rules before the route rows that stale cleanup relies on */
            bwm_ppline_policy_routing_switchover_release();
            bwm_ppline_policy_routing_oif_deconfigure(ppline->bpl_if_name);
            bwm_ppline_inet_deconfigure(ppline);
            return false;
        }
        ppline->bpl_prr_configured = true;
    }

    ppline->bpl_started = true;

    LOG(NOTICE,
        "bwm_ppline: %s: Started pipeline (if_type=%s, inet_mode=%s, test_connection=%d)",
        ppline->bpl_if_name,
        ppline->bpl_if_type,
        bwm_ppline_inet_mode_str(ppline->bpl_inet_mode),
        ppline->bpl_test_connection);

    bwm_ppline_state_seed(ppline);

    return true;
}

/* Stop the pipeline */
void bwm_ppline_stop(bwm_ppline_t *ppline)
{
    if (!ppline->bpl_started) return;

    ppline->bpl_started = false;

    /* Tear down in reverse order: the connectivity check goes first */
    bwm_ppline_connectivity_check_stop(ppline);

    /* Reset link state; stop is caller-initiated so no events are emitted */
    ppline->bpl_port_active = false;
    ppline->bpl_ipaddr_valid = false;
    ppline->bpl_cc_status_ok = false;
    ppline->bpl_has_l2 = false;
    ppline->bpl_has_l3 = false;
    ppline->bpl_conn_check_ok = false;

    /* Remove the Connection_Manager_Uplink row, if it is there */
    if (bwm_ppline_cmu_delete(ppline->bpl_if_name))
    {
        LOG(INFO, "bwm_ppline: %s: Removed Connection_Manager_Uplink row", ppline->bpl_if_name);
    }
    ppline->bpl_cmu_inserted = false;

    /*
     * Remove the switchover policy routing rules when the last pipeline using them stops.
     * Test connections never install them, so they never remove them either.
     */
    if (ppline->bpl_prr_configured)
    {
        ppline->bpl_prr_configured = false;
        bwm_ppline_policy_routing_switchover_release();
    }

    bwm_ppline_policy_routing_oif_deconfigure(ppline->bpl_if_name);

    bwm_ppline_inet_deconfigure(ppline);

    LOG(NOTICE, "bwm_ppline: %s: Stopped pipeline", ppline->bpl_if_name);
}

/* =========================================================================
 * Stale configuration cleanup
 * ======================================================================= */

/* Remove what a pipeline of this interface left behind */
static void bwm_ppline_cleanup_stale_if(const char *if_name)
{
    LOG(NOTICE, "bwm_ppline: %s: Removing stale pipeline configuration", if_name);

    bwm_ppline_connectivity_check_delete(if_name);
    bwm_ppline_cmu_delete(if_name);
    bwm_ppline_policy_routing_oif_deconfigure(if_name);
    bwm_ppline_inet_static_deconfigure(if_name);
}

void bwm_ppline_cleanup_stale(void)
{
    json_int_t table = BWM_PPLINE_ROUTING_TABLE;
    struct schema_Wifi_Route_Config *routes4;
    struct schema_Wifi_Route6_Config *routes6;
    bool any_stale = false;
    int count;
    int i;

    if (!bwm_ppline_init()) return;

    /* The static routes in our routing table tell which interfaces had a
     * pipeline: they are inserted first and deleted last */
    routes4 = ovsdb_table_select_typed(
            &table_Wifi_Route_Config,
            SCHEMA_COLUMN(Wifi_Route_Config, table),
            OCLM_INT,
            &table,
            &count);
    for (i = 0; i < count; i++)
    {
        if (!routes4[i].if_name_exists) continue;

        bwm_ppline_cleanup_stale_if(routes4[i].if_name);
        any_stale = true;
    }
    FREE(routes4);

    /* The IPv6 routes of the interfaces handled above are already deleted */
    routes6 = ovsdb_table_select_typed(
            &table_Wifi_Route6_Config,
            SCHEMA_COLUMN(Wifi_Route6_Config, table),
            OCLM_INT,
            &table,
            &count);
    for (i = 0; i < count; i++)
    {
        if (!routes6[i].if_name_exists) continue;

        bwm_ppline_cleanup_stale_if(routes6[i].if_name);
        any_stale = true;
    }
    FREE(routes6);

    /* Remove the shared switchover rules only if a pipeline left something behind */
    if (any_stale) bwm_ppline_policy_routing_switchover_deconfigure();
}

/* =========================================================================
 * L2/L3 state evaluation
 * ======================================================================= */

/* Keep the Connection_Manager_Uplink row in sync with the evaluated state */
static void bwm_ppline_cmu_sync(struct bwm_ppline *bpl)
{
    /* Test connections do not insert CMU rows */
    if (bpl->bpl_test_connection) return;

    if (!bpl->bpl_cmu_inserted)
    {
        /* Insert the row only once the uplink is fully up */
        if (!(bpl->bpl_has_l2 && bpl->bpl_has_l3)) return;

        if (!bwm_ppline_cmu_upsert(bpl, true))
        {
            LOG(WARN, "bwm_ppline: %s: Error upserting Connection_Manager_Uplink", bpl->bpl_if_name);
            return;
        }
        bpl->bpl_cmu_inserted = true;

        LOG(NOTICE,
            "bwm_ppline: %s: Upserted Connection_Manager_Uplink"
            " (if_type=%s, has_L2=true, has_L3=true, loop=false)",
            bpl->bpl_if_name,
            bwm_ppline_cmu_if_type(bpl));
        return;
    }

    /* Row present: keep has_L2/has_L3 up to date */
    if (!bwm_ppline_cmu_upsert(bpl, false))
    {
        LOG(WARN, "bwm_ppline: %s: Error updating Connection_Manager_Uplink", bpl->bpl_if_name);
    }
}

static void bwm_ppline_event_emit(struct bwm_ppline *bpl, enum bwm_ppline_event event)
{
    struct bwm_ppline_status status = {
        .has_L2 = bpl->bpl_has_l2,
        .has_L3 = bpl->bpl_has_l3,
        .conn_check_ok = bpl->bpl_conn_check_ok,
    };

    if (bpl->bpl_event_cb == NULL) return;
    bpl->bpl_event_cb(bpl, event, status);
}

/* Re-evaluate has_L2/has_L3/conn_check_ok, sync the CMU row and report transitions */
static void bwm_ppline_eval(struct bwm_ppline *bpl)
{
    const bool has_l2 = bpl->bpl_port_active;
    const bool has_l3 = bpl->bpl_port_active && bpl->bpl_ipaddr_valid;

    /* cc_status_ok implies L2 and L3; still check all the flags to make
     * sure we don't decide on any stale rows, or if L2/L3 events would
     * arrive sooner than connectivity check would react */
    const bool conn_check_ok = bpl->bpl_cc_status_ok && has_l2 && has_l3;
    const bool l2_changed = (has_l2 != bpl->bpl_has_l2);
    const bool l3_changed = (has_l3 != bpl->bpl_has_l3);
    const bool cc_changed = (conn_check_ok != bpl->bpl_conn_check_ok);

    if (!l2_changed && !l3_changed && !cc_changed) return;

    bpl->bpl_has_l2 = has_l2;
    bpl->bpl_has_l3 = has_l3;
    bpl->bpl_conn_check_ok = conn_check_ok;

    LOG(INFO,
        "bwm_ppline: %s: Link state: has_L2=%d has_L3=%d conn_check_ok=%d",
        bpl->bpl_if_name,
        has_l2,
        has_l3,
        conn_check_ok);

    bwm_ppline_cmu_sync(bpl);

    /* Up transitions report L2 before L3 before conn check; down transitions in reverse */
    if (l2_changed && has_l2) bwm_ppline_event_emit(bpl, BWM_PPLINE_L2_UP);
    if (l3_changed && has_l3) bwm_ppline_event_emit(bpl, BWM_PPLINE_L3_UP);
    if (cc_changed && conn_check_ok) bwm_ppline_event_emit(bpl, BWM_PPLINE_CONN_CHECK_OK);
    if (cc_changed && !conn_check_ok) bwm_ppline_event_emit(bpl, BWM_PPLINE_CONN_CHECK_NOK);
    if (l3_changed && !has_l3) bwm_ppline_event_emit(bpl, BWM_PPLINE_L3_DOWN);
    if (l2_changed && !has_l2) bwm_ppline_event_emit(bpl, BWM_PPLINE_L2_DOWN);

    /* Only start probing for internet connectivity once the uplink gets L3 */
    if (l3_changed && has_l3 && bpl->bpl_conn_check_enabled)
    {
        bwm_ppline_connectivity_check_start(bpl);
    }
}

/* =========================================================================
 * OVSDB monitors
 * ======================================================================= */

/* Wifi_Inet_State monitor callback */
static void bwm_ppline_wis_cb(
        ovsdb_update_monitor_t *mon,
        struct schema_Wifi_Inet_State *old,
        struct schema_Wifi_Inet_State *new)
{
    struct bwm_ppline *bpl;
    const char *if_name = (mon->mon_type == OVSDB_UPDATE_DEL) ? old->if_name : new->if_name;

    bpl = ds_tree_find(&g_bwm_ppline_list, (void *)if_name);
    if (bpl == NULL || !bpl->bpl_started) return;

    if (mon->mon_type == OVSDB_UPDATE_DEL)
    {
        bpl->bpl_ipaddr_valid = false;
    }
    else
    {
        bpl->bpl_ipaddr_valid = new->inet_addr_exists &&bwm_ppline_inet_addr_valid(new->inet_addr);
    }

    bwm_ppline_eval(bpl);
}

/* Wifi_Master_State monitor callback */
static void bwm_ppline_wms_cb(
        ovsdb_update_monitor_t *mon,
        struct schema_Wifi_Master_State *old,
        struct schema_Wifi_Master_State *new)
{
    struct bwm_ppline *bpl;
    const char *if_name = (mon->mon_type == OVSDB_UPDATE_DEL) ? old->if_name : new->if_name;

    bpl = ds_tree_find(&g_bwm_ppline_list, (void *)if_name);
    if (bpl == NULL || !bpl->bpl_started) return;

    if (mon->mon_type == OVSDB_UPDATE_DEL)
    {
        bpl->bpl_port_active = false;
    }
    else
    {
        bpl->bpl_port_active = new->port_state_exists && (strcmp(new->port_state, "active") == 0);
    }

    bwm_ppline_eval(bpl);
}

/* Connectivity_Check monitor callback */
static void bwm_ppline_cc_cb(
        ovsdb_update_monitor_t *mon,
        struct schema_Connectivity_Check *old,
        struct schema_Connectivity_Check *new)
{
    struct bwm_ppline *bpl;
    const struct schema_Connectivity_Check *row = (mon->mon_type == OVSDB_UPDATE_DEL) ? old : new;
    char cc_name[C_IFNAME_LEN + sizeof(BWM_PPLINE_CC_NAME_PREFIX)];

    if (row == NULL || !row->if_name_exists) return;

    bpl = ds_tree_find(&g_bwm_ppline_list, (void *)row->if_name);
    if (bpl == NULL || !bpl->bpl_started) return;

    /* Double-check this is the Connectivity_Check row we have configured */
    bwm_ppline_cc_name(bpl->bpl_if_name, cc_name, sizeof(cc_name));
    if (strcmp(row->name, cc_name) != 0) return;

    if (mon->mon_type == OVSDB_UPDATE_DEL)
    {
        bpl->bpl_cc_status_ok = false;
    }
    else
    {
        if (!ovsdb_update_changed(mon, SCHEMA_COLUMN(Connectivity_Check, status))) return;

        bpl->bpl_cc_status_ok = row->status_exists && (strcmp(row->status, "ok") == 0);
    }

    bwm_ppline_eval(bpl);
}
