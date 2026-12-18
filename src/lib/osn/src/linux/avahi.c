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

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#include "avahi.h"
#include "daemon.h"
#include "ds_tree.h"
#include "evx.h"
#include "execsh.h"
#include "kconfig.h"
#include "log.h"
#include "memutil.h"
#include "osn_types.h"
#include "util.h"

/* Bursts of config changes into a single reconfiguration event */
#define AVAHI_DAEMON_DEBOUNCE_TIME 0.4

/*
 * Fields of a parsable avahi-browse line.
 *  - '+' and '-' lines end with DOMAIN,
 *  - '=' lines have all the fields
 *  - TXT is last because it may contain ';'.
 */
enum avahi_field
{
    AVAHI_F_EVENT = 0,
    AVAHI_F_IFNAME,
    AVAHI_F_PROTO,
    AVAHI_F_NAME,
    AVAHI_F_TYPE,
    AVAHI_F_DOMAIN,
    AVAHI_F_HOST,
    AVAHI_F_ADDR,
    AVAHI_F_PORT,
    AVAHI_F_TXT,
    AVAHI_F_MAX
};

#define AVAHI_F_BROWSE_NUM  (AVAHI_F_DOMAIN + 1)
#define AVAHI_F_RESOLVE_NUM AVAHI_F_MAX

static bool avahi_apply_all(void);
static void avahi_apply_all_ev(struct ev_loop *loop, ev_debounce *ev, int revent);
static bool avahi_daemon_init(void);
static bool avahi_config_write(void);
static bool avahi_browse_start(avahi_t *self);
static void avahi_browse_stop(avahi_t *self);
static void avahi_browse_stop_all(void);
static void avahi_browse_execsh_io_fn(execsh_async_t *esa, enum execsh_io io_type, const char *line);
static void avahi_browse_execsh_exit_fn(execsh_async_t *esa, int exit_status);
static bool avahi_browse_line_parse_resolved(avahi_t *self, struct avahi_service *svc, char *fields[]);

/* execsh default shell without -x: xtrace goes to stderr, which is logged as warnings */
static const char *avahi_browse_shell[] = {EXECSH_SHELL_PATH, "-e", "-s", "-", NULL};

/* All avahi instances, keyed by name. Each active instance runs one avahi-browse. */
static ds_tree_t avahi_list = DS_TREE_INIT(ds_str_cmp, struct avahi, av_tnode);

/* The single avahi-daemon shared by all avahi-browse instances */
static daemon_t avahi_daemon;
static ev_debounce avahi_daemon_debounce; /* config write and daemon restart debounce */

/*
 * ===========================================================================
 *  Discovered services of an instance
 * ===========================================================================
 */

/* Discovered services are keyed by (name, addr_family) of the embedded OSN struct */
static int avahi_service_cmp(const void *_a, const void *_b)
{
    const struct osn_mdns_discovered_service *a = _a;
    const struct osn_mdns_discovered_service *b = _b;
    int rc;

    rc = strcmp(a->ms_name, b->ms_name);
    if (rc != 0) return rc;

    return a->ms_addr_family - b->ms_addr_family;
}

/* For this avahi instance, check if a discovered service with the given name
 * and address family exists in our bookkeeping and return it if found. */
struct avahi_service *avahi_service_find(avahi_t *self, const char *name, int addr_family)
{
    struct osn_mdns_discovered_service key; /* Only the compared fields are set */

    if (STRSCPY(key.ms_name, name) < 0) return NULL;
    key.ms_addr_family = addr_family;

    return ds_tree_find(&self->av_services, &key);
}

/* For this avahi instance, create a new discovered service and add it to our bookkeeping. */
static struct avahi_service *avahi_service_new(avahi_t *self, const char *name, int addr_family, const char *ifname)
{
    struct avahi_service *svc;

    svc = CALLOC(1, sizeof(*svc));
    STRSCPY_WARN(svc->as_svc.ms_name, name);
    STRSCPY_WARN(svc->as_svc.ms_source, self->av_name);
    STRSCPY_WARN(svc->as_svc.ms_interface, ifname);
    svc->as_svc.ms_addr_family = addr_family;

    ds_tree_insert(&self->av_services, svc, &svc->as_svc);

    return svc;
}

/* Delete a discovered service from our bookkeeping and free its resources. */
static void avahi_service_del(avahi_t *self, struct avahi_service *svc)
{
    ds_tree_remove(&self->av_services, svc);
    FREE(svc);
}

/* Report a service to the upper layer via callback.
 *
 * Only resolved services are reported, thus, a removal is reported only for a
 * service reported as resolved before. */
static void avahi_service_notify(avahi_t *self, struct avahi_service *svc, enum osn_mdns_event event)
{
    if (self->av_notify_fn == NULL || !svc->as_resolved) return;

    self->av_notify_fn(event, &svc->as_svc);
}

