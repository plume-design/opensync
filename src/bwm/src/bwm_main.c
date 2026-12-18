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
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ev.h>

#include "const.h"
#include "json_util.h"
#include "kconfig.h"
#include "log.h"
#include "manager_watchdog.h"
#include "os.h"
#include "os_backtrace.h"
#include "ovsdb.h"
#include "ovsdb_table.h"
#include "ovsdb_update.h"
#include "schema.h"
#include "target.h"

#include "bwm_main_sta.h"
#include "bwm_socks5.h"

#define MODULE_ID LOG_MODULE_ID_MAIN

/* Backup_WAN_Policy::backup_type handled by bwm_socks5 */
#define BWM_BACKUP_TYPE_SOCKS5 "socks5"

static log_severity_t bwm_log_severity = LOG_SEVERITY_INFO;

static ovsdb_table_t table_Backup_WAN_Policy;

/* uuid of the Backup_WAN_Policy row owning the SOCKS5 backup */
static ovs_uuid_t bwm_policy_uuid;

/* Set the changed Backup_WAN_Policy fields to the SOCKS5 backup object */
static bool bwm_main_socks5_backup_set(
        socks5_backup_t *socks5_backup,
        ovsdb_update_monitor_t *mon,
        struct schema_Backup_WAN_Policy *policy)
{
    bool rv = true;

    if (ovsdb_update_changed(mon, SCHEMA_COLUMN(Backup_WAN_Policy, enabled)))
    {
        rv &= bwm_socks5_backup_enable_set(socks5_backup, policy->enabled);
    }

    if (ovsdb_update_changed(mon, SCHEMA_COLUMN(Backup_WAN_Policy, discovery_service)))
    {
        rv &= bwm_socks5_backup_mdns_source_set(
                socks5_backup,
                policy->discovery_service_exists ? policy->discovery_service : NULL);
    }

    if (ovsdb_update_changed(mon, SCHEMA_COLUMN(Backup_WAN_Policy, connectivity_check)))
    {
        rv &= bwm_socks5_backup_connectivity_check_set(
                socks5_backup,
                policy->connectivity_check_exists ? policy->connectivity_check : NULL);
    }

    if (ovsdb_update_changed(mon, SCHEMA_COLUMN(Backup_WAN_Policy, username))
        || ovsdb_update_changed(mon, SCHEMA_COLUMN(Backup_WAN_Policy, password)))
    {
        if (!policy->username_exists && !policy->password_exists)
        {
            rv &= bwm_socks5_backup_credentials_unset(socks5_backup);
        }
        else if (!bwm_socks5_backup_credentials_set(socks5_backup, policy->username, policy->password))
        {
            /* Only one of the two set: do not keep the previous credentials */
            bwm_socks5_backup_credentials_unset(socks5_backup);
            rv = false;
        }
    }

    return rv;
}

/*
 * OVSDB monitor update callback for Backup_WAN_Policy
 *
 * The table is a singleton (max 1 row), but a transaction may replace the row
 * (delete + insert, e.g. to change the immutable name). Its NEW and DELETE
 * arrive in arbitrary order, so the row owning the SOCKS5 backup is tracked by
 * uuid: a NEW takes over the backup, a DELETE of any other row is ignored.
 */
static void callback_Backup_WAN_Policy(
        ovsdb_update_monitor_t *mon,
        struct schema_Backup_WAN_Policy *old,
        struct schema_Backup_WAN_Policy *new)
{
    socks5_backup_t *socks5_backup = NULL;

    (void)old;

    /* backup_type is immutable in the schema */
    if (strcmp(new->backup_type, BWM_BACKUP_TYPE_SOCKS5) != 0)  // Currently, only SOCKS5 is supported
    {
        LOG(ERR, "bwm: %s: Unsupported backup type: %s. Ignoring.", new->name, new->backup_type);
        return;
    }

