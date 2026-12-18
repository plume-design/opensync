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

#include <dirent.h>
#include <errno.h>
#include <ev.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "ds_tree.h"
#include "execsh.h"
#include "kconfig.h"
#include "log.h"
#include "memutil.h"
#include "socks5_hevtun.h"
#include "util.h"

/* TUN interface name: SOCKS5_HEVTUN_IF_PREFIX<seq_num> */
#define SOCKS5_HEVTUN_IF_PREFIX "socks5-tun-"

/* Time given to stale processes to exit after SIGTERM before SIGKILL */
#define SOCKS5_HEVTUN_STALE_WAIT_MS 2000

/*
 * Periodic SOCKS5 server probe configuration
 */
#define SOCKS5_HEVTUN_SERVER_PROBE_TIME        5  /* Seconds between probes */
#define SOCKS5_HEVTUN_SERVER_PROBE_FIRST       3  /* Seconds from start to the first probe */
#define SOCKS5_HEVTUN_SERVER_PROBE_TIME_FAILED 20 /* Seconds to the next probe after one failed to start */
#define SOCKS5_HEVTUN_SERVER_PROBE_MAX_FAILS   3  /* Failed probes in a row before status failed */

/* All instances, keyed by name */
static ds_tree_t hevtun_list = DS_TREE_INIT(ds_str_cmp, struct socks5_hevtun, ht_tnode);

/* Processes left behind by any previous runs are swept once */
static bool hevtun_stale_swept;

/* Path to the SOCKS5 server probe script */
const char *socks5_hevtun_probe_script = CONFIG_INSTALL_PREFIX "/scripts/socks5_server_probe.sh";

static void socks5_hevtun_proc_io_fn(execsh_async_t *esa, enum execsh_io io_type, const char *line);
static void socks5_hevtun_proc_exit_fn(execsh_async_t *esa, int exit_status);

static void socks5_hevtun_stale_sweep(void);

static void socks5_hevtun_probe_io_fn(execsh_async_t *esa, enum execsh_io io_type, const char *line);
static void socks5_hevtun_probe_exit_fn(execsh_async_t *esa, int exit_status);
static void socks5_hevtun_probe_timer_fn(struct ev_loop *loop, ev_timer *w, int revents);
static void socks5_hevtun_probe_stop(socks5_hevtun_t *self);
static void socks5_hevtun_probe_schedule(socks5_hevtun_t *self, ev_tstamp after);

/*
 * ===========================================================================
 *  Status
 * ===========================================================================
 */

static void socks5_hevtun_status_set(socks5_hevtun_t *self, enum osn_socks5_client_status status)
{
    struct osn_socks5_client_status_info info;

    if (self->ht_status == status) return;

    self->ht_status = status;

    LOG(NOTICE,
        "socks5_hevtun: %s: status=%s, if_name=%s",
        self->ht_name,
        osn_socks5_client_status_to_str(status),
        self->ht_if_name);

    if (self->ht_status_cb == NULL) return;

    memset(&info, 0, sizeof(info));
    info.status = status;
    STRSCPY_WARN(info.if_name, self->ht_if_name);

    /* Notify upper layers of the status change */
    self->ht_status_cb(self->ht_name, &info);
}

/*
 * ===========================================================================
 *  Object lifecycle
 * ===========================================================================
 */

