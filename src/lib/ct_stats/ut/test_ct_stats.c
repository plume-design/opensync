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

#include <errno.h>
#include <ev.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libmnl/libmnl.h>
#include <arpa/inet.h>

#include "ct_stats.h"
#include "os_types.h"
#include "target.h"
#include "unity.h"
#include "log.h"
#include "fcm_filter.h"
#include "fcm.h"
#include "neigh_table.h"
#include "memutil.h"
#include "network_metadata_report.h"
#include "unit_test_utils.h"
#include "data_report_tags.h"
#include "data_report_tags_internals.h"
#include "network_metadata_utils.h"
#include "fsm_ipc.h"

struct mnl_buf
{
    uint32_t portid;
    uint32_t seq;
	size_t len;
	uint8_t data[4096];
};

struct conntrack_tuple {
  uint32_t src_ip;
  uint16_t src_port;
  uint32_t dst_ip;
  uint16_t dst_port;
};

struct conntrack {
  struct conntrack_tuple original;
  struct conntrack_tuple reply;
  uint32_t status;
  uint32_t use;
  uint32_t id;
};

#include "mnl_dump_2.c"
#include "mnl_dump_2_zones.c"
#include "mnl_dump_10.c"
#include "mnl_dump_10_zones.c"

extern ds_tree_t flow_tracker_list;
const char *test_name = "fcm_ct_stats_tests";


char *g_node_id = "4C718002B3";
char *g_loc_id = "59efd33d2c93832025330a3e";
char *g_mqtt_topic = "dev-test/ct_stats/4C718002B3/59efd33d2c93832025330a3e";
int g_portid = 18404;
int g_seq = 1581959512;


char *
test_get_other_config_0(fcm_collect_plugin_t *plugin, char *key)
{
    if (!strcmp(key, "name")) return "ct_stats_0";

    return NULL;
}

char *g_max_flows_per_window = NULL;

char *
test_get_other_config_1(fcm_collect_plugin_t *plugin, char *key)
{
    if (!strcmp(key, "name")) return "ct_stats_1";
    if (!strcmp(key, "active")) return "true";
    if (!strcmp(key, "max_flows_per_window")) return g_max_flows_per_window;

    return NULL;
}

char *
test_get_other_config_2(fcm_collect_plugin_t *plugin, char *key)
{
    if (!strcmp(key, "name")) return "ct_stats_2";

    return NULL;
}

char *
test_get_mqtt_hdr_node_id(void)
{
    return g_node_id;
}

char *
test_get_mqtt_hdr_loc_id(void)
{
    return g_loc_id;
}

bool
test_send_report(struct net_md_aggregator *aggr, char *mqtt_topic)
{
#ifndef ARCH_X86
    bool ret;

    /* Send the report */
    ret = net_md_send_report(aggr, mqtt_topic);
    TEST_ASSERT_TRUE(ret);
    return ret;
#else
    struct packed_buffer *pb;
    pb = serialize_flow_report(aggr->report);

    /* Free the serialized container */
    free_packed_buffer(pb);
    FREE(pb);
    net_md_reset_aggregator(aggr);

    return true;
#endif
}

fcm_collect_plugin_t g_collector_tbl[3] =
{
    {
        .get_other_config = test_get_other_config_0,
    },
    {
        .get_other_config = test_get_other_config_1,
    },
    {
        .get_other_config = test_get_other_config_2,
    },
};