/* Flush all discovered services of this instance, reporting the resolved ones as removed. */
void avahi_services_flush(avahi_t *self)
{
    struct avahi_service *svc;
    ds_tree_iter_t iter;

    ds_tree_foreach_iter(&self->av_services, svc, &iter)
    {
        avahi_service_notify(self, svc, OSN_MDNS_REMOVED);
        ds_tree_iremove(&iter);
        FREE(svc);
    }
}

void avahi_services_flush_all(void)
{
    avahi_t *self;

    ds_tree_foreach (&avahi_list, self)
    {
        avahi_services_flush(self);
    }
}

/*
 * ===========================================================================
 *  Instance configuration
 * ===========================================================================
 */

/* Initialize the avahi instance and register it in the list of instances. */
bool avahi_init(avahi_t *self, const char *name)
{
    if (name == NULL) return false;

    if (ds_tree_find(&avahi_list, name) != NULL)
    {
        LOG(ERR, "avahi: %s: An instance with the same name already exists", name);
        return false;
    }

    memset(self, 0, sizeof(*self));

    self->av_name = STRDUP(name);
    self->av_addr_family = AF_UNSPEC;
    STRSCPY_WARN(self->av_interface, CONFIG_TARGET_LAN_BRIDGE_NAME);  // default to LAN bridge interface

    ds_tree_init(&self->av_services, avahi_service_cmp, struct avahi_service, as_tnode);

    /* We better use larger iobuf for the avahi browse instance, as the lines could possibly be very large */
    execsh_async_init2(
            &self->av_browse,
            avahi_browse_execsh_exit_fn,
            self->av_browse_buf,
            sizeof(self->av_browse_buf),
            NULL,
            0);
    execsh_async_set(&self->av_browse, NULL, avahi_browse_execsh_io_fn);
    execsh_async_shell_set(&self->av_browse, avahi_browse_shell);

    ds_tree_insert(&avahi_list, self, self->av_name);

    return true;
}

/* Finalize the avahi instance, stopping any ongoing corresponding
 * operations and freeing resources. */
bool avahi_fini(avahi_t *self)
{
    avahi_browse_stop(self);

    ds_tree_remove(&avahi_list, self);

    FREE(self->av_name);
    FREE(self->av_service_type);

    if (!avahi_apply_all())
    {
        LOG(ERR, "avahi: Error applying avahi configuration");
        return false;
    }

    return true;
}

bool avahi_set_enabled(avahi_t *self, bool enabled)
{
    self->av_enabled = enabled;

    return true;
}

/* Set the callback function for discovered services notifications.
 *
 * If at the time a new callback is set, there are already resolved services,
 * they are immediately reported to the new callback as OSN_MDNS_RESOLVED.
 *
 * This ensure the user will never see a removal of a service it has not seen resolved.
 */
bool avahi_set_notify_fn(avahi_t *self, osn_mdns_service_notify_fn_t *fn)
{
    struct avahi_service *svc;

    if (self->av_notify_fn == fn) return true;

    self->av_notify_fn = fn;

    ds_tree_foreach (&self->av_services, svc)
    {
        avahi_service_notify(self, svc, OSN_MDNS_RESOLVED);
    }

    return true;
}

/* Set the service type for the avahi instance.  E.g. "_backup._tcp" */
bool avahi_set_service_type(avahi_t *self, const char *service_type)
{
    if (service_type == NULL || service_type[0] == '\0')
    {
        LOG(ERR, "avahi: %s: Invalid service type", self->av_name);
        return false;
    }

    FREE(self->av_service_type);
    self->av_service_type = STRDUP(service_type);

    return true;
}

/* Set the network interface for the avahi instance.
 * Most likely your LAN interface. */
bool avahi_set_interface(avahi_t *self, const char *if_name)
{
    if (if_name == NULL || if_name[0] == '\0')
    {
        LOG(ERR, "avahi: %s: Invalid interface name", self->av_name);
        return false;
    }

    if (strnlen(if_name, sizeof(self->av_interface)) >= sizeof(self->av_interface))
    {
        LOG(ERR, "avahi: %s: Interface name too long: %s", self->av_name, if_name);
        return false;
    }

    /* Basic security check so that invalid interface names at least don't screw up our config. */
    if (strpbrk(if_name, "\r\n,") != NULL)
    {
        LOG(ERR, "avahi: %s: Invalid interface name: contains configuration delimiters", self->av_name);
        return false;
    }
    STRSCPY(self->av_interface, if_name);

    return true;
}

/* Set the address family for the avahi instance. AF_INET, AF_INET6, or AF_UNSPEC */
bool avahi_set_addr_family(avahi_t *self, int addr_family)
{
    if (addr_family != AF_INET && addr_family != AF_INET6 && addr_family != AF_UNSPEC)
    {
        LOG(ERR, "avahi: %s: Invalid address family: %d", self->av_name, addr_family);
        return false;
    }

    self->av_addr_family = addr_family;

    return true;
}