bool socks5_hevtun_init(socks5_hevtun_t *self, const char *name, const osn_ipany_addr_t *address)
{
    if (name == NULL || address == NULL) return false;

    if (ds_tree_find(&hevtun_list, name) != NULL)
    {
        LOG(ERR, "socks5_hevtun: %s: An instance with the same name already exists", name);
        return false;
    }

    memset(self, 0, sizeof(*self));

    self->ht_name = STRDUP(name);
    self->ht_port = OSN_SOCKS5_CLIENT_DEF_PORT;
    self->ht_udp_relay = OSN_SOCKS5_CLIENT_UDP_RELAY_UDP;
    self->ht_status = OSN_SOCKS5_CLIENT_STATUS_STOPPED;

    if (!socks5_hevtun_address_set(self, address))
    {
        FREE(self->ht_name);
        return false;
    }

    execsh_async_init(&self->ht_proc, socks5_hevtun_proc_exit_fn);
    execsh_async_set(&self->ht_proc, NULL, socks5_hevtun_proc_io_fn);

    execsh_async_init(&self->ht_probe, socks5_hevtun_probe_exit_fn);
    execsh_async_set(&self->ht_probe, NULL, socks5_hevtun_probe_io_fn);
    ev_timer_init(&self->ht_probe_timer, socks5_hevtun_probe_timer_fn, 0.0, 0.0);

    ds_tree_insert(&hevtun_list, self, self->ht_name);

    if (!hevtun_stale_swept)
    {
        socks5_hevtun_stale_sweep();
        hevtun_stale_swept = true;
    }

    return true;
}

static void socks5_hevtun_stop(socks5_hevtun_t *self)
{
    self->ht_stopping = true;
    socks5_hevtun_probe_stop(self);
    execsh_async_stop(&self->ht_proc); /* May invoke the exit handler */

    socks5_hevtun_status_set(self, OSN_SOCKS5_CLIENT_STATUS_STOPPED);
}

bool socks5_hevtun_fini(socks5_hevtun_t *self)
{
    socks5_hevtun_stop(self);

    if (self->ht_conf_file[0] != '\0' && unlink(self->ht_conf_file) != 0 && errno != ENOENT)
    {
        LOG(WARN, "socks5_hevtun: %s: Error removing %s: %s", self->ht_name, self->ht_conf_file, strerror(errno));
    }

    ds_tree_remove(&hevtun_list, self);
    FREE(self->ht_name);

    return true;
}

/*
 * ===========================================================================
 *  Configuration
 * ===========================================================================
 */

bool socks5_hevtun_address_set(socks5_hevtun_t *self, const osn_ipany_addr_t *address)
{
    /* For simplicity, only IPv4 proxy addresses are supported for now */
    if (address->addr_type != AF_INET)
    {
        LOG(ERR,
            "socks5_hevtun: %s: Unsupported proxy address: " PRI_osn_ipany_addr ", only IPv4 is supported",
            self->ht_name,
            FMT_osn_ipany_addr(*address));
        return false;
    }

    if (self->ht_address.addr.ip4.ia_addr.s_addr != address->addr.ip4.ia_addr.s_addr) self->ht_applied = false;
    self->ht_address = *address;

    return true;
}

bool socks5_hevtun_port_set(socks5_hevtun_t *self, int port)
{
    if (port < 1 || port > 65535)
    {
        LOG(ERR, "socks5_hevtun: %s: Invalid proxy port: %d", self->ht_name, port);
        return false;
    }

    if (self->ht_port != port) self->ht_applied = false;
    self->ht_port = port;

    return true;
}

bool socks5_hevtun_udp_relay_set(socks5_hevtun_t *self, enum osn_socks5_client_udp_relay udp_relay)
{
    if (self->ht_udp_relay != udp_relay) self->ht_applied = false;
    self->ht_udp_relay = udp_relay;

    return true;
}

/* Control characters would be folded or rejected by YAML in the config file */
static bool socks5_hevtun_cred_is_valid(const char *s)
{
    for (; *s != '\0'; s++)
    {
        if ((unsigned char)*s < 0x20 || *s == 0x7f) return false;
    }

    return true;
}

bool socks5_hevtun_user_pass_set(socks5_hevtun_t *self, const char *username, const char *password)
{
    if (username == NULL) username = "";
    if (password == NULL) password = "";

    if (strlen(username) >= sizeof(self->ht_username) || strlen(password) >= sizeof(self->ht_password))
    {
        LOG(ERR, "socks5_hevtun: %s: Username or password too long", self->ht_name);
        return false;
    }

    if (!socks5_hevtun_cred_is_valid(username) || !socks5_hevtun_cred_is_valid(password))
    {
        LOG(ERR, "socks5_hevtun: %s: Username or password contains control characters", self->ht_name);
        return false;
    }

    if (strcmp(self->ht_username, username) != 0 || strcmp(self->ht_password, password) != 0)
    {
        self->ht_applied = false;
    }
    STRSCPY_WARN(self->ht_username, username);
    STRSCPY_WARN(self->ht_password, password);

    return true;
}

