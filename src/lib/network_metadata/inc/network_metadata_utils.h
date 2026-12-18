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

#ifndef NETWORK_METADATA_UTILS_H_INCLUDED
#define NETWORK_METADATA_UTILS_H_INCLUDED

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include "ds_tree.h"
#include "os_types.h"

#include "network_metadata.h"
#include "network_metadata_report.h"

#define MD_MAX_STRLEN (256)
#define UPLINK_INTERFACE (10)

enum acc_state
{
    ACC_STATE_INIT = 0,           /* Not accessed yet */
    ACC_STATE_WINDOW_ACTIVE = 1,  /* Updated in the current observation window */
    ACC_STATE_WINDOW_RESET = 2,   /* Resetted for the current window */
};


/**
 * @brief representation of a ethertype tagged flow and counters
 */
struct net_md_flow
{
    struct net_md_stats_accumulator *tuple_stats;
    ds_tree_node_t flow_node;
};


/**
 * @brief Representation of a pair of communicating devices
 */
struct net_md_eth_pair
{
    struct net_md_stats_accumulator *mac_stats;
    ds_tree_t ethertype_flows;
    ds_tree_t five_tuple_flows;
    ds_tree_node_t eth_pair_node;
};

struct net_md_aggregator;

/**
 * @brief helper function: string to os_macaddr_t
 *
 * @param strmac: ethernet mac in string representation
 * @return a os_macaddr_t pointer
 */
os_macaddr_t *str2os_mac(char *strmac);

/**
 * @brief helper function: string to os_macaddr_t
 * @param strmac: ethernet mac in string representation
 * @param mac: pre allocated variable to receive the MAC address
 * @return true is success
 */
bool str2os_mac_ref(char *strmac, os_macaddr_t *mac);

struct net_md_flow_key * set_net_md_flow_key(struct net_md_flow_key *lkey);
void free_net_md_flow_key(struct net_md_flow_key *lkey);
void free_flow_report(struct flow_report *report);
void free_report_window(struct flow_window *window);
void free_window_stats(struct flow_stats *stats);
void free_flow_counters(struct flow_counters *counters);
void free_flow_counters(struct flow_counters *counters);
void free_flow_key(struct flow_key *key);
void free_flow_key_vdr_data(struct flow_key *key);
int net_md_copy_flow_key_vdr_data(struct flow_key *dst_fkey, struct flow_key *src_fkey);
void free_flow_key_data_reports(struct flow_key *key);
void free_node_info(struct node_info *node);
struct net_md_stats_accumulator *
net_md_treelookup_acc(struct net_md_eth_pair *pair,
		      struct net_md_flow_key *key);
struct net_md_stats_accumulator *
net_md_lookup_acc(struct net_md_aggregator *aggr,
		  struct net_md_flow_key *key);
struct net_md_stats_accumulator *
net_md_lookup_reverse_acc(struct net_md_aggregator *aggr,
			  struct net_md_stats_accumulator *acc);
void net_md_free_flow(struct net_md_flow *flow);
void net_md_free_eth_pair(struct net_md_eth_pair *pair);
int net_md_eth_cmp(const void *a, const void *b);
int net_md_5tuple_cmp(const void *a, const void *b);
char * net_md_set_str(char *in_str);
os_ufid_t *net_md_set_ufid(os_ufid_t *in_ufid);
os_macaddr_t * net_md_set_os_macaddr(os_macaddr_t *in_mac);
bool net_md_set_ip(uint8_t ipv, uint8_t *ip, uint8_t **ip_tgt);
struct node_info * net_md_set_node_info(struct node_info *info);
struct flow_key * net_md_set_flow_key(struct net_md_flow_key *key);
void net_md_free_acc(struct net_md_stats_accumulator *acc);
void net_md_free_flow_tree(ds_tree_t *tree);
struct net_md_stats_accumulator * net_md_set_acc(struct net_md_aggregator *aggr,
                                                 struct net_md_flow_key *key);
struct net_md_eth_pair * net_md_set_eth_pair(struct net_md_aggregator *aggr,
                                             struct net_md_flow_key *key);
struct net_md_eth_pair * net_md_lookup_eth_pair(struct net_md_aggregator *aggr,
                                                struct net_md_flow_key *key);
bool is_eth_only(struct net_md_flow_key *key);
bool has_eth_info(struct net_md_flow_key *key);
struct net_md_stats_accumulator *
net_md_lookup_acc_from_pair(struct net_md_aggregator *aggr,
                            struct net_md_eth_pair *pair,
                            struct net_md_flow_key *key);
