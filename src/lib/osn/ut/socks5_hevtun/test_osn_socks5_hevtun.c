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

#include <ev.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "kconfig.h"
#include "log.h"
#include "socks5_hevtun.h"
#include "unit_test_utils.h"
#include "unity.h"

static char *test_name = "OSN_SOCKS5_CLIENT_HEVTUN_TEST";

static int ut_notify_count;
static char ut_notify_name[OSN_SOCKS5_CLIENT_NAME_LEN];
static struct osn_socks5_client_status_info ut_last;

static void ut_notify_fn(const char *name, const struct osn_socks5_client_status_info *status)
{
    ut_notify_count++;
    snprintf(ut_notify_name, sizeof(ut_notify_name), "%s", name);
    ut_last = *status;
}

static void ut_reset(void)
{
    ut_notify_count = 0;
    ut_notify_name[0] = '\0';
    memset(&ut_last, 0, sizeof(ut_last));
}

/* Parse an address string, the test fails if it is invalid */
static osn_ipany_addr_t ut_addr(const char *str)
{
    osn_ipany_addr_t addr;

    TEST_ASSERT_TRUE_MESSAGE(osn_ipany_addr_from_str(&addr, str), str);

    return addr;
}

/* Read the whole config file into buf */
static void ut_file_read(const char *path, char *buf, size_t sz)
{
    FILE *f = fopen(path, "r");
    size_t n;

    TEST_ASSERT_NOT_NULL_MESSAGE(f, path);
    n = fread(buf, 1, sz - 1, f);
    buf[n] = '\0';
    fclose(f);
}

static void test_init_defaults_and_validation(void)
{
    socks5_hevtun_t a;
    socks5_hevtun_t dup;
    socks5_hevtun_t bad;
    osn_ipany_addr_t addr1 = ut_addr("10.0.0.1");
    osn_ipany_addr_t addr2 = ut_addr("10.0.0.2");
    osn_ipany_addr_t addr6 = ut_addr("2001:db8::1");

    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr1));
    TEST_ASSERT_EQUAL_STRING("a", a.ht_name);
    TEST_ASSERT_EQUAL_STRING("10.0.0.1", FMT_osn_ipany_addr(a.ht_address));
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_DEF_PORT, a.ht_port);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_UDP_RELAY_UDP, a.ht_udp_relay);
    TEST_ASSERT_EQUAL_INT(0, a.ht_seq_num);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_STOPPED, a.ht_status);
    TEST_ASSERT_FALSE(a.ht_applied);
    TEST_ASSERT_EQUAL_STRING("", a.ht_if_name);

    /* Names are unique */
    TEST_ASSERT_FALSE(socks5_hevtun_init(&dup, "a", &addr2));

    /* Only an IPv4 proxy address is supported */
    TEST_ASSERT_FALSE(socks5_hevtun_init(&bad, "v6", &addr6));
    TEST_ASSERT_FALSE(socks5_hevtun_init(&bad, "bad", NULL));

    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));

    /* The name is free again */
    TEST_ASSERT_TRUE(socks5_hevtun_init(&dup, "a", &addr2));
    TEST_ASSERT_TRUE(socks5_hevtun_fini(&dup));
}

