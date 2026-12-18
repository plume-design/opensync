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

#include <arpa/inet.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#include "avahi.h"
#include "log.h"
#include "osn_types.h"
#include "unit_test_utils.h"
#include "unity.h"

/* avahi.c internals, not exported in avahi.h */
extern bool avahi_browse_line_parse(avahi_t *self, const char *line);
extern void avahi_browse_output_handle(avahi_t *self, const char *line);
extern struct avahi_service *avahi_service_find(avahi_t *self, const char *name, int addr_family);

#define UT_IFNAME "br-ut"

static char *test_name = "OSN_AVAHI_TEST";

/* One browser instance shared by all tests, reset between them */
static avahi_t g_av;

/* Notifications received by ut_notify_fn() */
static int ut_resolved;
static int ut_removed;
static struct osn_mdns_discovered_service ut_last;

static void ut_notify_fn(enum osn_mdns_event event, const struct osn_mdns_discovered_service *svc)
{
    if (event == OSN_MDNS_RESOLVED)
    {
        ut_resolved++;
    }
    else
    {
        ut_removed++;
    }
    ut_last = *svc;
}

static const char *ut_txt_get(const struct osn_mdns_discovered_service *svc, const char *key)
{
    int i;

    for (i = 0; i < svc->ms_txt_len; i++)
    {
        if (strcmp(svc->ms_txt[i].key, key) == 0) return svc->ms_txt[i].value;
    }

    return NULL;
}

static void ut_reset(void)
{
    avahi_set_notify_fn(&g_av, NULL);
    avahi_services_flush(&g_av);
    avahi_set_addr_family(&g_av, AF_UNSPEC);
    avahi_set_txt_filter(&g_av, NULL, 0);
    ut_resolved = 0;
    ut_removed = 0;
}

void test_avahi_parse_add_resolve_remove(void)
{
    const struct avahi_service *svc;
    struct in_addr ip4;
    struct in6_addr ip6;

    ut_reset();

    /* '+' announces an unresolved service */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Fake\\032Phone;_backup._tcp;local"));
    svc = avahi_service_find(&g_av, "Fake Phone", AF_INET);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_FALSE(svc->as_resolved);
    TEST_ASSERT_EQUAL_STRING(UT_IFNAME, svc->as_svc.ms_interface);
    TEST_ASSERT_EQUAL_STRING("ut", svc->as_svc.ms_source);

    /* '=' resolves it: TXT entries may contain ';' and spaces, escaped quotes
     * (also right before the closing quote), boolean attributes, entries
     * without a key and duplicate keys */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(
            &g_av,
            "=;br-ut;IPv4;Fake\\032Phone;_backup._tcp;local;drevo-2.local;192.168.40.43;1080;"
            "\"priority=10\" \"tail=a\\\" \" \"backupMode=socks5\" \"note=a;b c\" \"flag\" \"q=say \\\"hi\\\"\" "
            "\"=novalue\" \"priority=20\""));
    svc = avahi_service_find(&g_av, "Fake Phone", AF_INET);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_TRUE(svc->as_resolved);
    TEST_ASSERT_EQUAL_STRING("drevo-2.local", svc->as_svc.ms_hostname);
    TEST_ASSERT_EQUAL_INT(AF_INET, svc->as_svc.ms_address.addr_type);
    inet_pton(AF_INET, "192.168.40.43", &ip4);
    TEST_ASSERT_EQUAL_MEMORY(&ip4, &svc->as_svc.ms_address.addr.ip4.ia_addr, sizeof(ip4));
    TEST_ASSERT_EQUAL_STRING("192.168.40.43", FMT_osn_ipany_addr(svc->as_svc.ms_address));
    TEST_ASSERT_EQUAL_INT(1080, svc->as_svc.ms_port);
    TEST_ASSERT_EQUAL_INT(6, svc->as_svc.ms_txt_len);
    TEST_ASSERT_EQUAL_STRING("10", ut_txt_get(&svc->as_svc, "priority"));
    TEST_ASSERT_EQUAL_STRING("a\" ", ut_txt_get(&svc->as_svc, "tail"));
    TEST_ASSERT_EQUAL_STRING("socks5", ut_txt_get(&svc->as_svc, "backupMode"));
    TEST_ASSERT_EQUAL_STRING("a;b c", ut_txt_get(&svc->as_svc, "note"));
    TEST_ASSERT_EQUAL_STRING("", ut_txt_get(&svc->as_svc, "flag"));
    TEST_ASSERT_EQUAL_STRING("say \"hi\"", ut_txt_get(&svc->as_svc, "q"));

    /* The IPv6 record of the same service is a separate entry */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv6;Fake\\032Phone;_backup._tcp;local"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(
            &g_av,
            "=;br-ut;IPv6;Fake\\032Phone;_backup._tcp;local;drevo-2.local;2a01:261:21f:2650:5bb4:d826:ee8b:57a;1080;"
            "\"priority=10\""));
    svc = avahi_service_find(&g_av, "Fake Phone", AF_INET6);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_TRUE(svc->as_resolved);
    TEST_ASSERT_EQUAL_INT(AF_INET6, svc->as_svc.ms_address.addr_type);
    inet_pton(AF_INET6, "2a01:261:21f:2650:5bb4:d826:ee8b:57a", &ip6);
    TEST_ASSERT_EQUAL_MEMORY(&ip6, &svc->as_svc.ms_address.addr.ip6.ia6_addr, sizeof(ip6));
    TEST_ASSERT_EQUAL_INT(1, svc->as_svc.ms_txt_len);

    /* '-' removes only the matching address family */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "-;br-ut;IPv4;Fake\\032Phone;_backup._tcp;local"));
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "Fake Phone", AF_INET));
    TEST_ASSERT_NOT_NULL(avahi_service_find(&g_av, "Fake Phone", AF_INET6));

    /* Removing an unknown service is not an error */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "-;br-ut;IPv4;Nobody;_backup._tcp;local"));
}

