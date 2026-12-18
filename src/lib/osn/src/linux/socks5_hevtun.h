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

#ifndef SOCKS5_HEVTUN_H_INCLUDED
#define SOCKS5_HEVTUN_H_INCLUDED

#include <ev.h>
#include <stdbool.h>

#include "const.h"
#include "ds_tree.h"
#include "execsh.h"
#include "osn_socks5_client.h"
#include "osn_types.h"

typedef struct socks5_hevtun socks5_hevtun_t;

/*
 * One SOCKS5 tunnel.
 * - maps to one hev-socks5-tunnel process.
 */
struct socks5_hevtun
{
    char *ht_name;                                 /* Unique friendly instance name */
    osn_ipany_addr_t ht_address;                   /* SOCKS5 proxy address */
    int ht_port;                                   /* SOCKS5 proxy port */
    enum osn_socks5_client_udp_relay ht_udp_relay; /* UDP relay mode */
    char ht_username[OSN_SOCKS5_CLIENT_CRED_LEN];  /* Optional username for SOCKS5 authentication */
    char ht_password[OSN_SOCKS5_CLIENT_CRED_LEN];  /* Optional password for SOCKS5 authentication */
    int ht_mark;                                   /* Socket mark on the connections to the proxy, 0: none */

    int ht_seq_num;                   /* 1..OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE once assigned */
    char ht_if_name[C_IFNAME_LEN];    /* TUN interface name, derived from ht_seq_num */
    char ht_conf_file[C_MAXPATH_LEN]; /* hev-socks5-tunnel config file, derived from ht_seq_num */

    bool ht_applied;  /* The current config is applied on the system */
    bool ht_stopping; /* A process exit is expected: we are stopping it */

    enum osn_socks5_client_status ht_status;     /* SOCKS5 client status */
    osn_socks5_client_notify_fn_t *ht_status_cb; /* Status change callback, or NULL */

    execsh_async_t ht_proc; /* hev-socks5-tunnel process handle */

    /* SOCKS5 server probe: */
    ev_timer ht_probe_timer; /* Periodic SOCKS5 server probe */
    execsh_async_t ht_probe; /* Probe script process handle */
    bool ht_probe_stopping;  /* The probe is being killed: its exit is not a result */
    int ht_probe_fails;      /* Consecutive failed probes */
    char ht_probe_msg[128];  /* Reason given by the last failed probe */

    ds_tree_node_t ht_tnode;
};

/* Initialize the SOCKS5 tunnel object with the given name and address */
bool socks5_hevtun_init(socks5_hevtun_t *self, const char *name, const osn_ipany_addr_t *address);

/* Finalize the SOCKS5 tunnel object, stopping the process and releasing resources */
bool socks5_hevtun_fini(socks5_hevtun_t *self);

/* Setters APIs.
 *   - A changed value marks the config as not applied, the next apply will restart the tunnel
 */
bool socks5_hevtun_address_set(socks5_hevtun_t *self, const osn_ipany_addr_t *address);
bool socks5_hevtun_port_set(socks5_hevtun_t *self, int port);
bool socks5_hevtun_udp_relay_set(socks5_hevtun_t *self, enum osn_socks5_client_udp_relay udp_relay);
bool socks5_hevtun_user_pass_set(socks5_hevtun_t *self, const char *username, const char *password);

/* Socket mark on hev-socks5-tunnel's connections to the proxy, 0 for none.
 *   - The server probe is not marked.
 */
bool socks5_hevtun_mark_set(socks5_hevtun_t *self, int mark);

/* Set the status change notification callback. */
bool socks5_hevtun_notify_cb_set(socks5_hevtun_t *self, osn_socks5_client_notify_fn_t *fn);

/* Apply the current configuration.
 *   - Writes the config and starts hev-socks5-tunnel, restarting it if the config
 *     changed or the process is gone.
 *   - No-op if applied and running.
 */
bool socks5_hevtun_apply(socks5_hevtun_t *self);

/* Exposed for unit tests */
int socks5_hevtun_seq_num_assign(void);
bool socks5_hevtun_config_write(socks5_hevtun_t *self);
bool socks5_hevtun_probe_start(socks5_hevtun_t *self);
extern const char *socks5_hevtun_probe_script;

#endif /* SOCKS5_HEVTUN_H_INCLUDED */
