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

#ifndef BWM_SOCKS5_H_INCLUDED
#define BWM_SOCKS5_H_INCLUDED

#include <stdbool.h>

/**
 * SOCKS5 type of Internet backup.
 *
 * One SOCKS5 proxy client (a SOCKS5_Config row) is configured for each
 * SOCKS5 backup proxy service discovered on the LAN (Discovered_Service).
 *
 * If a connectivity check of the main Internet link is configured, then for
 * as long as it reports a failure the traffic is switched over to the active
 * proxy client of the highest priority service.
 *
 * This is an opaque type.
 *
 * At most one instance exists at a time.
 */
typedef struct socks5_backup socks5_backup_t;

/**
 * Create the SOCKS5 backup instance.
 *
 * @param[in] name  friendly name of this SOCKS5 backup
 *
 * @return the new instance or NULL if an instance already exists.
 */
socks5_backup_t *bwm_socks5_backup_create(const char *name);

/**
 * Get the SOCKS5 backup instance.
 *
 * @return the instance or NULL if none exists at the moment.
 */
socks5_backup_t *bwm_socks5_backup_get(void);

/**
 * Enable or disable this SOCKS5 backup.
 */
bool bwm_socks5_backup_enable_set(socks5_backup_t *self, bool enable);

/**
 * Set the Discovered_Service::source to match for discovered LAN SOCKS5
 * proxy services.
 *
 * @param[in] mdns_source  source name, NULL to unset
 */
bool bwm_socks5_backup_mdns_source_set(socks5_backup_t *self, const char *mdns_source);

/**
 * Set the Connectivity_Check row name to use for the main Internet link
 * health evaluation.
 *
 * If not set, the traffic is never switched over to the backup.
 *
 * @param[in] connectivity_check  row name, NULL to unset
 */
bool bwm_socks5_backup_connectivity_check_set(socks5_backup_t *self, const char *connectivity_check);

/**
 * Set the SOCKS5 proxy authentication credentials.
 *
 * @return false if not both username and password are set (non-empty). The
 *         current credentials are left unchanged in that case.
 */
bool bwm_socks5_backup_credentials_set(socks5_backup_t *self, const char *username, const char *password);

/**
 * Unset the SOCKS5 proxy authentication credentials: no authentication.
 */
bool bwm_socks5_backup_credentials_unset(socks5_backup_t *self);

/**
 * Apply the configuration after it was changed with the setters above.
 */
bool bwm_socks5_backup_apply(socks5_backup_t *self);

/**
 * Delete the SOCKS5 backup instance and the proxy clients it configured.
 * The traffic is switched back to the main link if needed.
 */
bool bwm_socks5_backup_delete(socks5_backup_t *self);

/**
 * Initialize OVSDB handling and clean up the proxy clients and the backup
 * pipeline left behind by a previous BWM instance. Call at manager start,
 * before any other function.
 */
bool bwm_socks5_init(void);

/**
 * Finalize the BWM SOCKS5 subsystem.
 *
 * Switches the traffic back to the main link and removes the configured proxy
 * clients.
 * Needs OVSDB.
 */
void bwm_socks5_fini(void);

#endif /* BWM_SOCKS5_H_INCLUDED */