void test_avahi_parse_name_unescape(void)
{
    ut_reset();

    /* Apostrophe and space as decimal escapes, escaped dot and backslash, UTF-8 bytes */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(
            &g_av,
            "+;br-ut;IPv4;Andrej\\039s\\032iPhone\\.\\\\v2\\195\\169;_backup._tcp;local"));
    TEST_ASSERT_NOT_NULL(avahi_service_find(&g_av, "Andrej's iPhone.\\v2\xc3\xa9", AF_INET));

    /* Malformed escapes are rejected */
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Bad\\03;_backup._tcp;local"));
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Bad\\999;_backup._tcp;local"));
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Bad\\;_backup._tcp;local"));
}

void test_avahi_parse_filters(void)
{
    const struct avahi_service *svc;
    const char *filter[] = {"Priority", "udpRelay"};

    ut_reset();

    /* Another interface: ignored, not an error */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;eth0;IPv4;Other;_backup._tcp;local"));
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "Other", AF_INET));

    /* Address family restriction */
    TEST_ASSERT_TRUE(avahi_set_addr_family(&g_av, AF_INET));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv6;Six;_backup._tcp;local"));
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "Six", AF_INET6));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Four;_backup._tcp;local"));
    TEST_ASSERT_NOT_NULL(avahi_service_find(&g_av, "Four", AF_INET));
    TEST_ASSERT_TRUE(avahi_set_addr_family(&g_av, AF_UNSPEC));

    /* The TXT filter keeps only the listed keys, case-insensitively */
    TEST_ASSERT_TRUE(avahi_set_txt_filter(&g_av, filter, 2));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(
            &g_av,
            "=;br-ut;IPv4;Four;_backup._tcp;local;h.local;10.0.0.4;1;"
            "\"backupMode=socks5\" \"priority=20\" \"udpRelay=udp\" \"password=x\""));
    svc = avahi_service_find(&g_av, "Four", AF_INET);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_EQUAL_INT(2, svc->as_svc.ms_txt_len);
    TEST_ASSERT_EQUAL_STRING("20", ut_txt_get(&svc->as_svc, "priority"));
    TEST_ASSERT_EQUAL_STRING("udp", ut_txt_get(&svc->as_svc, "udpRelay"));
    TEST_ASSERT_NULL(ut_txt_get(&svc->as_svc, "password"));

    /* A service with none of the filtered keys is kept with an empty TXT map,
     * and a resolve without a prior announcement is accepted */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(
            &g_av,
            "=;br-ut;IPv4;Five;_backup._tcp;local;h.local;10.0.0.5;2;\"backupMode=socks5\""));
    svc = avahi_service_find(&g_av, "Five", AF_INET);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_TRUE(svc->as_resolved);
    TEST_ASSERT_EQUAL_INT(0, svc->as_svc.ms_txt_len);
}

