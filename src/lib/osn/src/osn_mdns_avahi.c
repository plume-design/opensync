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

#include "avahi.h"
#include "log.h"
#include "memutil.h"
#include "osn_mdns.h"

struct osn_mdns
{
    avahi_t om_avahi;
};

osn_mdns_t *osn_mdns_new(const char *name)
{
    osn_mdns_t *self = CALLOC(1, sizeof(*self));

    if (!avahi_init(&self->om_avahi, name))
    {
        LOG(ERR, "mdns: %s: Error creating avahi instance", name);
        FREE(self);
        return NULL;
    }

    return self;
}

bool osn_mdns_service_type_set(osn_mdns_t *self, const char *service_type)
{
    return avahi_set_service_type(&self->om_avahi, service_type);
}

bool osn_mdns_interface_set(osn_mdns_t *self, const char *if_name)
{
    return avahi_set_interface(&self->om_avahi, if_name);
}

bool osn_mdns_addr_family_set(osn_mdns_t *self, int addr_family)
{
    return avahi_set_addr_family(&self->om_avahi, addr_family);
}

bool osn_mdns_txt_filter_set(osn_mdns_t *self, const char *const keys[], int keys_len)
{
    return avahi_set_txt_filter(&self->om_avahi, keys, keys_len);
}

bool osn_mdns_enable_set(osn_mdns_t *self, bool enable)
{
    return avahi_set_enabled(&self->om_avahi, enable);
}

bool osn_mdns_apply(osn_mdns_t *self)
{
    return avahi_apply(&self->om_avahi);
}

bool osn_mdns_del(osn_mdns_t *self)
{
    bool rv = avahi_fini(&self->om_avahi);

    FREE(self);

    return rv;
}

bool osn_mdns_notify_service_set(osn_mdns_t *self, osn_mdns_service_notify_fn_t *fn)
{
    return avahi_set_notify_fn(&self->om_avahi, fn);
}
