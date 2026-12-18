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

#include "log.h"
#include "memutil.h"
#include "osn_socks5_client.h"
#include "socks5_hevtun.h"

struct osn_socks5_client
{
    socks5_hevtun_t os_hevtun;
};

osn_socks5_client_t *osn_socks5_client_new(const char *name, const osn_ipany_addr_t *addr)
{
    osn_socks5_client_t *self = CALLOC(1, sizeof(*self));

    if (!socks5_hevtun_init(&self->os_hevtun, name, addr))
    {
        LOG(ERR, "osn_socks5_client: %s: Error creating hev-socks5-tunnel instance", name);
        FREE(self);
        return NULL;
    }

    return self;
}

bool osn_socks5_client_address_set(osn_socks5_client_t *self, const osn_ipany_addr_t *addr)
{
    return socks5_hevtun_address_set(&self->os_hevtun, addr);
}

bool osn_socks5_client_port_set(osn_socks5_client_t *self, int port)
{
    return socks5_hevtun_port_set(&self->os_hevtun, port);
}

bool osn_socks5_client_udp_relay_set(osn_socks5_client_t *self, enum osn_socks5_client_udp_relay udp_relay)
{
    return socks5_hevtun_udp_relay_set(&self->os_hevtun, udp_relay);
}

bool osn_socks5_client_user_pass_set(osn_socks5_client_t *self, const char *username, const char *password)
{
    return socks5_hevtun_user_pass_set(&self->os_hevtun, username, password);
}

bool osn_socks5_client_mark_set(osn_socks5_client_t *self, int mark)
{
    return socks5_hevtun_mark_set(&self->os_hevtun, mark);
}

bool osn_socks5_client_notify_cb_set(osn_socks5_client_t *self, osn_socks5_client_notify_fn_t *fn)
{
    return socks5_hevtun_notify_cb_set(&self->os_hevtun, fn);
}

bool osn_socks5_client_apply(osn_socks5_client_t *self)
{
    return socks5_hevtun_apply(&self->os_hevtun);
}

bool osn_socks5_client_del(osn_socks5_client_t *self)
{
    bool rv = socks5_hevtun_fini(&self->os_hevtun);

    FREE(self);

    return rv;
}