bool socks5_hevtun_mark_set(socks5_hevtun_t *self, int mark)
{
    if (mark < 0)
    {
        LOG(ERR, "socks5_hevtun: %s: Invalid mark: %d", self->ht_name, mark);
        return false;
    }

    if (self->ht_mark != mark) self->ht_applied = false;
    self->ht_mark = mark;

    return true;
}

bool socks5_hevtun_notify_cb_set(socks5_hevtun_t *self, osn_socks5_client_notify_fn_t *fn)
{
    self->ht_status_cb = fn;

    return true;
}

/* Get the next lowest available sequence number for a new tunnel.
 * Return 0 if all numbers are taken.
 */
int socks5_hevtun_seq_num_assign(void)
{
    bool used[OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE + 1] = {false};
    socks5_hevtun_t *other;
    int seq_num;

    ds_tree_foreach (&hevtun_list, other)
    {
        if (other->ht_seq_num >= 1 && other->ht_seq_num <= OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE)
        {
            used[other->ht_seq_num] = true;
        }
    }

    for (seq_num = 1; seq_num <= OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE; seq_num++)
    {
        if (!used[seq_num]) return seq_num;
    }

    return 0;
}

/* Escape a string for a YAML single-quoted scalar.
 * Only the quote itself needs escaping, by doubling it.  */
static void socks5_hevtun_yaml_squote(const char *in, char *out, size_t out_sz)
{
    size_t out_len = 0;

    /* Room for a doubled quote and the terminating NUL */
    for (; *in != '\0' && out_len + 2 < out_sz; in++)
    {
        if (*in == '\'') out[out_len++] = '\'';
        out[out_len++] = *in;
    }

    out[out_len] = '\0';
}

/*
 * Create the config directory or accept an existing one only if it is a real
 * directory we own. Owner-only access keeps others from reading credentials
 * or planting files and symlinks in it.
 */
static bool socks5_hevtun_conf_dir_prepare(const char *name)
{
    const char *dir = CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR;
    struct stat st;

    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
    {
        LOG(ERR, "socks5_hevtun: %s: Error creating %s: %s", name, dir, strerror(errno));
        return false;
    }

    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
    {
        LOG(ERR, "socks5_hevtun: %s: %s is not a directory owned by us", name, dir);
        return false;
    }

    if ((st.st_mode & 0077) != 0 && chmod(dir, 0700) != 0)
    {
        LOG(ERR, "socks5_hevtun: %s: Error restricting access to %s: %s", name, dir, strerror(errno));
        return false;
    }

    return true;
}