void test_avahi_parse_malformed(void)
{
    const struct avahi_service *svc;

    ut_reset();

    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Svc;_backup._tcp;local"));

    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "x;br-ut;IPv4;Svc;_backup._tcp;local"));
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "garbage"));
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "+;br-ut;IPvX;Svc;_backup._tcp;local"));
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;Svc;_backup._tcp;local;extra"));
    TEST_ASSERT_FALSE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;10.0.0.1"));
    TEST_ASSERT_FALSE(
            avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;10.0.0.1;70000;\"a=1\""));
    TEST_ASSERT_FALSE(
            avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;10.0.0.1;8x;\"a=1\""));
    TEST_ASSERT_FALSE(
            avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;not-an-ip;80;\"a=1\""));
    TEST_ASSERT_FALSE(
            avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;10.0.0.1;80;\"unterminated"));
    TEST_ASSERT_FALSE(
            avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;10.0.0.1;80;noquotes"));

    /* Failed resolves leave the entry unresolved */
    svc = avahi_service_find(&g_av, "Svc", AF_INET);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_FALSE(svc->as_resolved);

    /* An empty TXT record is valid */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;h.local;10.0.0.1;80;"));
    TEST_ASSERT_TRUE(svc->as_resolved);
    TEST_ASSERT_EQUAL_INT(80, svc->as_svc.ms_port);
    TEST_ASSERT_EQUAL_INT(0, svc->as_svc.ms_txt_len);
}

/* A malformed update of a resolved service keeps its previous data */
void test_avahi_parse_resolve_update_rejected(void)
{
    const struct avahi_service *svc;

    ut_reset();

    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;a.local;10.0.0.1;80;\"k=v\""));
    TEST_ASSERT_FALSE(
            avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;Svc;_backup._tcp;local;b.local;10.0.0.2;81;\"unterminated"));

    svc = avahi_service_find(&g_av, "Svc", AF_INET);
    TEST_ASSERT_NOT_NULL(svc);
    TEST_ASSERT_TRUE(svc->as_resolved);
    TEST_ASSERT_EQUAL_STRING("a.local", svc->as_svc.ms_hostname);
    TEST_ASSERT_EQUAL_STRING("10.0.0.1", FMT_osn_ipany_addr(svc->as_svc.ms_address));
    TEST_ASSERT_EQUAL_INT(80, svc->as_svc.ms_port);
    TEST_ASSERT_EQUAL_INT(1, svc->as_svc.ms_txt_len);
    TEST_ASSERT_EQUAL_STRING("v", ut_txt_get(&svc->as_svc, "k"));
}

/* A rejected TXT filter keeps the current one */
void test_avahi_set_txt_filter_too_long(void)
{
    const char *filter[] = {"k"};
    const char *bad[] = {"a", "a-txt-key-way-too-long-to-fit-into-the-osn-mdns-txt-key-buffer-xx"};

    ut_reset();

    TEST_ASSERT_TRUE(avahi_set_txt_filter(&g_av, filter, 1));
    TEST_ASSERT_FALSE(avahi_set_txt_filter(&g_av, bad, 2));
    TEST_ASSERT_EQUAL_INT(1, g_av.av_txt_filter_len);
    TEST_ASSERT_EQUAL_STRING("k", g_av.av_txt_filter[0]);
}

void test_avahi_services_flush(void)
{
    ut_reset();

    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;A;_backup._tcp;local"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv6;A;_backup._tcp;local"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;B;_backup._tcp;local"));
    TEST_ASSERT_FALSE(ds_tree_is_empty(&g_av.av_services));

    avahi_services_flush(&g_av);
    TEST_ASSERT_TRUE(ds_tree_is_empty(&g_av.av_services));
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "A", AF_INET));
}