    switch (mon->mon_type)
    {
        case OVSDB_UPDATE_NEW:
            LOG(INFO, "bwm: %s: Backup_WAN_Policy update: NEW row", new->name);

            /* The case where the row is replaced in the same transaction,
             * the DELETE of the old row is still to come: */
            socks5_backup = bwm_socks5_backup_get();
            if (socks5_backup != NULL) bwm_socks5_backup_delete(socks5_backup);

            socks5_backup = bwm_socks5_backup_create(new->name);
            if (socks5_backup != NULL) bwm_policy_uuid = new->_uuid;
            break;

        case OVSDB_UPDATE_MODIFY:
            LOG(INFO, "bwm: %s: Backup_WAN_Policy update: MODIFY row", new->name);

            socks5_backup = bwm_socks5_backup_get();
            break;

        case OVSDB_UPDATE_DEL:
            LOG(INFO, "bwm: %s: Backup_WAN_Policy update: DELETE row", new->name);

            /* Already replaced by a NEW row in the same transaction */
            if (strcmp(new->_uuid.uuid, bwm_policy_uuid.uuid) != 0) return;

            bwm_policy_uuid = (ovs_uuid_t){0};
            socks5_backup = bwm_socks5_backup_get();
            if (socks5_backup == NULL || !bwm_socks5_backup_delete(socks5_backup))
            {
                LOG(ERR, "bwm: %s: Error deleting SOCKS5 backup", new->name);
            }
            return;

        default:
            LOG(ERR, "bwm: Monitor update error.");
            return;
    }

    if (socks5_backup == NULL)
    {
        LOG(ERR, "bwm: %s: Could not obtain SOCKS5 backup handle", new->name);
        return;
    }

    if (!bwm_main_socks5_backup_set(socks5_backup, mon, new))
    {
        LOG(ERR, "bwm: %s: Error setting SOCKS5 backup config", new->name);
    }

    /* Apply the SOCKS5 backup configuration
     *  - Yes, apply also at set-error above (half set credentials will unset auth, for example)
     */
    if (!bwm_socks5_backup_apply(socks5_backup))
    {
        LOG(ERR, "bwm: %s: Error applying SOCKS5 backup config", new->name);
    }
}

static bool bwm_main_ovsdb_init(void)
{
    OVSDB_TABLE_INIT(Backup_WAN_Policy, name);

    /* Columns not used by any of the supported backup types are not monitored */
    return OVSDB_TABLE_MONITOR_F(
            Backup_WAN_Policy,
            C_VPACK("-",
                    "_version",
                    SCHEMA_COLUMN(Backup_WAN_Policy, if_name),
                    SCHEMA_COLUMN(Backup_WAN_Policy, other_config),
                    SCHEMA_COLUMN(Backup_WAN_Policy, os_persist)));
}

/* DM stops a manager with SIGTERM, for instance when disabled in Node_Services */
static void bwm_main_sig_fn(struct ev_loop *loop, ev_signal *w, int revents)
{
    (void)revents;

    LOG(NOTICE, "bwm: Received signal %d, exiting", w->signum);
    ev_break(loop, EVBREAK_ALL);
}

int main(int argc, char **argv)
{
    struct ev_loop *loop = EV_DEFAULT;
    ev_signal sigterm;
    ev_signal sigint;

    // Parse command-line arguments
    if (os_get_opt(argc, argv, &bwm_log_severity))
    {
        return -1;
    }

    target_log_open("BWM", 0);
    LOG(NOTICE, "Starting Backup WAN manager - BWM");
    log_severity_set(bwm_log_severity);
    log_register_dynamic_severity(loop);

    /* Init the manager watchdog */
    manager_watchdog_init(loop, CONFIG_MANAGER_WATCHDOG_TIMEOUT_SEC);

    backtrace_init();

    json_memdbg_init(loop);

    if (!ovsdb_init_loop(loop, "BWM"))
    {
        LOG(EMERG, "Failed to initialize OVSDB");
        exit(EXIT_FAILURE);
    }

    if (!bwm_socks5_init())
    {
        LOG(EMERG, "Failed to initialize SOCKS5 backup");
        exit(EXIT_FAILURE);
    }

    if (!bwm_main_ovsdb_init())
    {
        LOG(EMERG, "Failed to initialize Backup_WAN_Policy monitor");
        exit(EXIT_FAILURE);
    }

    if (!bwm_main_sta_init())
    {
        LOG(EMERG, "Failed to initialize STA backup");
        exit(EXIT_FAILURE);
    }

    /* Make sure we exit gracefully to remove what we configured */
    ev_signal_init(&sigterm, bwm_main_sig_fn, SIGTERM);
    ev_signal_start(loop, &sigterm);
    ev_signal_init(&sigint, bwm_main_sig_fn, SIGINT);
    ev_signal_start(loop, &sigint);

    ev_run(loop, 0);

    /* These need to be called before stopping OVSDB */
    bwm_socks5_fini();
    bwm_main_sta_fini();

    if (!ovsdb_stop_loop(loop))
    {
        LOG(ERROR, "Failed to stop OVSDB");
    }
    ev_default_destroy();

    LOG(NOTICE, "Exiting BWM");
    return 0;
}