void
ct_stats_setUp(void)
{
    struct net_md_aggregator *aggr;
    struct ev_loop *loop = EV_DEFAULT;
    flow_stats_t *ct_stats;
    flow_stats_mgr_t *mgr;
    size_t num_c;
    size_t i;
    int rc;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    neigh_table_init();

    if (nf_ct_init(loop, NULL) < 0)
    {
        LOGE("Eror initializing conntrack");
        return;
    }

    num_c = sizeof(g_collector_tbl) / sizeof(g_collector_tbl[0]);
    for (i = 0; i < num_c; i++)
    {
        g_collector_tbl[i].mqtt_topic = g_mqtt_topic;
        g_collector_tbl[i].loop = EV_DEFAULT;
        g_collector_tbl[i].get_mqtt_hdr_node_id = test_get_mqtt_hdr_node_id;
        g_collector_tbl[i].get_mqtt_hdr_loc_id = test_get_mqtt_hdr_loc_id;

        rc = ct_stats_plugin_init(&g_collector_tbl[i]);
        if ((int)i < mgr->max_sessions) TEST_ASSERT_EQUAL_INT(0, rc);
        else TEST_ASSERT_EQUAL_INT(-1, rc);
    }

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    aggr = ct_stats->aggr;
    TEST_ASSERT_NOT_NULL(aggr);
    aggr->send_report = test_send_report;
}


void
ct_stats_tearDown(void)
{
    size_t num_c;
    size_t i;

    num_c = sizeof(g_collector_tbl) / sizeof(g_collector_tbl[0]);
    for (i = 0; i < num_c; i++)
    {
        ct_stats_plugin_exit(&g_collector_tbl[i]);
    }
    neigh_table_cleanup();
    nf_ct_exit();
}

void
test_collect(void)
{
    flow_stats_t *ct_stats;

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);
    ct_stats_collect_cb(ct_stats->collector);
}

void
test_process_v4(void)
{
    struct net_md_aggregator *aggr;
    fcm_collect_plugin_t *collector;
    flow_stats_t *ct_stats;
    struct mnl_buf *p_mnl;
    flow_stats_mgr_t *mgr;
    uint32_t portid;
    uint32_t seq;
    bool loop;
    int idx;
    int ret;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);
    aggr = ct_stats->aggr;
    loop = true;
    idx = 0;
    while (loop)
    {
        p_mnl = &g_mnl_buf_ipv4[idx];
        portid = g_portid;
        if (p_mnl->portid != 0) portid = p_mnl->portid;
        seq = g_seq;
        if (p_mnl->seq != 0) seq = p_mnl->seq;
        ret = mnl_cb_run(p_mnl->data, p_mnl->len, seq, portid,
                         nf_process_ct_cb, aggr);
        if (ret == -1)
        {
            ret = errno;
            LOGE("%s: mnl_cb_run failed: %s", __func__, strerror(ret));
            loop = false;
        }
        else if (ret <= MNL_CB_STOP) loop = false;
        idx++;
    }

    collector->send_report(collector);
}


void
test_process_v6(void)
{
    fcm_collect_plugin_t *collector;
    struct net_md_aggregator *aggr;
    flow_stats_t *ct_stats;
    flow_stats_mgr_t *mgr;
    struct mnl_buf *p_mnl;
    bool loop;
    int idx;
    int ret;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);
    aggr = ct_stats->aggr;
    loop = true;
    idx = 0;
    while (loop)
    {
        p_mnl = &g_mnl_buf_ipv6[idx];
        ret = mnl_cb_run(p_mnl->data, p_mnl->len, g_seq, g_portid,
                         nf_process_ct_cb, aggr);
        if (ret == -1)
        {
            ret = errno;
            LOGE("%s: mnl_cb_run failed: %s", __func__, strerror(ret));
            loop = false;
        }
        else if (ret <= MNL_CB_STOP) loop = false;
        idx++;
    }

    collector->send_report(collector);
}

void
test_process_v4_zones(void)
{
    fcm_collect_plugin_t *collector;
    struct net_md_aggregator *aggr;
    flow_stats_t *ct_stats;
    struct mnl_buf *p_mnl;
    flow_stats_mgr_t *mgr;
    uint32_t portid;
    uint32_t seq;
    bool loop;
    int idx;
    int ret;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);
    ct_stats->ct_zone = USHRT_MAX;
    aggr = ct_stats->aggr;
    loop = true;
    idx = 0;
    while (loop)
    {
        p_mnl = &g_mnl_buf_zones_ipv4[idx];
        portid = g_portid;
        if (p_mnl->portid != 0) portid = p_mnl->portid;
        seq = g_seq;
        if (p_mnl->seq != 0) seq = p_mnl->seq;
        ret = mnl_cb_run(p_mnl->data, p_mnl->len, seq, portid,
                         nf_process_ct_cb, aggr);
        if (ret == -1)
        {
            ret = errno;
            LOGE("%s: mnl_cb_run failed: %s", __func__, strerror(ret));
            loop = false;
        }
        else if (ret <= MNL_CB_STOP) loop = false;
        idx++;
    }

    collector->send_report(collector);
}


