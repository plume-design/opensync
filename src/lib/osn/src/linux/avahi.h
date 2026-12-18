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

#ifndef AVAHI_H_INCLUDED
#define AVAHI_H_INCLUDED

#include <stdbool.h>

#include "const.h"
#include "ds_tree.h"
#include "execsh.h"
#include "osn_mdns.h"

typedef struct avahi avahi_t;

/* avahi-browse stdout lines may be large (mostly due to the TXT record),
 * so they need a larger line buffer than the execsh default.
 * This should fit any RFC 6762 compliant record (mDNS packet <= 9000 bytes)
 * with ordinary content. Any longer non-compliant lines will be dropped. */
#define AVAHI_BROWSE_LINE_MAX 16384

/* A service discovered by one avahi_t instance, keyed by (name, addr_family)
 * of the embedded OSN struct */
struct avahi_service
{
    struct osn_mdns_discovered_service as_svc;
    bool as_resolved; /* '=' seen: hostname, address, port and txt are valid and the service was reported */

    ds_tree_node_t as_tnode;
};

/*
 * One mDNS service browser: maps to one avahi-browse process. All instances
 * share a single avahi-daemon that is restarted whenever any instance changes.
 */
struct avahi
{
    char *av_name; /* Unique instance name */
    bool av_enabled;
    char *av_service_type; /* DNS-SD service type, e.g. _backup._tcp */
    char av_interface[C_IFNAME_LEN];
    int av_addr_family; /* AF_INET, AF_INET6 or AF_UNSPEC for both */
    char av_txt_filter[OSN_MDNS_TXT_FILTER_MAX][OSN_MDNS_TXT_KEY_LEN];
    int av_txt_filter_len;                      /* 0: report all TXT keys */
    osn_mdns_service_notify_fn_t *av_notify_fn; /* Discovery callback, or NULL if none */

    execsh_async_t av_browse;                  /* avahi-browse process */
    bool av_browse_stopping;                   /* avahi-browse is being stopped */
    char av_browse_buf[AVAHI_BROWSE_LINE_MAX]; /* Buffer for avahi-browse output  -- lines may be pretty large */
    bool av_browse_discard;                    /* Dropping the rest of a line longer than our io buffer */

    ds_tree_t av_services; /* Services discovered by this instance */

    ds_tree_node_t av_tnode;
};

/* Initialize the object and register it in the list of instances. The
 * interface defaults to the LAN bridge, the address family to AF_UNSPEC. */
bool avahi_init(avahi_t *self, const char *name);

/* Stop browsing, deregister the instance and release its resources. The
 * remaining instances and the daemon are reconfigured. */
bool avahi_fini(avahi_t *self);

bool avahi_set_enabled(avahi_t *self, bool enabled);
bool avahi_set_service_type(avahi_t *self, const char *service_type);
bool avahi_set_interface(avahi_t *self, const char *if_name);
bool avahi_set_addr_family(avahi_t *self, int addr_family);
bool avahi_set_txt_filter(avahi_t *self, const char *const keys[], int keys_len);
bool avahi_set_notify_fn(avahi_t *self, osn_mdns_service_notify_fn_t *fn);

/* Apply the configuration of all instances on the system: rewrite the
 * avahi-daemon config, restart the daemon and all avahi-browse processes. */
bool avahi_apply(avahi_t *self);

/* Forget all services discovered by this instance, reporting the resolved
 * ones as removed */
void avahi_services_flush(avahi_t *self);

/* Flush all services discovered by all instances,
 * reporting the resolved ones as removed */
void avahi_services_flush_all(void);

#endif /* AVAHI_H_INCLUDED */