/* A rejected interface name keeps the current one */
void test_avahi_set_interface_too_long(void)
{
    char name[sizeof(g_av.av_interface) + 1];

    memset(name, 'x', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';

    TEST_ASSERT_FALSE(avahi_set_interface(&g_av, name));
    TEST_ASSERT_EQUAL_STRING(UT_IFNAME, g_av.av_interface);

    /* The longest name that fits is accepted */
    name[sizeof(g_av.av_interface) - 1] = '\0';
    TEST_ASSERT_TRUE(avahi_set_interface(&g_av, name));
    TEST_ASSERT_EQUAL_STRING(name, g_av.av_interface);

    TEST_ASSERT_TRUE(avahi_set_interface(&g_av, UT_IFNAME));
}

/* Config file delimiters are rejected, keeping the current interface */
void test_avahi_set_interface_delimiters(void)
{
    TEST_ASSERT_FALSE(avahi_set_interface(&g_av, "br-home\n[server]"));
    TEST_ASSERT_FALSE(avahi_set_interface(&g_av, "br-home\r"));
    TEST_ASSERT_FALSE(avahi_set_interface(&g_av, "br-home,eth0"));
    TEST_ASSERT_EQUAL_STRING(UT_IFNAME, g_av.av_interface);
}

/* Fill a full-buffer chunk, as execsh delivers a line too long for av_browse_buf */
static const char *ut_chunk(const char *prefix)
{
    static char chunk[AVAHI_BROWSE_LINE_MAX];

    memset(chunk, 'x', sizeof(chunk) - 1);
    chunk[sizeof(chunk) - 1] = '\0';
    memcpy(chunk, prefix, strlen(prefix));

    return chunk;
}

/* A line too long for the line buffer is dropped whole, its chunks are not parsed as lines */
void test_avahi_long_line_dropped(void)
{
    ut_reset();

    /* The last chunk of the long line looks like a valid line */
    avahi_browse_output_handle(&g_av, ut_chunk("=;br-ut;IPv4;Long;_backup._tcp;local;l.local;10.0.0.9;80;\"a="));
    avahi_browse_output_handle(&g_av, ut_chunk(""));
    avahi_browse_output_handle(&g_av, "+;br-ut;IPv4;Forged;_backup._tcp;local");
    avahi_browse_output_handle(&g_av, "+;br-ut;IPv4;Next;_backup._tcp;local");
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "Long", AF_INET));
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "Forged", AF_INET));
    TEST_ASSERT_NOT_NULL(avahi_service_find(&g_av, "Next", AF_INET));

    /* A long line that ends exactly at the buffer end is followed by an empty chunk */
    avahi_browse_output_handle(&g_av, ut_chunk("+;br-ut;IPv4;Long;_backup._tcp;local"));
    avahi_browse_output_handle(&g_av, "");
    avahi_browse_output_handle(&g_av, "+;br-ut;IPv4;After;_backup._tcp;local");
    TEST_ASSERT_NULL(avahi_service_find(&g_av, "Long", AF_INET));
    TEST_ASSERT_NOT_NULL(avahi_service_find(&g_av, "After", AF_INET));
}

/* On avahi-daemon restart all instances forget their services */
void test_avahi_services_flush_all(void)
{
    ut_reset();
    TEST_ASSERT_TRUE(avahi_set_notify_fn(&g_av, ut_notify_fn));

    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;A;_backup._tcp;local"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;A;_backup._tcp;local;a.local;10.0.0.1;80;"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;B;_backup._tcp;local"));

    avahi_services_flush_all();
    TEST_ASSERT_TRUE(ds_tree_is_empty(&g_av.av_services));
    TEST_ASSERT_EQUAL_INT(1, ut_removed);
    TEST_ASSERT_EQUAL_STRING("A", ut_last.ms_name);
}