void
test_process_v6_zones(void)
{
    fcm_collect_plugin_t *collector;
    struct net_md_aggregator *aggr;
    flow_stats_t *ct_stats;
    flow_stats_mgr_t *mgr;
    struct mnl_buf *p_mnl;
    uint32_t portid;
    uint32_t seq;
    bool loop;
    int idx;
    int ret;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);
    ct_stats->ct_zone = USHRT_MAX;
    aggr = ct_stats->aggr;
    loop = true;
    idx = 0;
    while (loop)
    {
        p_mnl = &g_mnl_buf_zones_ipv6[idx];
        portid = g_portid;
        if (p_mnl->portid != 0) portid = p_mnl->portid;
        seq = g_seq;
        if (p_mnl->seq != 0) seq = p_mnl->seq;

        ret = mnl_cb_run(p_mnl->data, p_mnl->len, seq, portid,
                         nf_process_ct_cb, aggr);
        if (ret == -1)
        {
            ret = errno;
            LOGE("%s: mnl_cb_run failed: %s", __func__, strerror(ret));
            loop = false;
        }
        else if (ret <= MNL_CB_STOP) loop = false;
        idx++;
    }

    collector->send_report(collector);
}



void
test_ct_stat_v4(void)
{
    struct net_md_aggregator *aggr;
    fcm_collect_plugin_t *collector;
    flow_stats_t *ct_stats;
    flow_stats_mgr_t *mgr;
    int ret;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);
    aggr = collector->aggr;
    ret = nf_ct_get_flow_entries(AF_INET, aggr);
    TEST_ASSERT_EQUAL_INT(ret, 0);

}


void
test_ct_stat_v6(void)
{
    fcm_collect_plugin_t *collector;
    struct net_md_aggregator *aggr;
    flow_stats_t *ct_stats;
    flow_stats_mgr_t *mgr;
    int ret;

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);
    aggr = collector->aggr;
    ret = nf_ct_get_flow_entries(AF_INET6, aggr);
    TEST_ASSERT_EQUAL_INT(ret, 0);

    collector->send_report(collector);
}