/* Set the optional TXT filter. If set, discovered services's TXT records will be filtered to
 * contain only the specified keys */
bool avahi_set_txt_filter(avahi_t *self, const char *const keys[], int keys_len)
{
    char txt_filter[OSN_MDNS_TXT_FILTER_MAX][OSN_MDNS_TXT_KEY_LEN];
    int i;

    if (keys_len < 0 || keys_len > OSN_MDNS_TXT_FILTER_MAX)
    {
        LOG(ERR, "avahi: %s: Invalid number of TXT filter keys: %d", self->av_name, keys_len);
        return false;
    }

    /* Copy to a local buffer first so that on any too-long errors we
     * fail as a whole without partial modifications. */
    for (i = 0; i < keys_len; i++)
    {
        if (STRSCPY(txt_filter[i], keys[i]) < 0)
        {
            LOG(ERR, "avahi: %s: TXT filter key too long: %s", self->av_name, keys[i]);
            return false;
        }
    }
    memcpy(self->av_txt_filter, txt_filter, keys_len * sizeof(txt_filter[0]));
    self->av_txt_filter_len = keys_len;

    return true;
}

/* Apply all avahi configuration changes */
bool avahi_apply(avahi_t *self)
{
    (void)self;

    return avahi_apply_all();
}

/* An instance takes part in browsing only when enabled and fully configured.
 *
 * Fully configured means that at least the instance service type was set.
 */
static bool avahi_is_active(const avahi_t *self)
{
    return self->av_enabled && self->av_service_type != NULL;
}

/*
 * ===========================================================================
 *  avahi-daemon
 * ===========================================================================
 */

/* Create all parent directories of an absolute file path */
static bool avahi_create_parent_dirs(const char *file_path)
{
    char *path;
    char *p;
    bool rv = true;

    if (file_path[0] != '/')
    {
        LOG(ERR, "avahi: Not an absolute path: %s", file_path);
        return false;
    }

    path = STRDUP(file_path);
    for (p = strchr(path + 1, '/'); p != NULL; p = strchr(p + 1, '/'))
    {
        *p = '\0';
        if (mkdir(path, 0755) != 0 && errno != EEXIST)
        {
            LOG(ERR, "avahi: Error creating directory %s: %s", path, strerror(errno));
            rv = false;
            break;
        }
        *p = '/';
    }
    FREE(path);

    return rv;
}

static bool avahi_daemon_atrestart_fn(daemon_t *dn, int wstatus)
{
    (void)dn;
    (void)wstatus;

    /* Flush all discovered services on an unexpected daemon restart.
     * avahi-browse would reconnect automatically and report the services again.
     */

    LOG(WARN, "avahi: avahi-daemon exited unexpectedly, flushing discovered services");
    avahi_services_flush_all();

    return true;
}

/* avahi-daemon exited and will not be restarted */
static bool avahi_daemon_atexit_fn(daemon_t *dn)
{
    (void)dn;

    LOG(ERR, "avahi: avahi-daemon exited and will not be restarted, discovery stopped until reconfigured");
    avahi_services_flush_all();

    return true;
}

/* Initialize the avahi-daemon, creating necessary directories and setting up the daemon object. */
static bool avahi_daemon_init(void)
{
    if (!avahi_create_parent_dirs(CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_CONF))
    {
        return false;
    }

    if (!daemon_init(&avahi_daemon, CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_DAEMON_BIN, DAEMON_LOG_ALL))
    {
        LOG(ERR, "avahi: Unable to initialize the avahi-daemon daemon object");
        return false;
    }

    /* avahi-daemon writes the pid file itself; it is needed to kill stale instances */
    if (!daemon_pidfile_set(&avahi_daemon, CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_DAEMON_PID_PATH, false))
    {
        LOG(WARN, "avahi: Error setting the avahi-daemon pid file path");
    }

    if (!daemon_restart_set(&avahi_daemon, true, 3.0, 5))
    {
        LOG(WARN, "avahi: Error enabling avahi-daemon auto-restart");
    }
    daemon_atrestart(&avahi_daemon, avahi_daemon_atrestart_fn);
    daemon_atexit(&avahi_daemon, avahi_daemon_atexit_fn);

    daemon_arg_add(&avahi_daemon, "-f", CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_CONF);
    daemon_arg_add(&avahi_daemon, "--no-drop-root", "--no-rlimits");  // TODO: remove --no-rlimits

    LOG(DEBUG, "avahi: Daemon inited");

    return true;
}

/* True if an active instance earlier in the list already uses the same interface as the given instance. */
static bool avahi_interface_listed(const avahi_t *self)
{
    avahi_t *other;

    ds_tree_foreach (&avahi_list, other)
    {
        if (other == self) return false;

        if (avahi_is_active(other) && strcmp(other->av_interface, self->av_interface) == 0)
        {
            return true;
        }
    }

    return false;
}