void test_avahi_notify(void)
{
    ut_reset();
    TEST_ASSERT_TRUE(avahi_set_notify_fn(&g_av, ut_notify_fn));

    /* An announcement alone is not reported */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;A;_backup._tcp;local"));
    TEST_ASSERT_EQUAL_INT(0, ut_resolved);
    TEST_ASSERT_EQUAL_INT(0, ut_removed);

    /* A resolve is reported with the complete service */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;A;_backup._tcp;local;a.local;10.0.0.1;80;\"k=v\""));
    TEST_ASSERT_EQUAL_INT(1, ut_resolved);
    TEST_ASSERT_EQUAL_INT(0, ut_removed);
    TEST_ASSERT_EQUAL_STRING("A", ut_last.ms_name);
    TEST_ASSERT_EQUAL_STRING("ut", ut_last.ms_source);
    TEST_ASSERT_EQUAL_STRING(UT_IFNAME, ut_last.ms_interface);
    TEST_ASSERT_EQUAL_INT(AF_INET, ut_last.ms_addr_family);
    TEST_ASSERT_EQUAL_STRING("a.local", ut_last.ms_hostname);
    TEST_ASSERT_EQUAL_STRING("10.0.0.1", FMT_osn_ipany_addr(ut_last.ms_address));
    TEST_ASSERT_EQUAL_INT(80, ut_last.ms_port);
    TEST_ASSERT_EQUAL_INT(1, ut_last.ms_txt_len);
    TEST_ASSERT_EQUAL_STRING("v", ut_txt_get(&ut_last, "k"));
    TEST_ASSERT_NOT_EQUAL(0, ut_last.ms_last_seen);

    /* The removal of a resolved service is reported */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "-;br-ut;IPv4;A;_backup._tcp;local"));
    TEST_ASSERT_EQUAL_INT(1, ut_resolved);
    TEST_ASSERT_EQUAL_INT(1, ut_removed);
    TEST_ASSERT_EQUAL_STRING("A", ut_last.ms_name);
    TEST_ASSERT_EQUAL_INT(AF_INET, ut_last.ms_addr_family);

    /* The removal of a service that was never resolved is not reported */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;B;_backup._tcp;local"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "-;br-ut;IPv4;B;_backup._tcp;local"));
    TEST_ASSERT_EQUAL_INT(1, ut_resolved);
    TEST_ASSERT_EQUAL_INT(1, ut_removed);

    /* A flush reports only the resolved services as removed */
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;C;_backup._tcp;local;c.local;10.0.0.3;80;"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv6;C;_backup._tcp;local;c.local;fd00::3;80;"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;D;_backup._tcp;local"));
    TEST_ASSERT_EQUAL_INT(3, ut_resolved);
    avahi_services_flush(&g_av);
    TEST_ASSERT_EQUAL_INT(3, ut_resolved);
    TEST_ASSERT_EQUAL_INT(3, ut_removed);

    /* Nothing is reported once the callback is unset */
    TEST_ASSERT_TRUE(avahi_set_notify_fn(&g_av, NULL));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;E;_backup._tcp;local;e.local;10.0.0.5;80;"));
    avahi_services_flush(&g_av);
    TEST_ASSERT_EQUAL_INT(3, ut_resolved);
    TEST_ASSERT_EQUAL_INT(3, ut_removed);
}

/* A callback set after services were resolved gets them replayed */
void test_avahi_notify_late_registration(void)
{
    ut_reset();

    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "=;br-ut;IPv4;A;_backup._tcp;local;a.local;10.0.0.1;80;"));
    TEST_ASSERT_TRUE(avahi_browse_line_parse(&g_av, "+;br-ut;IPv4;B;_backup._tcp;local"));

    /* Only the resolved service is replayed */
    TEST_ASSERT_TRUE(avahi_set_notify_fn(&g_av, ut_notify_fn));
    TEST_ASSERT_EQUAL_INT(1, ut_resolved);
    TEST_ASSERT_EQUAL_STRING("A", ut_last.ms_name);
    TEST_ASSERT_EQUAL_STRING("a.local", ut_last.ms_hostname);

    /* Setting the same callback again does not replay */
    TEST_ASSERT_TRUE(avahi_set_notify_fn(&g_av, ut_notify_fn));
    TEST_ASSERT_EQUAL_INT(1, ut_resolved);

    /* The removal matches the replayed resolve */
    avahi_services_flush(&g_av);
    TEST_ASSERT_EQUAL_INT(1, ut_resolved);
    TEST_ASSERT_EQUAL_INT(1, ut_removed);
    TEST_ASSERT_EQUAL_STRING("A", ut_last.ms_name);
}

static void run_test_avahi(void)
{
    RUN_TEST(test_avahi_parse_add_resolve_remove);
    RUN_TEST(test_avahi_parse_name_unescape);
    RUN_TEST(test_avahi_parse_filters);
    RUN_TEST(test_avahi_parse_malformed);
    RUN_TEST(test_avahi_parse_resolve_update_rejected);
    RUN_TEST(test_avahi_set_txt_filter_too_long);
    RUN_TEST(test_avahi_services_flush);
    RUN_TEST(test_avahi_services_flush_all);
    RUN_TEST(test_avahi_set_interface_too_long);
    RUN_TEST(test_avahi_set_interface_delimiters);
    RUN_TEST(test_avahi_long_line_dropped);
    RUN_TEST(test_avahi_notify);
    RUN_TEST(test_avahi_notify_late_registration);

    fflush(stderr);
    fflush(stdout);
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    ut_init(test_name, NULL, NULL);

    ut_setUp_tearDown(test_name, NULL, NULL);

    if (!avahi_init(&g_av, "ut") || !avahi_set_interface(&g_av, UT_IFNAME))
    {
        fprintf(stderr, "Error initializing the avahi test instance\n");
        return 1;
    }

    run_test_avahi();

    return ut_fini();
}