void
test_ct_stats_collect_filter_cb(void)
{
    uint8_t src_buf[sizeof(struct in6_addr)];
    uint8_t dst_buf[sizeof(struct in6_addr)];
    fcm_collect_plugin_t *collector;
    struct net_md_flow_key key;
    flow_stats_t *ct_stats;
    flow_stats_mgr_t *mgr;
    size_t len;
    size_t i;
    bool rc;
    int s;

    struct test_ip
    {
        char *src_ip;
        char *dst_ip;
        int ip_version;
        int af;
        bool expect;
    } test_ips[] =
    {
        {
            .src_ip = "192.168.40.2",
            .dst_ip = "1.2.3.4",
            .ip_version = 4,
            .af = AF_INET,
            .expect = true,
        },
        {
            .src_ip = "192.168.40.2",
            .dst_ip = "224.0.0.1",
            .ip_version = 4,
            .af = AF_INET,
            .expect = false,
        },
        {
            .src_ip = "192.168.40.2",
            .dst_ip = "255.255.1.1",
            .ip_version = 4,
            .af = AF_INET,
            .expect = false,
        },
        {
            .src_ip = "2601:646:8a00:9c4::6746:8e26",
            .dst_ip = "2a03:2880:f031:13:face:b00c:0:1823",
            .ip_version = 6,
            .af = AF_INET6,
            .expect = true,
        },
        {
            .src_ip = "2601:646:8a00:9c4::6746:8e26",
            .dst_ip = "fe80::225:90ff:fe87:175d",
            .ip_version = 6,
            .af = AF_INET6,
            .expect = false,
        },
        {
            .src_ip = "2601:646:8a00:9c4::6746:8e26",
            .dst_ip = "ff02::1",
            .ip_version = 6,
            .af = AF_INET6,
            .expect = false,
        }
    };

    mgr = ct_stats_get_mgr();
    TEST_ASSERT_NOT_NULL(mgr);

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);

    collector = ct_stats->collector;
    TEST_ASSERT_NOT_NULL(collector);

    memset(&key, 0, sizeof(key));
    len = sizeof(test_ips) / sizeof(test_ips[0]);
    for (i = 0; i < len; i++)
    {
        struct test_ip *t_ip;

        LOGT("%s: t_ip index %zu", __func__, i);
        t_ip = &test_ips[i];

        /* Set key */
        key.ip_version = t_ip->ip_version;

        s = inet_pton(t_ip->af, t_ip->src_ip, src_buf);
        TEST_ASSERT_GREATER_OR_EQUAL(1, s);
        key.src_ip = src_buf;

        s = inet_pton(t_ip->af, t_ip->dst_ip, dst_buf);
        TEST_ASSERT_GREATER_OR_EQUAL(1, s);
        key.dst_ip = dst_buf;

        rc = ct_stats_collect_filter_cb(NULL, &key, "foo");
        TEST_ASSERT_EQUAL(t_ip->expect, rc);
    }
}


/* A device with one data report tag, seeded straight into the cache */
static char *ct_drt_features[] = { "ut_drt_feature" };
static struct drt_device_entry ct_drt_device;

static void
ct_drt_add_device(os_macaddr_t *mac)
{
    struct data_report_tags_mgr *mgr;

    data_report_tags_init_manager();
    mgr = data_report_tags_get_mgr();

    memset(&ct_drt_device, 0, sizeof(ct_drt_device));
    ct_drt_device.mac = *mac;
    ct_drt_device.features_set.array = ct_drt_features;
    ct_drt_device.features_set.nelems = 1;
    ds_tree_insert(&mgr->device_cache, &ct_drt_device, &ct_drt_device.mac);
}


static void
ct_drt_del_device(void)
{
    struct data_report_tags_mgr *mgr;

    mgr = data_report_tags_get_mgr();
    ds_tree_remove(&mgr->device_cache, &ct_drt_device);
}


/**
 * @brief the data report tags of a flow are rebuilt for every report
 *        window without leaking the ones of the previous window
 */
