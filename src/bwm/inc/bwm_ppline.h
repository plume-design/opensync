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
 * BWM pipeline
 *
 * Brings up a backup uplink on an interface and, unless this is a test
 * connection, switches the default traffic over to it:
 *
 *  - configures the interface (Wifi_Inet_Config): DHCP client, or static
 *    configuration (optional static addresses + static default routes)
 *  - installs the backup uplink policy routing rules
 *  - evaluates the uplink L2/L3 state from Wifi_Master_State/Wifi_Inet_State
 *  - when the link is up inserts the Connection_Manager_Uplink row for the
 *    interface
 *  - optionally probes the internet over the uplink (Connectivity_Check)
 *
 * State transitions are reported through an optional event callback.
 *
 * To be used by modules that somehow manage "alternative WAN links", such as
 *  - STA backup uplinks (DHCP)
 *  - SOCKS5 proxy client tunnels (static).
 *
 * Limitation: all pipelines share one routing table and one set of switchover
 * policy routing rules. Pipelines in different processes must not be started
 * at the same time.
 */
#ifndef BWM_PPLINE_H_INCLUDED
#define BWM_PPLINE_H_INCLUDED

#include <stdbool.h>

#include "osn_types.h"

typedef struct bwm_ppline bwm_ppline_t;

enum bwm_ppline_event
{
    BWM_PPLINE_L2_UP,
    BWM_PPLINE_L3_UP,
    BWM_PPLINE_CONN_CHECK_OK,
    BWM_PPLINE_CONN_CHECK_NOK,
    BWM_PPLINE_L3_DOWN,
    BWM_PPLINE_L2_DOWN,
};

struct bwm_ppline_status
{
    bool has_L2;
    bool has_L3;
    bool conn_check_ok;
};

/* How the IP configuration of the uplink interface is handled */
enum bwm_ppline_inet_mode
{
    /* A DHCP client is run on the interface, default routes from DHCP */
    BWM_PPLINE_INET_MODE_DHCP,

    /* Static configuration: optional static IPv4/IPv6 addresses
     * (see bwm_ppline_set_static_address_*()), static default routes
     * via the interface are installed */
    BWM_PPLINE_INET_MODE_STATIC,
};

/* Event reporting callback function type */
typedef void bwm_ppline_event_cb_fn_t(
        bwm_ppline_t *ppline,
        enum bwm_ppline_event event,
        struct bwm_ppline_status status);

/*
 * Create a new bwm_ppline object.
 *
 * `if_type` is the Wifi_Inet_Config:if_type of the interface. The
 * Connection_Manager_Uplink:if_type of the uplink is `if_type` in DHCP inet
 * mode and "backup" in static inet mode.
 *
 * Returns NULL if a pipeline for `if_name` already exists.
 */
bwm_ppline_t *bwm_ppline_new(const char *if_name, const char *if_type);

/* Register an optional event reporting callback. Call before _start(). */
void bwm_ppline_event_cb_init(bwm_ppline_t *ppline, bwm_ppline_event_cb_fn_t *cb);

/*
 * Set the Wifi_Inet_Config:role value to be configured verbatim on the
 * uplink interface when the pipeline starts. Call before _start().
 *
 * This is needed so that the interface stats start collecting immediately
 * after we bring up the uplink, not waiting for controller connection
 * to be established again.
 */
void bwm_ppline_set_inet_role(bwm_ppline_t *ppline, const char *inet_role);

/*
 * Mark this pipeline as a "test connection": the uplink is brought up and its
 * connectivity state reported, but the device never switches default traffic to it,
 * and no CMU row is inserted.
 *
 * Call it before _start(); the default is false.
 */
void bwm_ppline_set_test_connection(bwm_ppline_t *ppline, bool test_connection);

/*
 * Set how the IP configuration of the uplink interface is handled.
 *
 * Call it before _start(); the default is BWM_PPLINE_INET_MODE_DHCP.
 */
void bwm_ppline_set_inet_mode(bwm_ppline_t *ppline, enum bwm_ppline_inet_mode inet_mode);

/*
 * Set the static IPv4 address (with prefix) of the uplink interface.
 * Only used in BWM_PPLINE_INET_MODE_STATIC.
 *
 * Optional, call it before _start(); the default is no address.
 */
bool bwm_ppline_set_static_address_ipv4(bwm_ppline_t *ppline, osn_ip_addr_t ip_addr);

/*
 * Set the static IPv6 address (with prefix) of the uplink interface.
 * Only used in BWM_PPLINE_INET_MODE_STATIC.
 *
 * Optional, call it before _start(); the default is no address.
 */
bool bwm_ppline_set_static_address_ipv6(bwm_ppline_t *ppline, osn_ip6_addr_t ip6_addr);

/*
 * Set the firewall mark of the traffic that must keep using the main routing
 * table after the switchover, for instance the connections of a proxy client
 * to its proxy server, which must not loop back into the uplink interface.
 *
 * Call it before _start(); the default is 0: no such traffic.
 */
void bwm_ppline_set_policy_routing_fwmark(bwm_ppline_t *ppline, int fwmark);

/*
 * Enable or disable probing the internet over the uplink (Connectivity_Check)
 * once it gets L3. The probe may be ICMP, so it must be disabled for uplinks
 * that do not support it.
 *
 * Call it before _start(); the default is true.
 */
void bwm_ppline_set_connectivity_check(bwm_ppline_t *ppline, bool connectivity_check);

/*
 * Disable IPv6 over the uplink.
 *
 * For IPv6 traffic, an appropriate unreachable policy routing is installed,
 * and in static inet mode no IPv6 default route is installed.
 *
 * Call it before _start(); the default is false.
 */
void bwm_ppline_set_ipv6_disable(bwm_ppline_t *ppline, bool disable);

/*
 * Start the pipeline: configure the interface according to the inet mode,
 * install the backup uplink policy routing rules and start
 * evaluating the uplink state.
 */
bool bwm_ppline_start(bwm_ppline_t *ppline);

/*
 * Stop the pipeline: remove the CMU row, revert the
 * interface configuration and remove the policy routing rules
 * (the switchover ones when this is the last active pipeline).
 */
void bwm_ppline_stop(bwm_ppline_t *ppline);

/* Unregister the pipeline (stopping it first if active) and free it. */
void bwm_ppline_del(bwm_ppline_t *ppline);

/* Get the interface name associated with the pipeline. */
const char *bwm_ppline_if_name_get(const bwm_ppline_t *ppline);

/* Get a string representation of a bwm_ppline event. */
const char *bwm_ppline_event_str(enum bwm_ppline_event event);

/*
 * Remove the configuration that static inet mode pipelines left behind if
 * the process exited without stopping them.
 *
 * Call it once at start, before creating any pipeline.
 */
void bwm_ppline_cleanup_stale(void);

#endif /* BWM_PPLINE_H_INCLUDED */