struct net_md_stats_accumulator *
net_md_lookup_eth_acc(struct net_md_aggregator *aggr,
                      struct net_md_flow_key *key);
struct net_md_stats_accumulator *
net_md_lookup_5tuple_acc(struct net_md_aggregator *aggr,
                         struct net_md_flow_key *key);
struct flow_window * net_md_active_window(struct net_md_aggregator *aggr);
void net_md_set_counters(struct net_md_aggregator *aggr,
                         struct net_md_stats_accumulator *acc,
                         struct flow_counters *counters);
void net_md_report_accs(struct net_md_aggregator *aggr);
size_t net_md_count_active_accs(struct net_md_aggregator *aggr);


/**
 * @brief Traffic Class aggregation bucket
 *
 * Aggregates flow statistics by (traffic_class, direction, originator) tuple.
 * Also stores flow_marker from the most recent flow added to the bucket.
 * Stored in a ds_tree for O(log n) lookup and insertion.
 * Vendor and vendor_key are extracted from fkey->vdr_data during bucket creation.
 */
struct tc_aggregated_bucket
{
    char *traffic_class;
    char *vendor;
    char *vendor_key;
    uint8_t direction;
    uint8_t originator;
    uint8_t flow_marker;
    uint64_t total_bytes;
    uint64_t total_pkts;
    uint64_t flow_count;
    ds_tree_node_t bucket_node;
};

/**
 * @brief Reports aggregated statistics to the current window
 *
 * Iterates through aggregation buckets and reports non-empty buckets
 * to the active flow window. Applies report_filter callback if configured.
 * 
 * @param aggr the aggregator
 */
void net_md_report_aggregate_stats(struct net_md_aggregator *aggr);

void net_md_free_flow_report(struct flow_report *report);
void net_md_reset_aggregator(struct net_md_aggregator *aggr);

void
net_md_populate_acc(struct net_md_aggregator *aggr,
                    struct net_md_flow_key *key,
                    struct net_md_stats_accumulator *acc);

/**
 * @brief: translates protobuf key structure in a net_md_flow_key
 *
 * @param aggr the aggregator the ky will check against
 * @param in_key the reader friendly key2net
 * @return a pointer to a net_md_flow_key
 */
struct net_md_flow_key *
pbkey2net_md_key(struct net_md_aggregator *aggr, Traffic__FlowKey *pb_key);

/**
 * @brief Updates an aggregator with the contents of a flow report protobuf
 *
 * Updates the aggregator with the contents of the flow report protobuf.
 * @param aggr the aggregator to update
 * @param pb the packed buffer containing the flow report protobuf
 */
void
net_md_update_aggr(struct net_md_aggregator *aggr, struct packed_buffer *pb);


void net_md_purge_aggr(struct net_md_aggregator *aggr);

/**
 * @brief Aggregate flows by (traffic_class, direction, originator) into buckets
 *
 * Adds a single flow's statistics (bytes, packets) to the appropriate
 * traffic_class + direction + originator bucket in aggr->tc_bucket_tree.
 * Creates the bucket if it doesn't exist. Also stores the flow_marker in the bucket.
 *
 * @param aggr the aggregator (results stored in aggr->tc_bucket_tree)
 * @param flow the flow to add to aggregation buckets
 * @return 0 on success, -1 on error
 */
int
net_md_add_flow_to_aggregated_buckets(struct net_md_aggregator *aggr,
                                       struct net_md_flow *flow);

/**
 * @brief Free all traffic class aggregation buckets
 *
 * @param bucket_tree tree of tc_aggregated_bucket to free
 */
void
net_md_free_tc_aggregated_buckets(ds_tree_t *bucket_tree);

/**
 * @brief Add traffic class aggregated bucket to flow window
 *
 * @param aggr the aggregator
 * @param tc_bucket the traffic class aggregation bucket to add
 * @return true if successfully added, false otherwise
 */
bool
net_md_add_tc_bucket_to_window(struct net_md_aggregator *aggr,
                                struct tc_aggregated_bucket *tc_bucket);

/**
 * @brief Add traffic class aggregated buckets to window
 *
 * Iterates through aggr->tc_bucket_tree and adds all buckets to the window.
 * Similar to net_md_add_sample_to_window but for aggregated TC buckets.
 *
 * @param aggr the aggregator containing tc_bucket_tree
 */
void
net_md_add_tc_aggregated_to_window(struct net_md_aggregator *aggr);

#endif /* NETWORK_METADATA_UTILS_H_INCLUDED */
