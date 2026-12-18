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

#ifndef BWM_STA_H_INCLUDED
#define BWM_STA_H_INCLUDED

#include <stdbool.h>

#include "const.h"

/* STA backup uplink configuration of one policy */
struct bwm_sta_config
{
    char sc_ssid[36 + 1];                     /* SSID */
    char sc_key[128 + 1];                     /* PSK / passphrase */
    char sc_encryption[32];                   /* Encryption type (e.g., "WPA-PSK", "SAE") */
    char sc_ifname[C_IFNAME_LEN];             /* Restrict to this VIF only (empty = all) */
    char sc_connectivity_check[C_IFNAME_LEN]; /* Connectivity_Check row name for conditional
                                               * mode (empty = unconditional) */
    char sc_inet_role[64 + 1];                /* Wifi_Inet_Config:role to set verbatim on the STA
                                               * uplink interface (empty = not set) */
    bool sc_test_connection;                  /* True if this policy only tests the STA uplink
                                               * (status is reported, but we never switch to it) */
    bool sc_scan_timeout_exists;              /* True when a scan timeout is configured */
    int sc_scan_timeout;                      /* Cascade timeout in seconds: how long this policy
                                               * gets to associate before it's marked failed and
                                               * the next-best sibling is tried. Must be > 0. */
};

bool bwm_sta_init(void);

/* Remove all the policies and deconfigure what they configured.
 * To be called at exit, before stopping OVSDB. */
void bwm_sta_fini(void);

/* Add or update the policy identified by `policy_uuid` */
void bwm_sta_config_update(const char *policy_uuid, int wan_priority, const struct bwm_sta_config *sta_cfg);

/* Remove the policy identified by `policy_uuid`; no-op if there is none */
void bwm_sta_config_remove(const char *policy_uuid);

#endif /* BWM_STA_H_INCLUDED */