/* Write the avahi-daemon config for all active instances.
 *
 * browse-only, on the union of their interfaces and address families */
static bool avahi_config_write(void)
{
    avahi_t *self;
    FILE *f;
    bool use_ipv4 = false;
    bool use_ipv6 = false;
    const char *sep = "";

    /* use-ipv4 and use-ipv6 flags: based on the union of all configured mDNS configs' address families */
    ds_tree_foreach (&avahi_list, self)
    {
        if (!avahi_is_active(self)) continue;

        use_ipv4 |= (self->av_addr_family != AF_INET6);
        use_ipv6 |= (self->av_addr_family != AF_INET);
    }

    f = fopen(CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_CONF, "w");
    if (f == NULL)
    {
        LOG(ERR, "avahi: Error opening %s for writing: %s", CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_CONF, strerror(errno));
        return false;
    }

    fprintf(f, "[server]\n");
    fprintf(f, "allow-interfaces=");
    ds_tree_foreach (&avahi_list, self)
    {
        if (!avahi_is_active(self) || avahi_interface_listed(self)) continue;

        fprintf(f, "%s%s", sep, self->av_interface);
        sep = ",";
    }
    fprintf(f, "\n");
    fprintf(f, "use-ipv4=%s\n", use_ipv4 ? "yes" : "no");
    fprintf(f, "use-ipv6=%s\n", use_ipv6 ? "yes" : "no");
    fprintf(f, "check-response-ttl=no\n"); /* don't require IP TTL 255 on mDNS responses */
    fprintf(f, "use-iff-running=no\n");    /* don't rely on the IFF_RUNNING flag */
    fprintf(f, "\n");
    fprintf(f, "# browse-only: never announce the host or answer queries\n");
    fprintf(f, "[publish]\n");
    fprintf(f, "disable-publishing=yes\n");
    fprintf(f, "disable-user-service-publishing=yes\n");
    fprintf(f, "\n");
    fprintf(f, "[reflector]\n");
    fprintf(f, "enable-reflector=no\n");
    fprintf(f, "reflect-ipv=no\n");

    // TODO: rlimits configuration (Kconfig based, preferably)

    if (fclose(f) != 0)
    {
        LOG(ERR, "avahi: Error writing %s: %s", CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_CONF, strerror(errno));
        return false;
    }

    LOG(DEBUG,
        "avahi: Wrote %s (use-ipv4=%d, use-ipv6=%d)",
        CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_CONF,
        use_ipv4,
        use_ipv6);

    return true;
}

/* Apply all configuration changes to avahi-daemon and avahi-browse instances */
static void avahi_apply_all_ev(struct ev_loop *loop, ev_debounce *ev, int revent)
{
    avahi_t *self;
    bool any_active = false;

    (void)loop;
    (void)ev;
    (void)revent;

    /* avahi-daemon reads its config only at startup and avahi-browse must
     * reconnect to the new daemon instance, thus at any change restart everything */
    LOG(NOTICE, "avahi: Stopping avahi-browse instances and avahi-daemon");
    avahi_browse_stop_all();
    daemon_stop(&avahi_daemon);

    /* If no mDNS service configurations or not a single complete configuration
     * present, do nothing (avahi-daemon should not run) */
    ds_tree_foreach (&avahi_list, self)
    {
        any_active |= avahi_is_active(self);
    }
    if (!any_active)
    {
        LOG(INFO, "avahi: No active mDNS service browsers configured");
        return;
    }

    /* At least one active mDNS service configuration is present */

    /* Write the avahi-daemon configuration file */
    if (!avahi_config_write())
    {
        LOG(ERR, "avahi: Error writing avahi-daemon config");
        return;
    }

    /* Start avahi-daemon: */
    if (!daemon_start(&avahi_daemon))
    {
        LOG(ERR, "avahi: Error starting avahi-daemon");
        return;
    }
    LOG(NOTICE, "avahi: avahi-daemon started");

    /* Start avahi-browse instances for all active service configurations */
    ds_tree_foreach (&avahi_list, self)
    {
        if (!avahi_is_active(self)) continue;

        if (!avahi_browse_start(self))
        {
            LOG(ERR, "avahi: %s: Error starting avahi-browse", self->av_name);
        }
    }
}

static bool avahi_apply_all(void)
{
    static bool inited = false;

    if (!inited)
    {
        if (!avahi_daemon_init())
        {
            LOG(ERR, "avahi: Error initializing avahi-daemon");
            return false;
        }

        ev_debounce_init(&avahi_daemon_debounce, avahi_apply_all_ev, AVAHI_DAEMON_DEBOUNCE_TIME);

        inited = true;
    }

    if (ds_tree_is_empty(&avahi_list))
    {
        /* No browsers left: stop immediately. */
        ev_debounce_stop(EV_DEFAULT, &avahi_daemon_debounce);
        daemon_stop(&avahi_daemon);
        return true;
    }

    /* Do the actual reconfiguration and daemon restart with a debounce timer */
    ev_debounce_start(EV_DEFAULT, &avahi_daemon_debounce);

    return true;
}

