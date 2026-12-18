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
 * STA backup: OVSDB northbound configuration
 *
 * Monitors WAN_Config and maps its type=sta rows (STA backup uplink policies)
 * to bwm_sta. Rows of other types are ignored.
 */

#include <stdlib.h>
#include <string.h>

#include "const.h"
#include "log.h"
#include "ovsdb_table.h"
#include "ovsdb_update.h"
#include "schema.h"
#include "util.h"

#include "bwm_main_sta.h"
#include "bwm_sta.h"

#define MODULE_ID LOG_MODULE_ID_MAIN

static ovsdb_table_t table_WAN_Config;

/* Returns false if the row is not a valid STA config */
static bool bwm_main_sta_config_from_schema(struct bwm_sta_config *sta_cfg, struct schema_WAN_Config *row)
{
    const char *ssid = SCHEMA_KEY_VAL_NULL(row->other_config, "ssid");
    const char *key = SCHEMA_KEY_VAL_NULL(row->other_config, "key");
    const char *encryption = SCHEMA_KEY_VAL_NULL(row->other_config, "encryption");
    const char *if_name = SCHEMA_KEY_VAL_NULL(row->other_config, "if_name");
    const char *connectivity_check = SCHEMA_KEY_VAL_NULL(row->other_config, "connectivity_check");
    const char *inet_role = SCHEMA_KEY_VAL_NULL(row->other_config, "inet_role");
    const char *test_connection = SCHEMA_KEY_VAL_NULL(row->other_config, "test_connection");
    const char *scan_timeout = SCHEMA_KEY_VAL_NULL(row->other_config, "sta_scan_timeout");

    MEMZERO(*sta_cfg);

    if (ssid == NULL || ssid[0] == '\0')
    {
        LOG(ERR, "bwm_sta: %s: STA config is missing the required `ssid` setting.", row->_uuid.uuid);
        return false;
    }

    STRSCPY(sta_cfg->sc_ssid, ssid);
    if (key != NULL) STRSCPY(sta_cfg->sc_key, key);
    if (encryption != NULL) STRSCPY(sta_cfg->sc_encryption, encryption);
    if (if_name != NULL) STRSCPY(sta_cfg->sc_ifname, if_name);
    if (connectivity_check != NULL) STRSCPY(sta_cfg->sc_connectivity_check, connectivity_check);
    if (inet_role != NULL) STRSCPY(sta_cfg->sc_inet_role, inet_role);
    sta_cfg->sc_test_connection = (test_connection != NULL) && (strcmp(test_connection, "true") == 0);

    if (scan_timeout != NULL)
    {
        const int t = atoi(scan_timeout);
        if (t > 0)
        {
            sta_cfg->sc_scan_timeout_exists = true;
            sta_cfg->sc_scan_timeout = t;
        }
        else
        {
            LOG(WARN, "bwm_sta: %s: Invalid sta_scan_timeout=%d, ignoring.", row->_uuid.uuid, t);
        }
    }

    return true;
}

static void bwm_main_sta_config_set(struct schema_WAN_Config *row)
{
    struct bwm_sta_config sta_cfg;

    /* Not (or no longer) a valid STA config: drop its policy, if it had one */
    if (strcmp(row->type, "sta") != 0 || !bwm_main_sta_config_from_schema(&sta_cfg, row))
    {
        bwm_sta_config_remove(row->_uuid.uuid);
        return;
    }

    bwm_sta_config_update(row->_uuid.uuid, row->priority_exists ? row->priority : -1, &sta_cfg);
}

static void callback_WAN_Config(
        ovsdb_update_monitor_t *mon,
        struct schema_WAN_Config *old,
        struct schema_WAN_Config *new)
{
    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
        case OVSDB_UPDATE_MODIFY:
            bwm_main_sta_config_set(new);
            break;

        case OVSDB_UPDATE_DEL:
            bwm_sta_config_remove(old->_uuid.uuid);
            break;

        default:
            LOG(ERR, "bwm_sta: WAN_Config monitor update error.");
            break;
    }
}

bool bwm_main_sta_init(void)
{
    if (!bwm_sta_init())
    {
        return false;
    }

    OVSDB_TABLE_INIT_NO_KEY(WAN_Config);

    return OVSDB_TABLE_MONITOR_F(
            WAN_Config,
            C_VPACK("+",
                    SCHEMA_COLUMN(WAN_Config, type),
                    SCHEMA_COLUMN(WAN_Config, priority),
                    SCHEMA_COLUMN(WAN_Config, other_config)));
}

void bwm_main_sta_fini(void)
{
    bwm_sta_fini();
}