/* Write hev-socks5-tunnel configuration file */
bool socks5_hevtun_config_write(socks5_hevtun_t *self)
{
    char quoted[2 * OSN_SOCKS5_CLIENT_CRED_LEN];
    bool auth;
    FILE *f;
    int fd;

    if (self->ht_seq_num == 0)
    {
        /* Assign a sequence number if not already assigned */
        self->ht_seq_num = socks5_hevtun_seq_num_assign();
        if (self->ht_seq_num == 0)
        {
            LOG(ERR,
                "socks5_hevtun: %s: Too many tunnels, maximum is %d",
                self->ht_name,
                OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE);
            return false;
        }

        /* Construct the interface name and configuration file path (based on sequence number) */
        snprintf(self->ht_if_name, sizeof(self->ht_if_name), SOCKS5_HEVTUN_IF_PREFIX "%d", self->ht_seq_num);
        snprintf(
                self->ht_conf_file,
                sizeof(self->ht_conf_file),
                "%s/%s.yaml",
                CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR,
                self->ht_if_name);
    }

    /* socks5 authentication only makes sense if both username and password are set */
    auth = (self->ht_username[0] != '\0' && self->ht_password[0] != '\0');
    if (!auth && (self->ht_username[0] != '\0' || self->ht_password[0] != '\0'))
    {
        LOG(WARN,
            "socks5_hevtun: %s: Only one of username and password set, proxy authentication disabled",
            self->ht_name);
    }

    /* The parent directory must exist, see the Kconfig help */
    if (!socks5_hevtun_conf_dir_prepare(self->ht_name)) return false;

    /* The file holds the proxy password: owner access only */
    fd = open(self->ht_conf_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 || (f = fdopen(fd, "w")) == NULL)
    {
        LOG(ERR,
            "socks5_hevtun: %s: Error opening %s for writing: %s",
            self->ht_name,
            self->ht_conf_file,
            strerror(errno));
        if (fd >= 0) close(fd);
        return false;
    }

    fprintf(f, "tunnel:\n");
    fprintf(f, "  name: %s\n", self->ht_if_name);
    /* TUN address <prefix>.<seq_num>/32, none if the prefix is empty */
    if (CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_ADDR_PREF[0] != '\0')
    {
        fprintf(f, "  ipv4: " CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_ADDR_PREF ".%d\n", self->ht_seq_num);
    }
    fprintf(f, "\n");
    fprintf(f, "socks5:\n");
    fprintf(f, "  address: '" PRI_osn_ipany_addr "'\n", FMT_osn_ipany_addr(self->ht_address));
    fprintf(f, "  port: %d\n", self->ht_port);

    /* UDP relay method: Anything but 'udp' means UDP over TCP to hev-socks5-tunnel */
    fprintf(f, "  udp: '%s'\n", self->ht_udp_relay == OSN_SOCKS5_CLIENT_UDP_RELAY_UDP ? "udp" : "tcp");

    /* Optional socket mark: 0 is "no mark"  */
    if (self->ht_mark != 0)
    {
        fprintf(f, "  mark: %d\n", self->ht_mark);
    }

    /* Optional authentication */
    if (auth)
    {
        socks5_hevtun_yaml_squote(self->ht_username, quoted, sizeof(quoted));
        fprintf(f, "  username: '%s'\n", quoted);
        socks5_hevtun_yaml_squote(self->ht_password, quoted, sizeof(quoted));
        fprintf(f, "  password: '%s'\n", quoted);
    }
    fprintf(f, "\n");

    /* All output goes to stdout, where our process I/O handler reads it */
    fprintf(f, "misc:\n");
    fprintf(f, "  log-level: warn\n");
    fprintf(f, "  log-file: stdout\n");

    if (fclose(f) != 0)
    {
        LOG(ERR, "socks5_hevtun: %s: Error writing %s: %s", self->ht_name, self->ht_conf_file, strerror(errno));
        return false;
    }

    return true;
}

/*
 * ===========================================================================
 *  hev-socks5-tunnel process
 * ===========================================================================
 */

/* io handler for hev-socks5-tunnel process */
static void socks5_hevtun_proc_io_fn(execsh_async_t *esa, enum execsh_io io_type, const char *line)
{
    socks5_hevtun_t *self = CONTAINER_OF(esa, socks5_hevtun_t, ht_proc);

    (void)io_type;

    /* The shell echoes the exec line; the config limits the rest to warnings and errors */
    if (strncmp(line, "+ ", 2) == 0)
    {
        LOG(DEBUG, "socks5_hevtun: %s: %s", self->ht_name, line);
        return;
    }

    LOG(WARN, "socks5_hevtun: %s: hev-socks5-tunnel: %s", self->ht_name, line);
}