/*
 * ===========================================================================
 *  avahi-browse output parsing
 * ===========================================================================
 */

/*
 * Decode avahi escapes:
 * Example: "Jon\039s\032Phone37" would decode to "Jon's Phone37"
 * Example: "foo \"bar\"=10" would decode to "foo "bar"=10"
 *
 " \ddd" is a byte value in decimal, "\X" is the literal X (used for '.', '\' and '"').
 * Returns false on a malformed escape or if the result does not fit.
 */
static bool avahi_unescape(const char *in, char *out, size_t out_sz)
{
    size_t o = 0;
    int byte;

    for (; *in != '\0'; in++)
    {
        byte = (unsigned char)*in;

        if (*in == '\\')
        {
            in++;

            if (strspn(in, "0123456789") >= 3)
            {
                /* "\ddd" */
                char ddd[4] = {in[0], in[1], in[2], '\0'};

                byte = atoi(ddd);
                if (byte > 255) return false;
                in += 2; /* the loop increment consumes the third digit */
            }
            else if (*in == '\0' || isdigit((unsigned char)*in))
            {
                return false; /* trailing backslash or fewer than three digits */
            }
            else
            {
                byte = (unsigned char)*in; /* "\X" */
            }
        }

        if (o + 1 >= out_sz) return false;
        out[o++] = (char)byte;
    }
    out[o] = '\0';

    return true;
}

/* Split a line into fields separated by (up to max) ';' */
static int avahi_line_split(char *line, char *fields[], int max)
{
    char *rest = line;
    int n;

    for (n = 0; n < max - 1 && rest != NULL; n++)
    {
        fields[n] = strsep(&rest, ";");
    }
    if (rest != NULL) fields[n++] = rest;

    return n;
}

static int avahi_proto_from_str(const char *proto)
{
    if (strcmp(proto, "IPv4") == 0) return AF_INET;
    if (strcmp(proto, "IPv6") == 0) return AF_INET6;

    return AF_UNSPEC;
}

static const char *avahi_proto_to_str(int addr_family)
{
    return addr_family == AF_INET6 ? "IPv6" : "IPv4";
}

/*
 * Check if this avahi service config has a txt filter and if yes if
 * the key is allowed by the filter. (no filter means all keys are allowed)
 * Keys are case-insensitive (RFC 6763). */
static bool avahi_txt_filter_accepts(const avahi_t *self, const char *key)
{
    int i;

    if (self->av_txt_filter_len == 0) return true;

    for (i = 0; i < self->av_txt_filter_len; i++)
    {
        if (strcasecmp(self->av_txt_filter[i], key) == 0) return true;
    }

    return false;
}

/* Add a TXT entry (key, value) to a service.
 *  The first occurrence of a key wins (RFC 6763) */
static void avahi_txt_add(avahi_t *self, struct avahi_service *svc, const char *key, const char *value)
{
    struct osn_mdns_txt *txt;
    int i;

    for (i = 0; i < svc->as_svc.ms_txt_len; i++)
    {
        if (strcasecmp(svc->as_svc.ms_txt[i].key, key) == 0) return;
    }

    if (svc->as_svc.ms_txt_len >= OSN_MDNS_TXT_MAX)
    {
        LOG(WARN, "avahi: %s: %s: Too many TXT entries, ignoring key: %s", self->av_name, svc->as_svc.ms_name, key);
        return;
    }

    txt = &svc->as_svc.ms_txt[svc->as_svc.ms_txt_len];
    if (STRSCPY(txt->key, key) < 0 || STRSCPY(txt->value, value) < 0)
    {
        LOG(WARN, "avahi: %s: %s: TXT entry too long, ignoring key: %s", self->av_name, svc->as_svc.ms_name, key);
        return;
    }
    svc->as_svc.ms_txt_len++;
}

/* Find the closing quote of a TXT entry, skipping escaped characters */
static char *avahi_txt_entry_end(char *s)
{
    for (; *s != '\0'; s++)
    {
        if (*s == '\\' && s[1] != '\0')
            s++;
        else if (*s == '"')
            return s;
    }
    return NULL;
}

/*
 * Parse the TXT field in place: "entry" "entry" ...,
 *   - each entry is key[=value] with possibly avahi escapes inside.
 *   - A quote inside an entry is always escaped as \", so the first
 *     unescaped quote ends the entry.
 *
 * After parsing an entry to key=value, any service config TXT filter is applied.
 * (keeping only "whitelisted" keys)
 */