static void test_setters(void)
{
    socks5_hevtun_t a;
    osn_ipany_addr_t addr1 = ut_addr("10.0.0.1");
    osn_ipany_addr_t addr2 = ut_addr("10.0.0.2");
    osn_ipany_addr_t addr6 = ut_addr("2001:db8::1");

    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr1));

    TEST_ASSERT_FALSE(socks5_hevtun_port_set(&a, 0));
    TEST_ASSERT_FALSE(socks5_hevtun_port_set(&a, 65536));

    /* An IPv6 address is rejected, the IPv4 one is kept */
    TEST_ASSERT_FALSE(socks5_hevtun_address_set(&a, &addr6));
    TEST_ASSERT_EQUAL_STRING("10.0.0.1", FMT_osn_ipany_addr(a.ht_address));

    /* Every setter that changes a value marks the config as not applied */
    a.ht_applied = true;
    TEST_ASSERT_TRUE(socks5_hevtun_port_set(&a, 1081));
    TEST_ASSERT_FALSE(a.ht_applied);
    TEST_ASSERT_EQUAL_INT(1081, a.ht_port);

    a.ht_applied = true;
    TEST_ASSERT_TRUE(socks5_hevtun_address_set(&a, &addr2));
    TEST_ASSERT_FALSE(a.ht_applied);
    TEST_ASSERT_EQUAL_STRING("10.0.0.2", FMT_osn_ipany_addr(a.ht_address));

    a.ht_applied = true;
    TEST_ASSERT_TRUE(socks5_hevtun_udp_relay_set(&a, OSN_SOCKS5_CLIENT_UDP_RELAY_TCP));
    TEST_ASSERT_FALSE(a.ht_applied);

    a.ht_applied = true;
    TEST_ASSERT_TRUE(socks5_hevtun_user_pass_set(&a, "user", "pass"));
    TEST_ASSERT_FALSE(a.ht_applied);
    TEST_ASSERT_EQUAL_STRING("user", a.ht_username);
    TEST_ASSERT_EQUAL_STRING("pass", a.ht_password);

    /* RFC 1929 limit is 255 bytes; rejected credentials are not stored */
    char cred[257];
    memset(cred, 'x', sizeof(cred) - 1);
    cred[sizeof(cred) - 1] = '\0';
    a.ht_applied = true;
    TEST_ASSERT_FALSE(socks5_hevtun_user_pass_set(&a, "new", cred));
    TEST_ASSERT_FALSE(socks5_hevtun_user_pass_set(&a, "new", "pa\nss"));
    TEST_ASSERT_TRUE(a.ht_applied);
    TEST_ASSERT_EQUAL_STRING("user", a.ht_username);
    TEST_ASSERT_EQUAL_STRING("pass", a.ht_password);
    cred[255] = '\0';
    TEST_ASSERT_TRUE(socks5_hevtun_user_pass_set(&a, "user", cred));
    TEST_ASSERT_EQUAL_STRING(cred, a.ht_password);

    a.ht_applied = true;
    TEST_ASSERT_TRUE(socks5_hevtun_mark_set(&a, 437));
    TEST_ASSERT_FALSE(a.ht_applied);
    TEST_ASSERT_EQUAL_INT(437, a.ht_mark);

    /* Setting the current values keeps the config applied */
    a.ht_applied = true;
    TEST_ASSERT_TRUE(socks5_hevtun_address_set(&a, &addr2));
    TEST_ASSERT_TRUE(socks5_hevtun_port_set(&a, 1081));
    TEST_ASSERT_TRUE(socks5_hevtun_udp_relay_set(&a, OSN_SOCKS5_CLIENT_UDP_RELAY_TCP));
    TEST_ASSERT_TRUE(socks5_hevtun_user_pass_set(&a, "user", cred));
    TEST_ASSERT_TRUE(socks5_hevtun_mark_set(&a, 437));
    TEST_ASSERT_TRUE(a.ht_applied);

    /* A negative mark is rejected, the current one is kept */
    TEST_ASSERT_FALSE(socks5_hevtun_mark_set(&a, -1));
    TEST_ASSERT_EQUAL_INT(437, a.ht_mark);

    /* NULL unsets */
    TEST_ASSERT_TRUE(socks5_hevtun_user_pass_set(&a, NULL, NULL));
    TEST_ASSERT_EQUAL_STRING("", a.ht_username);
    TEST_ASSERT_EQUAL_STRING("", a.ht_password);

    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));
}

static void test_seq_num_assign(void)
{
    socks5_hevtun_t a, b, c;
    osn_ipany_addr_t addr = ut_addr("10.0.0.1");

    TEST_ASSERT_EQUAL_INT(1, socks5_hevtun_seq_num_assign());

    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr));
    TEST_ASSERT_TRUE(socks5_hevtun_init(&b, "b", &addr));
    TEST_ASSERT_TRUE(socks5_hevtun_init(&c, "c", &addr));

    /* Unapplied instances hold no number */
    TEST_ASSERT_EQUAL_INT(1, socks5_hevtun_seq_num_assign());

    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&a));
    TEST_ASSERT_EQUAL_INT(1, a.ht_seq_num);
    TEST_ASSERT_EQUAL_STRING("socks5-tun-1", a.ht_if_name);
    TEST_ASSERT_EQUAL_STRING(CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR "/socks5-tun-1.yaml", a.ht_conf_file);

    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&b));
    TEST_ASSERT_EQUAL_INT(2, b.ht_seq_num);
    TEST_ASSERT_EQUAL_STRING("socks5-tun-2", b.ht_if_name);

    /* The number is kept on rewrite */
    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&a));
    TEST_ASSERT_EQUAL_INT(1, a.ht_seq_num);

    /* The lowest free number is reused */
    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));
    TEST_ASSERT_EQUAL_INT(1, socks5_hevtun_seq_num_assign());
    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&c));
    TEST_ASSERT_EQUAL_INT(1, c.ht_seq_num);
    TEST_ASSERT_EQUAL_INT(3, socks5_hevtun_seq_num_assign());

    /* All numbers taken */
    b.ht_seq_num = 2;
    c.ht_seq_num = 1;
    {
        socks5_hevtun_t *many = calloc(OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE, sizeof(*many));
        char name[16];
        int i;

        TEST_ASSERT_NOT_NULL(many);
        for (i = 3; i <= OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE; i++)
        {
            snprintf(name, sizeof(name), "m%d", i);
            TEST_ASSERT_TRUE(socks5_hevtun_init(&many[i - 1], name, &addr));
            many[i - 1].ht_seq_num = i;
        }
        TEST_ASSERT_EQUAL_INT(0, socks5_hevtun_seq_num_assign());
        for (i = 3; i <= OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE; i++)
        {
            TEST_ASSERT_TRUE(socks5_hevtun_fini(&many[i - 1]));
        }
        free(many);
    }

    TEST_ASSERT_TRUE(socks5_hevtun_fini(&b));
    TEST_ASSERT_TRUE(socks5_hevtun_fini(&c));

    /* fini removes the config file */
    TEST_ASSERT_NOT_EQUAL(0, access(CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR "/socks5-tun-1.yaml", F_OK));
    TEST_ASSERT_NOT_EQUAL(0, access(CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR "/socks5-tun-2.yaml", F_OK));
}