/* exit handler for hev-socks5-tunnel process */
static void socks5_hevtun_proc_exit_fn(execsh_async_t *esa, int exit_status)
{
    socks5_hevtun_t *self = CONTAINER_OF(esa, socks5_hevtun_t, ht_proc);

    /* Stopped intentionally */
    if (self->ht_stopping)
    {
        LOG(INFO, "socks5_hevtun: %s: hev-socks5-tunnel stopped, exit_status=%d", self->ht_name, exit_status);
        return;
    }

    /* Unexpected exit */
    LOG(ERR, "socks5_hevtun: %s: hev-socks5-tunnel exited unexpectedly, exit_status=%d", self->ht_name, exit_status);
    socks5_hevtun_probe_stop(self);
    socks5_hevtun_status_set(self, OSN_SOCKS5_CLIENT_STATUS_FAILED);
}

/* Start the hev-socks5-tunnel process */
static bool socks5_hevtun_start(socks5_hevtun_t *self)
{
    pid_t pid;

    self->ht_stopping = false;

    pid = execsh_async_start(
            &self->ht_proc,
            _S(exec "$1" "$2"),
               CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_BIN,
               self->ht_conf_file);
    if (pid == -1)
    {
        LOG(ERR, "socks5_hevtun: %s: Error starting %s", self->ht_name, CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_BIN);
        return false;
    }

    LOG(NOTICE,
        "socks5_hevtun: %s: hev-socks5-tunnel started: if_name=%s, proxy=" PRI_osn_ipany_addr
        ":%d, udp=%s, auth=%s, mark=%d, pid=%jd",
        self->ht_name,
        self->ht_if_name,
        FMT_osn_ipany_addr(self->ht_address),
        self->ht_port,
        self->ht_udp_relay == OSN_SOCKS5_CLIENT_UDP_RELAY_UDP ? "udp" : "tcp",
        self->ht_username[0] != '\0' ? "yes" : "no",
        self->ht_mark,
        (intmax_t)pid);

    socks5_hevtun_status_set(self, OSN_SOCKS5_CLIENT_STATUS_PENDING);

    /* Active or failed comes from the server probes, for as long as the process lives */

    /* "active" or "failed" status determined by probing the SOCKS5 server
     *   - (because without actual client connections trying to be proxied,
            we can't know if the server is live)
     */
    self->ht_probe_fails = 0;
    socks5_hevtun_probe_schedule(self, SOCKS5_HEVTUN_SERVER_PROBE_FIRST);

    return true;
}

/* Apply the config / start the socks5 hev-tunnel */
bool socks5_hevtun_apply(socks5_hevtun_t *self)
{
    if (self->ht_applied && self->ht_proc.esa_running) return true;

    socks5_hevtun_stop(self);

    if (!socks5_hevtun_config_write(self) || !socks5_hevtun_start(self))
    {
        socks5_hevtun_status_set(self, OSN_SOCKS5_CLIENT_STATUS_FAILED);
        return false;
    }

    self->ht_applied = true;

    return true;
}

/*
 * ===========================================================================
 *  SOCKS5 server probe
 * ===========================================================================
 */

/* Kill a probe in progress, its exit is then not a result */
static void socks5_hevtun_probe_kill(socks5_hevtun_t *self)
{
    self->ht_probe_stopping = true;
    execsh_async_stop(&self->ht_probe); /* May invoke the exit handler */
    self->ht_probe_stopping = false;
}

/*
 * Schedule the next probe. One-shot: the next one is scheduled when this probe
 * exits, so a slow probe never overlaps the next one.
 */
static void socks5_hevtun_probe_schedule(socks5_hevtun_t *self, ev_tstamp after)
{
    ev_timer_stop(EV_DEFAULT, &self->ht_probe_timer);
    ev_timer_set(&self->ht_probe_timer, after, 0.0);
    ev_timer_start(EV_DEFAULT, &self->ht_probe_timer);
}

/* Stop probing: the timer and any probe in progress */
static void socks5_hevtun_probe_stop(socks5_hevtun_t *self)
{
    ev_timer_stop(EV_DEFAULT, &self->ht_probe_timer);
    socks5_hevtun_probe_kill(self);
}

/*
 * Account for one probe result.
 */