static bool avahi_txt_parse(avahi_t *self, struct avahi_service *svc, char *txt)
{
    char entry[OSN_MDNS_TXT_KEY_LEN + OSN_MDNS_TXT_VALUE_LEN];
    size_t len = strlen(txt);
    char *value;
    char *next;

    svc->as_svc.ms_txt_len = 0;

    /* Empty record */
    if (len == 0) return true;

    if (len < 2 || txt[0] != '"' || txt[len - 1] != '"')
    {
        LOG(WARN, "avahi: %s: %s: Malformed TXT record: %s", self->av_name, svc->as_svc.ms_name, txt);
        return false;
    }
    /* Strip the outer quotes */
    txt[len - 1] = '\0';
    txt++;

    for (; txt != NULL; txt = next)
    {
        next = avahi_txt_entry_end(txt);
        if (next != NULL)
        {
            if (strncmp(next, "\" \"", strlen("\" \"")) != 0)
            {
                LOG(WARN, "avahi: %s: %s: Malformed TXT record", self->av_name, svc->as_svc.ms_name);
                return false;
            }
            *next = '\0';
            next += strlen("\" \"");
        }

        if (!avahi_unescape(txt, entry, sizeof(entry)))
        {
            LOG(WARN, "avahi: %s: %s: Malformed or too long TXT entry, ignoring", self->av_name, svc->as_svc.ms_name);
            continue;
        }

        /* key[=value]; entries without a key are ignored (RFC 6763) */
        value = strchr(entry, '=');
        if (value != NULL) *value++ = '\0';
        if (entry[0] == '\0') continue;

        /* Apply the TXT filter: only keep whitelisted keys */
        if (!avahi_txt_filter_accepts(self, entry)) continue;

        /* Add the TXT entry to the service */
        avahi_txt_add(self, svc, entry, value != NULL ? value : "");
    }

    return true;
}

/* Fill in the resolved part of an '=' avahi-browse line: hostname, address, port, TXT
 * Example: drevo-2.local;192.168.40.43;1080;"foo;\" bar=10" "backupMode=socks5"
 */
static bool avahi_browse_line_parse_resolved(avahi_t *self, struct avahi_service *svc, char *fields[])
{
    /* Parse into a copy, so a malformed update leaves the service intact */
    struct avahi_service staged = {.as_svc = svc->as_svc};
    osn_ipany_addr_t address;
    char *endp;
    long port;

    /* IP address: */
    if (!osn_ipany_addr_from_str(&address, fields[AVAHI_F_ADDR]))
    {
        LOG(WARN, "avahi: %s: %s: Invalid address: %s", self->av_name, svc->as_svc.ms_name, fields[AVAHI_F_ADDR]);
        return false;
    }
    if (address.addr_type != svc->as_svc.ms_addr_family)
    {
        LOG(WARN,
            "avahi: %s: %s: Address %s does not match protocol %s",
            self->av_name,
            svc->as_svc.ms_name,
            fields[AVAHI_F_ADDR],
            avahi_proto_to_str(svc->as_svc.ms_addr_family));
    }

    /* Port: */
    errno = 0;
    port = strtol(fields[AVAHI_F_PORT], &endp, 10);
    if (errno != 0 || endp == fields[AVAHI_F_PORT] || *endp != '\0' || port < 0 || port > 65535)
    {
        LOG(WARN, "avahi: %s: %s: Invalid port: %s", self->av_name, svc->as_svc.ms_name, fields[AVAHI_F_PORT]);
        return false;
    }

    /* Hostname: */
    if (STRSCPY(staged.as_svc.ms_hostname, fields[AVAHI_F_HOST]) < 0)
    {
        LOG(WARN, "avahi: %s: %s: Host name too long: %s", self->av_name, svc->as_svc.ms_name, fields[AVAHI_F_HOST]);
        return false;
    }

    /* The TXT record (key=value pairs) */
    if (!avahi_txt_parse(self, &staged, fields[AVAHI_F_TXT]))
    {
        return false;
    }

    svc->as_svc = staged.as_svc;
    svc->as_svc.ms_address = address;
    svc->as_svc.ms_port = (int)port;
    svc->as_resolved = true;

    return true;
}

/*
 * Parse a single line from avahi-browse output.
 * Example:
 * =;br-home;IPv4;My\059Phone37;_backup._tcp;local;myphone-2.local;192.168.40.43;1080;"foo;\" bar=10"
 * "backupMode=socks5"
 * =;br-home;IPv6;My\059Phone37;_backup._tcp;local;myphone-2.local;2a01:261:21f:2650:ee3e:d7b2:a704:a3ca;1080;"foo;\"
 * bar=10" "backupMode=socks5"
 */