void
test_data_report_tags_no_leak(void)
{
    os_macaddr_t smac = { { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 } };
    uint8_t sip[4] = { 192, 168, 40, 2 };
    uint8_t dip[4] = { 192, 168, 40, 3 };
    struct flow_counters counters = { .packets_count = 1, .bytes_count = 100 };
    struct net_md_stats_accumulator *acc;
    struct net_md_aggregator *aggr;
    struct net_md_flow_key key;
    struct flow_key *fkey;
    size_t before;
    size_t after;
    char msg[128];
    flow_stats_t *ct_stats;
    int i;


    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);
    aggr = ct_stats->aggr;
    TEST_ASSERT_NOT_NULL(aggr);
    TEST_ASSERT_NOT_NULL(aggr->on_acc_report);

    ct_drt_add_device(&smac);

    TEST_ASSERT_TRUE(net_md_activate_window(aggr));

    memset(&key, 0, sizeof(key));
    key.smac = &smac;
    key.ip_version = 4;
    key.src_ip = sip;
    key.dst_ip = dip;
    key.ipprotocol = IPPROTO_TCP;
    key.sport = htons(40000);
    key.dport = htons(443);
    TEST_ASSERT_TRUE(net_md_add_sample(aggr, &key, &counters));

    acc = net_md_lookup_acc(aggr, &key);
    TEST_ASSERT_NOT_NULL(acc);
    fkey = acc->fkey;
    TEST_ASSERT_NOT_NULL(fkey);

    /* First report window: the tags of the source device are attached */
    aggr->on_acc_report(aggr, acc);
    TEST_ASSERT_EQUAL_size_t(1, fkey->num_data_report);
    TEST_ASSERT_EQUAL_size_t(1, fkey->data_report[0]->data_report->nelems);
    TEST_ASSERT_EQUAL_STRING("ut_drt_feature",
                             fkey->data_report[0]->data_report->array[0]);

    /*
     * The setUp started fsm_ipc, whose ZMQ context runs background
     * threads that allocate on their own. ut_heap_in_use() covers all the
     * threads: stop them, so that only this thread allocates while the
     * heap is measured.
     */
    fsm_ipc_server_close();

    /*
     * Later report windows rebuild the same tags. Each window used to
     * leak the previous array, a few hundred bytes for this flow. Freed
     * chunks are reused for the new tags, so the heap must not grow. A
     * first batch warms up the allocator caches before measuring.
     */
    for (i = 0; i < 100; i++) aggr->on_acc_report(aggr, acc);
    before = ut_heap_in_use();
    for (i = 0; i < 100; i++) aggr->on_acc_report(aggr, acc);
    after = ut_heap_in_use();

    TEST_ASSERT_EQUAL_size_t(1, fkey->num_data_report);
    TEST_ASSERT_EQUAL_STRING("ut_drt_feature",
                             fkey->data_report[0]->data_report->array[0]);
    snprintf(msg, sizeof(msg),
             "data report tags leaked across report windows: heap grew by %ld bytes",
             (long)after - (long)before);
    TEST_ASSERT_TRUE_MESSAGE(after <= before, msg);

    /* The device has no tags anymore: the flow's tags are released */
    ct_drt_del_device();
    aggr->on_acc_report(aggr, acc);
    TEST_ASSERT_EQUAL_size_t(0, fkey->num_data_report);
    TEST_ASSERT_NULL(fkey->data_report);
}


/**
 * @brief a max_flows_per_window update is applied to the aggregator
 *        at the next report, without touching the ct_stats instance
 */
void
test_max_flows_per_window_update(void)
{
    char topic[sizeof(((flow_stats_t *)0)->mqtt_topic)];
    flow_stats_t *ct_stats;

    ct_stats = ct_stats_get_active_instance();
    TEST_ASSERT_NOT_NULL(ct_stats);
    TEST_ASSERT_NOT_NULL(ct_stats->aggr);
    TEST_ASSERT_EQUAL_size_t(0, ct_stats->aggr->max_reports);

    /* Fill an unused field of the instance to detect stray writes */
    memset(ct_stats->mqtt_topic, 'x', sizeof(ct_stats->mqtt_topic));
    memcpy(topic, ct_stats->mqtt_topic, sizeof(topic));

    g_max_flows_per_window = "7";
    ct_stats_report_cb(ct_stats->collector);
    g_max_flows_per_window = NULL;

    TEST_ASSERT_EQUAL_size_t(7, ct_stats->aggr->max_reports);
    TEST_ASSERT_EQUAL_MEMORY(topic, ct_stats->mqtt_topic, sizeof(topic));
}


int
main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    ut_init(test_name, NULL, NULL);

    ut_setUp_tearDown(test_name, ct_stats_setUp, ct_stats_tearDown);

    // RUN_TEST(test_process_v4);
    // RUN_TEST(test_process_v6);
    // RUN_TEST(test_process_v4_zones);
    // RUN_TEST(test_process_v6_zones);
#if !defined(__x86_64__)
    RUN_TEST(test_ct_stat_v4);
    RUN_TEST(test_ct_stat_v6);
#endif
    RUN_TEST(test_ct_stats_collect_filter_cb);
    RUN_TEST(test_data_report_tags_no_leak);
    RUN_TEST(test_max_flows_per_window_update);

    ct_stats_exit_mgr();

    return ut_fini();
}