static void socks5_hevtun_probe_result(socks5_hevtun_t *self, bool ok, const char *reason)
{
    if (ok)
    {
        /* Report status ACTIVE */
        self->ht_probe_fails = 0;
        socks5_hevtun_status_set(self, OSN_SOCKS5_CLIENT_STATUS_ACTIVE);
        return;
    }

    /* To possibly prevent flapping: */
    self->ht_probe_fails++;

    /* Log only the failures leading up to status failed */
    if (self->ht_probe_fails <= SOCKS5_HEVTUN_SERVER_PROBE_MAX_FAILS)
    {
        LOG(NOTICE,
            "socks5_hevtun: %s: server probe failed (%d/%d): %s",
            self->ht_name,
            self->ht_probe_fails,
            SOCKS5_HEVTUN_SERVER_PROBE_MAX_FAILS,
            reason);
    }

    if (self->ht_probe_fails >= SOCKS5_HEVTUN_SERVER_PROBE_MAX_FAILS)
    {
        /* Report status FAILED */
        socks5_hevtun_status_set(self, OSN_SOCKS5_CLIENT_STATUS_FAILED);
    }
}

/* io handler for the probe script */
static void socks5_hevtun_probe_io_fn(execsh_async_t *esa, enum execsh_io io_type, const char *line)
{
    socks5_hevtun_t *self = CONTAINER_OF(esa, socks5_hevtun_t, ht_probe);

    if (io_type == EXECSH_IO_STDOUT)
    {
        /* A failed probe gives outputs a reason on stdout */
        STRSCPY(self->ht_probe_msg, line);
        return;
    }

    LOG(DEBUG, "socks5_hevtun: %s: server probe: %s", self->ht_name, line);
}

/* exit handler for the SOCKS5 server probe script: its exit status is the probe result */
static void socks5_hevtun_probe_exit_fn(execsh_async_t *esa, int exit_status)
{
    socks5_hevtun_t *self = CONTAINER_OF(esa, socks5_hevtun_t, ht_probe);

    if (self->ht_probe_stopping) return; /* The probe is being stopped, ignore its exit */

    switch (exit_status)
    {
        case 0:
            LOG(DEBUG, "socks5_hevtun: %s: server probe ok", self->ht_name);
            socks5_hevtun_probe_result(self, true, NULL);
            break;

        case 1:
            socks5_hevtun_probe_result(self, false, self->ht_probe_msg);
            break;

        default:
            /* The probe could not run: that says nothing about the server */
            LOG(ERR,
                "socks5_hevtun: %s: server probe error, exit_status=%d: %s",
                self->ht_name,
                exit_status,
                self->ht_probe_msg);
            break;
    }

    /* Schedule the next SOCKS5 proxy server probe: */
    socks5_hevtun_probe_schedule(self, SOCKS5_HEVTUN_SERVER_PROBE_TIME);
}

/* Start one probe of the SOCKS5 server */
bool socks5_hevtun_probe_start(socks5_hevtun_t *self)
{
    /* If a previous probe is still running, consider it failed and kill it */
    if (self->ht_probe.esa_running)
    {
        socks5_hevtun_probe_kill(self);
        socks5_hevtun_probe_result(self, false, "still running at the next probe time");
    }

    self->ht_probe_msg[0] = '\0';

    /*
     * The probe reads the server addr/port and credentials from the config file
     * the running tunnel was started with.
     */
    return execsh_async_start(
            &self->ht_probe,
            _S(exec "$1" "$2"),
               socks5_hevtun_probe_script,
               self->ht_conf_file)
            != -1;
}

static void socks5_hevtun_probe_timer_fn(struct ev_loop *loop, ev_timer *w, int revents)
{
    socks5_hevtun_t *self = CONTAINER_OF(w, socks5_hevtun_t, ht_probe_timer);

    (void)loop;
    (void)revents;

    /* Start the SOCKS5 server probe: */
    if (!socks5_hevtun_probe_start(self))
    {
        LOG(ERR, "socks5_hevtun: %s: server probe failed to start", self->ht_name);
        socks5_hevtun_probe_schedule(self, SOCKS5_HEVTUN_SERVER_PROBE_TIME_FAILED);
    }
}