bool avahi_browse_line_parse(avahi_t *self, const char *line)
{
    char buf[AVAHI_BROWSE_LINE_MAX];
    char *fields[AVAHI_F_MAX];  // fields split by ; up to the resolved part
    char name[OSN_MDNS_NAME_LEN];
    struct avahi_service *svc;
    int addr_family;
    const char *event;
    int nfields;

    if (STRSCPY(buf, line) < 0)
    {
        LOG(WARN, "avahi: %s: avahi-browse line too long, ignoring", self->av_name);
        return false;
    }

    nfields = avahi_line_split(buf, fields, AVAHI_F_MAX);
    if (nfields < AVAHI_F_BROWSE_NUM)
    {
        LOG(WARN, "avahi: %s: Unexpected avahi-browse line format: %s", self->av_name, line);
        return false;
    }

    event = fields[AVAHI_F_EVENT];
    if (event[0] == '\0' || event[1] != '\0' || strchr("+-=", event[0]) == NULL)
    {
        LOG(WARN, "avahi: %s: Unknown avahi-browse event: %s", self->av_name, line);
        return false;
    }

    /* avahi-browse reports all interfaces and protocols the daemon listens on.
     * Here we enforce the per avahi-browse instance interface and address family.
     */
    if (strcmp(fields[AVAHI_F_IFNAME], self->av_interface) != 0)
    {
        LOG(DEBUG, "avahi: %s: Ignoring line for interface %s", self->av_name, fields[AVAHI_F_IFNAME]);
        return true;
    }

    addr_family = avahi_proto_from_str(fields[AVAHI_F_PROTO]);
    if (addr_family == AF_UNSPEC)
    {
        LOG(WARN, "avahi: %s: Unknown protocol in avahi-browse line: %s", self->av_name, line);
        return false;
    }
    if (self->av_addr_family != AF_UNSPEC && addr_family != self->av_addr_family)
    {
        LOG(DEBUG, "avahi: %s: Ignoring line for protocol %s", self->av_name, fields[AVAHI_F_PROTO]);
        return true;
    }

    /* Service name field can be escaped (e.g My\059Phone37) */
    if (!avahi_unescape(fields[AVAHI_F_NAME], name, sizeof(name)))
    {
        LOG(WARN, "avahi: %s: Malformed or too long service name: %s", self->av_name, fields[AVAHI_F_NAME]);
        return false;
    }

    /* Look up the service in our inventory: */
    svc = avahi_service_find(self, name, addr_family);

    switch (event[0])
    {
        case '+': /* A service added (discovered) */
            if (nfields != AVAHI_F_BROWSE_NUM)
            {
                LOG(WARN, "avahi: %s: Unexpected '+' line format: %s", self->av_name, line);
                return false;
            }

            if (svc == NULL)
            {
                svc = avahi_service_new(self, name, addr_family, fields[AVAHI_F_IFNAME]);
            }
            svc->as_svc.ms_last_seen = time(NULL);

            LOG(INFO,
                "avahi: %s: Service added: name='%s' type=%s %s",
                self->av_name,
                svc->as_svc.ms_name,
                fields[AVAHI_F_TYPE],
                avahi_proto_to_str(svc->as_svc.ms_addr_family));
            break;

        case '-': /* A service removed */
            if (nfields != AVAHI_F_BROWSE_NUM)
            {
                LOG(WARN, "avahi: %s: Unexpected '-' line format: %s", self->av_name, line);
                return false;
            }

            if (svc == NULL)
            {
                LOG(DEBUG, "avahi: %s: Removal of unknown service: name='%s'", self->av_name, name);
                return true;
            }

            LOG(INFO,
                "avahi: %s: Service removed: name='%s' type=%s %s",
                self->av_name,
                svc->as_svc.ms_name,
                fields[AVAHI_F_TYPE],
                avahi_proto_to_str(svc->as_svc.ms_addr_family));

            /* Notify about the removal before deleting the service */
            avahi_service_notify(self, svc, OSN_MDNS_REMOVED);

            /* Remove the service from our inventory */
            avahi_service_del(self, svc);
            break;

        case '=': /* A service resolved */
            if (nfields != AVAHI_F_RESOLVE_NUM)
            {
                LOG(WARN, "avahi: %s: Unexpected '=' line format: %s", self->av_name, line);
                return false;
            }

            if (svc == NULL)
            {
                /* avahi-browse announces with '+' before resolving, but just in case */
                LOG(WARN, "avahi: %s: Resolved service was not announced: name='%s'", self->av_name, name);
                svc = avahi_service_new(self, name, addr_family, fields[AVAHI_F_IFNAME]);
            }

            /* Parse the resolved part: */
            if (!avahi_browse_line_parse_resolved(self, svc, fields))
            {
                return false;
            }
            svc->as_svc.ms_last_seen = time(NULL);

            LOG(INFO,
                "avahi: %s: Service resolved: name='%s' %s host=%s address=%s port=%d txt_entries=%d",
                self->av_name,
                svc->as_svc.ms_name,
                avahi_proto_to_str(svc->as_svc.ms_addr_family),
                svc->as_svc.ms_hostname,
                FMT_osn_ipany_addr(svc->as_svc.ms_address),
                svc->as_svc.ms_port,
                svc->as_svc.ms_txt_len);

            /* Notify about the resolved service */
            avahi_service_notify(self, svc, OSN_MDNS_RESOLVED);
            break;
    }

    return true;
}