static void test_config_write(void)
{
    socks5_hevtun_t a;
    struct stat st;
    char buf[4096];
    char expected[4096];
    char ipv4[64] = "";
    osn_ipany_addr_t addr1 = ut_addr("192.0.2.10");
    osn_ipany_addr_t addr2 = ut_addr("198.51.100.7");

    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr1));
    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&a));

    /* Owner access only: it may hold the password */
    TEST_ASSERT_EQUAL_INT(0, stat(a.ht_conf_file, &st));
    TEST_ASSERT_EQUAL_INT(0600, st.st_mode & 0777);
    TEST_ASSERT_EQUAL_INT(0, stat(CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_CONF_DIR, &st));
    TEST_ASSERT_EQUAL_INT(0700, st.st_mode & 0777);

    /* No ipv4 line if the Kconfig prefix is empty */
    if (CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_ADDR_PREF[0] != '\0')
    {
        snprintf(ipv4, sizeof(ipv4), "  ipv4: %s.1\n", CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_ADDR_PREF);
    }
    snprintf(
            expected,
            sizeof(expected),
            "tunnel:\n"
            "  name: socks5-tun-1\n"
            "%s"
            "\n"
            "socks5:\n"
            "  address: '192.0.2.10'\n"
            "  port: 1080\n"
            "  udp: 'udp'\n"
            "\n"
            "misc:\n"
            "  log-level: warn\n"
            "  log-file: stdout\n",
            ipv4);

    ut_file_read(a.ht_conf_file, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING(expected, buf);

    /* Other proxy, TCP relay, credentials with a quote to escape */
    TEST_ASSERT_TRUE(socks5_hevtun_address_set(&a, &addr2));
    TEST_ASSERT_TRUE(socks5_hevtun_port_set(&a, 8080));
    TEST_ASSERT_TRUE(socks5_hevtun_udp_relay_set(&a, OSN_SOCKS5_CLIENT_UDP_RELAY_TCP));
    TEST_ASSERT_TRUE(socks5_hevtun_user_pass_set(&a, "us'er", "p'a''ss"));
    TEST_ASSERT_TRUE(socks5_hevtun_mark_set(&a, 437));
    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&a));
    ut_file_read(a.ht_conf_file, buf, sizeof(buf));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  udp: 'tcp'\n  mark: 437\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  address: '198.51.100.7'\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  port: 8080\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  udp: 'tcp'\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  username: 'us''er'\n"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "  password: 'p''a''''ss'\n"));

    /* Only one credential: authentication is left out */
    TEST_ASSERT_TRUE(socks5_hevtun_user_pass_set(&a, "user", ""));
    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&a));
    ut_file_read(a.ht_conf_file, buf, sizeof(buf));
    TEST_ASSERT_NULL(strstr(buf, "username"));
    TEST_ASSERT_NULL(strstr(buf, "password"));

    /* Mark 0: no mark line */
    TEST_ASSERT_TRUE(socks5_hevtun_mark_set(&a, 0));
    TEST_ASSERT_TRUE(socks5_hevtun_config_write(&a));
    ut_file_read(a.ht_conf_file, buf, sizeof(buf));
    TEST_ASSERT_NULL(strstr(buf, "mark"));

    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));
}

static void ut_wait_status_timeout_fn(struct ev_loop *loop, ev_timer *w, int revents)
{
    bool *timed_out = w->data;

    *timed_out = true;
}

/* Run the event loop until the status changes or the timeout expires.
 * A timer is needed as EVRUN_ONCE blocks until some event arrives. */
static void ut_wait_status(const socks5_hevtun_t *self, enum osn_socks5_client_status status, double timeout)
{
    bool timed_out = false;
    ev_timer timer;

    ev_timer_init(&timer, ut_wait_status_timeout_fn, timeout, 0.0);
    timer.data = &timed_out;
    ev_now_update(EV_DEFAULT);
    ev_timer_start(EV_DEFAULT, &timer);

    while (self->ht_status != status && !timed_out)
    {
        ev_run(EV_DEFAULT, EVRUN_ONCE);
    }

    ev_timer_stop(EV_DEFAULT, &timer);
}

static void test_apply_notify(void)
{
    socks5_hevtun_t a;
    osn_ipany_addr_t addr = ut_addr("10.0.0.1");

    if (access(CONFIG_OSN_LINUX_SOCKS5_CLIENT_HEVTUN_BIN, X_OK) == 0)
    {
        TEST_IGNORE_MESSAGE("hev-socks5-tunnel is installed: the failure path cannot be tested");
    }

    ut_reset();
    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr));
    TEST_ASSERT_TRUE(socks5_hevtun_notify_cb_set(&a, ut_notify_fn));

    /* The process is started: pending until it fails */
    TEST_ASSERT_TRUE(socks5_hevtun_apply(&a));
    TEST_ASSERT_TRUE(a.ht_applied);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_PENDING, a.ht_status);
    TEST_ASSERT_EQUAL_INT(1, ut_notify_count);
    TEST_ASSERT_EQUAL_STRING("a", ut_notify_name);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_PENDING, ut_last.status);
    TEST_ASSERT_EQUAL_STRING("socks5-tun-1", ut_last.if_name);
    TEST_ASSERT_TRUE(ev_is_active(&a.ht_probe_timer));

    /* The missing binary makes the process exit: failed, no restart */
    ut_wait_status(&a, OSN_SOCKS5_CLIENT_STATUS_FAILED, 5.0);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_FAILED, a.ht_status);
    TEST_ASSERT_EQUAL_INT(2, ut_notify_count);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_FAILED, ut_last.status);
    TEST_ASSERT_FALSE(a.ht_proc.esa_running);
    TEST_ASSERT_FALSE(ev_is_active(&a.ht_probe_timer));

    /* Re-apply restarts a failed tunnel: stopped, then pending again */
    TEST_ASSERT_TRUE(socks5_hevtun_apply(&a));
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_PENDING, a.ht_status);
    TEST_ASSERT_EQUAL_INT(4, ut_notify_count);
    ut_wait_status(&a, OSN_SOCKS5_CLIENT_STATUS_FAILED, 5.0);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_FAILED, a.ht_status);

    /* Nothing is reported once the callback is unset */
    TEST_ASSERT_TRUE(socks5_hevtun_notify_cb_set(&a, NULL));
    ut_reset();
    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));
    TEST_ASSERT_EQUAL_INT(0, ut_notify_count);

    /* fini reports stopped */
    ut_reset();
    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr));
    TEST_ASSERT_TRUE(socks5_hevtun_notify_cb_set(&a, ut_notify_fn));
    TEST_ASSERT_TRUE(socks5_hevtun_apply(&a));
    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));
    TEST_ASSERT_EQUAL_INT(2, ut_notify_count);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_STOPPED, ut_last.status);
}

/* Write an executable stub probe script with the given body */
static void ut_stub_write(const char *path, const char *body)
{
    FILE *f = fopen(path, "w");

    TEST_ASSERT_NOT_NULL_MESSAGE(f, path);
    fprintf(f, "#!/bin/sh\n%s", body);
    fclose(f);
    TEST_ASSERT_EQUAL_INT(0, chmod(path, 0755));
}

/* Run one probe with the given stub script and wait for it to exit */
static void ut_probe(socks5_hevtun_t *self, const char *script)
{
    ev_tstamp deadline = ev_time() + 5.0;

    socks5_hevtun_probe_script = script;
    TEST_ASSERT_TRUE(socks5_hevtun_probe_start(self));

    while (self->ht_probe.esa_running && ev_time() < deadline)
    {
        ev_run(EV_DEFAULT, EVRUN_ONCE);
    }
    TEST_ASSERT_FALSE(self->ht_probe.esa_running);
}

static void test_probe(void)
{
    socks5_hevtun_t a;
    osn_ipany_addr_t addr = ut_addr("192.0.2.10");
    char dir[] = "/tmp/socks5_probe_ut.XXXXXX";
    char ok[64], fail[64], err[64], hang[64], args_file[64];
    char body[256];
    char buf[64];
    int i;

    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    snprintf(args_file, sizeof(args_file), "%s/args", dir);
    snprintf(ok, sizeof(ok), "%s/ok.sh", dir);
    snprintf(fail, sizeof(fail), "%s/fail.sh", dir);
    snprintf(err, sizeof(err), "%s/err.sh", dir);
    snprintf(hang, sizeof(hang), "%s/hang.sh", dir);
    snprintf(body, sizeof(body), "echo \"$*\" > %s\nexit 0\n", args_file);
    ut_stub_write(ok, body);
    ut_stub_write(fail, "echo 'no reply'\nexit 1\n");
    ut_stub_write(err, "exit 2\n");
    ut_stub_write(hang, "sleep 30\n");

    ut_reset();
    TEST_ASSERT_TRUE(socks5_hevtun_init(&a, "a", &addr));
    TEST_ASSERT_TRUE(socks5_hevtun_notify_cb_set(&a, ut_notify_fn));
    TEST_ASSERT_TRUE(socks5_hevtun_port_set(&a, 1081));
    snprintf(a.ht_conf_file, sizeof(a.ht_conf_file), "/x/socks5-tun-1.yaml");
    a.ht_status = OSN_SOCKS5_CLIENT_STATUS_PENDING; /* As if the process were running */

    /* Success: active. The script gets just the config file */
    ut_probe(&a, ok);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_ACTIVE, a.ht_status);
    TEST_ASSERT_EQUAL_INT(1, ut_notify_count);
    ut_file_read(args_file, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("/x/socks5-tun-1.yaml\n", buf);

    /* Failures: the status changes only on the third in a row */
    for (i = 1; i <= 3; i++)
    {
        ut_probe(&a, fail);
        TEST_ASSERT_EQUAL_INT(i, a.ht_probe_fails);
        TEST_ASSERT_EQUAL_INT(i < 3 ? OSN_SOCKS5_CLIENT_STATUS_ACTIVE : OSN_SOCKS5_CLIENT_STATUS_FAILED, a.ht_status);
    }
    TEST_ASSERT_EQUAL_STRING("no reply", a.ht_probe_msg);
    TEST_ASSERT_EQUAL_INT(2, ut_notify_count);

    /* A probe that could not run says nothing */
    ut_probe(&a, err);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_FAILED, a.ht_status);
    TEST_ASSERT_EQUAL_INT(3, a.ht_probe_fails);
    TEST_ASSERT_EQUAL_INT(2, ut_notify_count);

    /* One success recovers */
    ut_probe(&a, ok);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_ACTIVE, a.ht_status);
    TEST_ASSERT_EQUAL_INT(0, a.ht_probe_fails);
    TEST_ASSERT_EQUAL_INT(3, ut_notify_count);

    /* A probe still running at the next start is killed and counts as failed */
    socks5_hevtun_probe_script = hang;
    TEST_ASSERT_TRUE(socks5_hevtun_probe_start(&a));
    TEST_ASSERT_TRUE(a.ht_probe.esa_running);
    TEST_ASSERT_TRUE(socks5_hevtun_probe_start(&a));
    TEST_ASSERT_EQUAL_INT(1, a.ht_probe_fails);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_ACTIVE, a.ht_status);
    TEST_ASSERT_TRUE(a.ht_probe.esa_running);

    /* fini kills the probe in progress without a result for it */
    TEST_ASSERT_TRUE(socks5_hevtun_fini(&a));
    TEST_ASSERT_FALSE(a.ht_probe.esa_running);
    TEST_ASSERT_EQUAL_INT(1, a.ht_probe_fails);
    TEST_ASSERT_EQUAL_INT(4, ut_notify_count);
    TEST_ASSERT_EQUAL_INT(OSN_SOCKS5_CLIENT_STATUS_STOPPED, ut_last.status);

    unlink(ok);
    unlink(fail);
    unlink(err);
    unlink(hang);
    unlink(args_file);
    rmdir(dir);
}

static void run_test_socks5_hevtun(void)
{
    RUN_TEST(test_init_defaults_and_validation);
    RUN_TEST(test_setters);
    RUN_TEST(test_seq_num_assign);
    RUN_TEST(test_config_write);
    RUN_TEST(test_apply_notify);
    RUN_TEST(test_probe);

    fflush(stderr);
    fflush(stdout);
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    ut_init(test_name, NULL, NULL);

    ut_setUp_tearDown(test_name, NULL, NULL);

    run_test_socks5_hevtun();

    return ut_fini();
}