/*
 * ===========================================================================
 *  Stale processes handling
 * ===========================================================================
 */

/* Pid of a /proc entry, 0 if the entry is not a process */
static pid_t socks5_hevtun_proc_pid(const char *d_name)
{
    char *end;
    long pid;

    pid = strtol(d_name, &end, 10);
    if (*d_name == '\0' || *end != '\0' || pid <= 0) return 0;

    return (pid_t)pid;
}

/* Determine if this is a pid of a hev-socks5-tunnel that we have started. */
static bool socks5_hevtun_proc_is_ours(pid_t pid)
{
    char path[C_MAXPATH_LEN];
    char cmdline[2 * C_MAXPATH_LEN];
    const char *conf_dir = CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR;
    size_t conf_dir_len = strlen(conf_dir);
    const char *arg1;
    ssize_t n;
    int fd;

    /* Find the PID command line from proc: */
    snprintf(path, sizeof(path), "/proc/%jd/cmdline", (intmax_t)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    n = read(fd, cmdline, sizeof(cmdline) - 1);
    close(fd);
    if (n <= 0) return false;
    cmdline[n] = '\0';

    /* argv[0] should be the binary path we used to start the process */
    if (strcmp(cmdline, CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_BIN) != 0) return false;

    /* argv[1] should be there and it should be a file in our config dir */
    arg1 = memchr(cmdline, '\0', n);
    if (arg1 == NULL || arg1 + 1 >= cmdline + n) return false;
    arg1++;

    return strncmp(arg1, conf_dir, conf_dir_len) == 0 && arg1[conf_dir_len] == '/';
}

/* Is any of the processes still running? */
static bool socks5_hevtun_any_alive(const pid_t *pids, int npids)
{
    int i;

    for (i = 0; i < npids; i++)
    {
        /* kill(pid, 0) checks that the process exists */
        if (kill(pids[i], 0) == 0) return true;
    }

    return false;
}

/**
 * Sweep and terminate stale hev-socks5-tunnel processes from
 * previous runs.
 */
static void socks5_hevtun_stale_sweep(void)
{
    pid_t pids[OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE];
    int npids = 0;
    struct dirent *de;
    DIR *dir;
    int ms;
    int i;

    /* We don't configure hev-socks5-tunnel with "pid-file" option in its
     * config file because that would make it daemonize itself, and then we
     * could not get its stdout/stderr. Thus, the bellow method of
     * sweeping /proc and determine which processes are ours "from before".
     */

    dir = opendir("/proc");
    if (dir == NULL) return;

    while ((de = readdir(dir)) != NULL && npids < (int)ARRAY_LEN(pids))
    {
        pid_t pid = socks5_hevtun_proc_pid(de->d_name);

        if (pid == 0 || pid == getpid()) continue;
        /* Determine if this this is "our process": */
        if (!socks5_hevtun_proc_is_ours(pid)) continue;

        /* Ask the process to terminate gracefully */
        LOG(NOTICE, "socks5_hevtun: Terminating stale hev-socks5-tunnel process, pid=%jd", (intmax_t)pid);
        kill(pid, SIGTERM);
        pids[npids++] = pid;
    }

    closedir(dir);

    /* Wait for all stale processes to exit gracefully, or until the timeout expires */
    for (ms = 0; ms < SOCKS5_HEVTUN_STALE_WAIT_MS && socks5_hevtun_any_alive(pids, npids); ms += 100)
    {
        usleep(100 * 1000);
    }

    /* SIGKILL for any remaining stale processes */
    for (i = 0; i < npids; i++)
    {
        if (kill(pids[i], 0) != 0) continue;

        LOG(WARN, "socks5_hevtun: Stale process pid=%jd still alive, killing", (intmax_t)pids[i]);
        kill(pids[i], SIGKILL);
    }
}