/*
 * ===========================================================================
 *  avahi-browse process
 * ===========================================================================
 */

/*
 * Handle one avahi-browse stdout line.
 */
void avahi_browse_output_handle(avahi_t *self, const char *line)
{
    /* execsh delivers a line that does not fit the io buf in chunks.
     * A chunk fills the whole buffer, while a complete line is shorter
     * as its delimiter must fit too. Drop such lines as a whole to
     * avoid parsing incomplete data as separate lines. */

    bool chunk = strlen(line) >= sizeof(self->av_browse_buf) - 1;

    if (self->av_browse_discard)
    {
        /* The first shorter chunk, possibly empty, ends the long line */
        self->av_browse_discard = chunk;
        return;
    }

    if (chunk)
    {
        LOG(WARN, "avahi: %s: avahi-browse line too long, ignoring", self->av_name);
        self->av_browse_discard = true;
        return;
    }

    if (line[0] == '\0') return;

    LOG(DEBUG, "avahi: %s: avahi-browse: %s", self->av_name, line);

    /* Parse the avahi-browse output line,
     * to determine new services, removed services or resolved services.
     * - Update our bookkeeping inventory of discovered services accordingly
     * - Notify the upper layer about newly resolved services
     */
    avahi_browse_line_parse(self, line);
}

/* Handle I/O from an avahi-browse process instance */
static void avahi_browse_execsh_io_fn(execsh_async_t *esa, enum execsh_io io_type, const char *line)
{
    avahi_t *self = CONTAINER_OF(esa, avahi_t, av_browse);  // Get the instance

    if (io_type == EXECSH_IO_STDERR)
    {
        if (line[0] != '\0') LOG(WARN, "avahi: %s: avahi-browse: %s", self->av_name, line);
        return;
    }

    avahi_browse_output_handle(self, line);
}

/* avahi-browse instance exit handler: */
static void avahi_browse_execsh_exit_fn(execsh_async_t *esa, int exit_status)
{
    avahi_t *self = CONTAINER_OF(esa, avahi_t, av_browse);

    if (self->av_browse_stopping)
    {
        LOG(INFO, "avahi: %s: avahi-browse exited, exit_status=%d", self->av_name, exit_status);
    }
    else  // Unexpected exit, not due to us stopping it
    {
        /* We don't restart it. --no-fail survives daemon restarts, other exits are not expected */
        LOG(ERR,
            "avahi: %s: avahi-browse exited unexpectedly, exit_status=%d, discovery stopped until reconfigured",
            self->av_name,
            exit_status);
    }

    avahi_services_flush(self);
}

/* Start an avahi-browse instance for the given service type */
static bool avahi_browse_start(avahi_t *self)
{
    const char *script;
    pid_t pid;

    self->av_browse_discard = false;

    /* --parsable: machine readable output, --resolve: resolve host, address, port and TXT,
     * --no-db-lookup: raw service types (only available and needed with DBM/GDBM to turn off database lookups),
     * --no-fail: wait for the daemon if it is not up yet,
     * --ignore-local: skip services published by this host.
     * Probe for --no-db-lookup: --version exits 0 only if all options before it are recognized. */
    script =
            _S(
            if "$1" --no-db-lookup --version >/dev/null 2>&1; then
                exec "$1" --parsable --resolve --no-db-lookup --no-fail --ignore-local "$2";
            fi;
            exec "$1" --parsable --resolve --no-fail --ignore-local "$2");

    pid = execsh_async_start(
            &self->av_browse,
            script,
            CONFIG_OSN_LINUX_MDNS_SERVICE_AVAHI_BROWSE_BIN,
            self->av_service_type);
    if (pid == -1)
    {
        return false;
    }

    LOG(NOTICE,
        "avahi: %s: avahi-browse started: type=%s, interface=%s, pid=%jd",
        self->av_name,
        self->av_service_type,
        self->av_interface,
        (intmax_t)pid);

    return true;
}

/* Stop an avahi-browse instance and flush discovered services */
static void avahi_browse_stop(avahi_t *self)
{
    self->av_browse_stopping = true;
    execsh_async_stop(&self->av_browse);  // Calls the exit handler synchronously
    self->av_browse_stopping = false;

    avahi_services_flush(self);
}
/* Stop all avahi-browse instances and flush discovered services */
static void avahi_browse_stop_all(void)
{
    avahi_t *self;

    ds_tree_foreach (&avahi_list, self)
    {
        avahi_browse_stop(self);
    }
}
