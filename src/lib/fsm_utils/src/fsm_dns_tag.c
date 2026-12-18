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
#include <stdio.h>
#include <string.h>

#include "ds_tree.h"
#include "fsm_dns_utils.h"
#include "log.h"
#include "memutil.h"
#include "os_types.h"
#include "os_util.h"
#include "ovsdb_sync.h"
#include "policy_tags.h"
#include "util.h"

/* Number of DNS learned IPs kept in a tag before they get overwritten circularly */
#define FSM_DNS_TAG_MAX_VALUES 255

static size_t
fsm_dns_tag_capacity(const char *name)
{
    size_t count;
    om_tag_t *tag;

    count = 0;
    tag = om_tag_find_by_name(name, false);
    if (tag != NULL)
    {
        count = ds_tree_len(&tag->values);
    }

    return MAX(count, (size_t)FSM_DNS_TAG_MAX_VALUES);
}

static bool
fsm_dns_update_regular_tag(struct dns_response_s *dns_response,
                           struct fsm_policy_reply *policy_reply,
                           char *policy_tag, int ip_ver)
{
    char name[MAX_TAG_NAME_LEN] = { 0 };
    char **values;
    size_t max_capacity;
    int values_len;
    bool result;

    os_util_strncpy(name, &policy_tag[3], strlen(policy_tag) - 3);

    max_capacity = fsm_dns_tag_capacity(name);
    values = CALLOC(max_capacity, sizeof(*values));
    values_len = 0;

    result = fsm_dns_generate_update_tag(dns_response, policy_reply,
                                         values, &values_len,
                                         max_capacity, ip_ver);
    if (result)
    {
        result = fsm_dns_upsert_regular_tag(name, values, values_len,
                                            ovsdb_sync_upsert);
    }

    if (!result)
    {
        LOGT("%s: Openflow_Tag not updated for request.", __func__);
    }

    fsm_dns_free_update_tag(values, values_len);
    return result;
}

static bool
fsm_dns_generate_local_tag(struct dns_response_s *dns_response,
                           struct fsm_policy_reply *policy_reply,
                           struct schema_Openflow_Local_Tag *local_tag,
                           size_t max_capacity, int ip_ver)
{
    char **values;
    int values_len;
    bool result;
    int i;

    values = CALLOC(max_capacity, sizeof(*values));
    values_len = 0;

    result = fsm_dns_generate_update_tag(dns_response, policy_reply,
                                         values, &values_len,
                                         max_capacity, ip_ver);
    for (i = 0; i < values_len; i++)
    {
        STRSCPY(local_tag->values[i], values[i]);
    }
    local_tag->values_len = values_len;

    fsm_dns_free_update_tag(values, values_len);
    return result;
}

bool
dns_updatev4_tag(struct dns_response_s *dns_response,
                 struct fsm_policy_reply *policy_reply)
{
    struct schema_Openflow_Local_Tag *local_tag;
    size_t max_capacity;
    size_t value_len;
    size_t elem_len;
    int tle_flag;
    bool result;
    size_t len;

    local_tag = NULL;
    max_capacity = 0;
    result = false;
    len = 0;

    if (policy_reply->action != FSM_UPDATE_TAG) return false;

    tle_flag = om_get_type_of_tag(policy_reply->updatev4_tag);

    if (tle_flag == OM_TLE_FLAG_DEVICE ||
        tle_flag == OM_TLE_FLAG_CLOUD)
    {
        result = fsm_dns_update_regular_tag(dns_response, policy_reply,
                                            policy_reply->updatev4_tag, 4);
    }
    else if (tle_flag == OM_TLE_FLAG_LOCAL)
    {
        local_tag = CALLOC(1, sizeof(*local_tag));
        if (local_tag == NULL) return result;

        value_len = sizeof(local_tag->values);
        elem_len = sizeof(local_tag->values[0]);
        max_capacity = value_len / elem_len;

        len = strlen(policy_reply->updatev4_tag);
        os_util_strncpy(local_tag->name, &policy_reply->updatev4_tag[3], len - 3);
        local_tag->name_exists = true;
        local_tag->name_present = true;

        result = fsm_dns_generate_local_tag(dns_response, policy_reply,
                                            local_tag, max_capacity, 4);
        if (result)
        {
            result = fsm_dns_upsert_local_tag(local_tag, ovsdb_sync_upsert);
            if (!result)
            {
                LOGT("%s: Openflow_Local_Tag not updated for request.", __func__);
            }
        }
        else
        {
            LOGT("%s: Openflow_Local_Tag not updated for request.", __func__);
        }
    }

out:
    FREE(local_tag);

    return result;
}


bool
dns_updatev6_tag(struct dns_response_s *dns_response,
                 struct fsm_policy_reply *policy_reply)
{
    struct schema_Openflow_Local_Tag *local_tag;
    size_t max_capacity;
    size_t value_len;
    size_t elem_len;
    int tle_flag;
    bool result;
    size_t len;

    local_tag = NULL;
    max_capacity = 0;
    result = false;
    len = 0;

    if (policy_reply->action != FSM_UPDATE_TAG) return false;

    tle_flag = om_get_type_of_tag(policy_reply->updatev6_tag);

    if (tle_flag == OM_TLE_FLAG_DEVICE ||
        tle_flag == OM_TLE_FLAG_CLOUD)
    {
        result = fsm_dns_update_regular_tag(dns_response, policy_reply,
                                            policy_reply->updatev6_tag, 6);
    }
    else if(tle_flag == OM_TLE_FLAG_LOCAL)
    {
        local_tag = CALLOC(1, sizeof(*local_tag));
        if (local_tag == NULL) return result;

        value_len = sizeof(local_tag->values);
        elem_len = sizeof(local_tag->values[0]);
        max_capacity = value_len / elem_len;

        len = strlen(policy_reply->updatev6_tag);
        os_util_strncpy(local_tag->name, &policy_reply->updatev6_tag[3], len - 3);
        local_tag->name_exists = true;
        local_tag->name_present = true;

        result = fsm_dns_generate_local_tag(dns_response, policy_reply,
                                            local_tag, max_capacity, 6);
        if (result)
        {
            result = fsm_dns_upsert_local_tag(local_tag, ovsdb_sync_upsert);
            if (!result)
            {
                LOGT("%s: Openflow_Local_Tag not updated for request.", __func__);
            }
        }
        else
        {
            LOGT("%s: Openflow_Local_Tag not updated for request.", __func__);
        }
    }

out:
    FREE(local_tag);

    return result;
}

bool
is_device_excluded(char *tag, os_macaddr_t *mac)
{
    char mac_s[32] = { 0 };

    snprintf(mac_s, sizeof(mac_s), PRI_os_macaddr_lower_t,
             FMT_os_macaddr_pt(mac));

    return om_tag_in(mac_s, tag);
}

void
fsm_dns_update_tag(struct fsm_dns_update_tag_param *dns_tag_param)
{
    struct dns_response_s *dns_response;
    struct fsm_policy_reply *policy_reply;
    os_macaddr_t *dev_id;
    bool rc = false;

    dns_response = dns_tag_param->dns_response;
    policy_reply = dns_tag_param->policy_reply;
    dev_id = dns_tag_param->dev_id;


    rc = is_device_excluded(policy_reply->excluded_devices, dev_id);
    if (rc)
    {
        LOGD("%s: mac " PRI_os_macaddr_lower_t " is excluded from tag updates."
             ,__func__, FMT_os_macaddr_t(*dev_id));
        return;
    }

    if (policy_reply->updatev4_tag && dns_response->ipv4_cnt != 0)
    {
        rc = dns_updatev4_tag(dns_response, policy_reply);
        if (!rc)
        {
            LOGT("%s: Failed to update ipv4 OpenFlow tags.", __func__);
        }
    }

    if (policy_reply->updatev6_tag &&
        dns_response->ipv6_cnt != 0)
    {
        rc = dns_updatev6_tag(dns_response, policy_reply);
        if (!rc)
        {
            LOGT("%s: Failed to update ipv6 OpenFlow tags.",__func__);
        }
    }
}


bool
is_in_device_set(char **values, int values_len, char *checking)
{
    int ret;
    int i;

    for(i = 0; i < values_len; i++)
    {
        ret = strcmp(values[i], checking);
        if (!ret) return true;
    }
    return false;
}


bool
fsm_dns_generate_update_tag(struct dns_response_s *dns_response,
                            struct fsm_policy_reply *policy_reply,
                            char **values, int *values_len,
                            size_t max_capacity, int ip_ver)
{
    bool added_information;
    om_tag_t *tag;
    char *adding;
    char name[MAX_TAG_NAME_LEN] = {0};
    int  name_len = 0;
    bool rc;
    int i;

    if (policy_reply->action != FSM_UPDATE_TAG) return false;

    added_information = false;

    if (ip_ver == 4)
    {
      name_len = strlen(policy_reply->updatev4_tag);
      os_util_strncpy(name, &policy_reply->updatev4_tag[3], name_len - 3);
      tag = om_tag_find_by_name(name, false);
    }
    else if (ip_ver == 6)
    {
      name_len = strlen(policy_reply->updatev6_tag);
      os_util_strncpy(name, &policy_reply->updatev6_tag[3], name_len - 3);
      tag = om_tag_find_by_name(name, false);
    }
    else
    {
      return false;
    }

    /* Load in current in memory tag state */
    if (tag != NULL)
    {
        om_tag_list_entry_t *iter;
        ds_tree_foreach(&tag->values, iter)
        {
            if (*values_len >= (int)max_capacity) break;

            adding = iter->value;
            rc = is_in_device_set(values, *values_len, adding);
            if (!rc)
            {
                values[*values_len] = STRDUP(adding);
                *values_len = *values_len + 1;
            }
        }
    }

    if (ip_ver == 4)
    {
        for (i = 0; i < dns_response->ipv4_cnt; i++)
        {
            adding = dns_response->ipv4_addrs[i];
            rc = is_in_device_set(values, *values_len, adding);
            if (rc) continue;

            if (*values_len == (int)(max_capacity))
            {
                *values_len = *values_len % (int)max_capacity;
                LOGD("%s: tag %s max capacity reached, adding circularly at index %d",
                     __func__, name, *values_len);
            }

            FREE(values[*values_len]);
            values[*values_len] = STRDUP(adding);
            *values_len = *values_len + 1;
            added_information = true;
        }
    }
    else if (ip_ver == 6)
    {
        for (i = 0; i < dns_response->ipv6_cnt; i++)
        {
            adding = dns_response->ipv6_addrs[i];
            rc = is_in_device_set(values, *values_len, adding);
            if (rc) continue;

            if (*values_len == (int)(max_capacity))
            {
                *values_len = *values_len % (int)max_capacity;
                LOGD("%s: tag %s max capacity reached, adding circularly at index %d",
                     __func__, name, *values_len);
            }

            FREE(values[*values_len]);
            values[*values_len] = STRDUP(adding);
            *values_len = *values_len + 1;
            added_information = true;
        }
    }

    /* Entries past values_len were left behind by a circular overwrite */
    for (i = *values_len; i < (int)max_capacity; i++)
    {
        FREE(values[i]);
    }

    return added_information;
}

void
fsm_dns_free_update_tag(char **values, int values_len)
{
    int i;

    for (i = 0; i < values_len; i++)
    {
        FREE(values[i]);
    }
    FREE(values);
}

bool
fsm_dns_upsert_regular_tag(const char *name, char **values, int values_len,
                           dns_ovsdb_updater updater)
{
    json_t *jvalues;
    json_t *jrow;
    bool ret;
    int i;

    jvalues = json_array();
    for (i = 0; i < values_len; i++)
    {
        json_array_append_new(jvalues, json_string(values[i]));
    }

    /* cloud_value is left out so that the update does not clear it */
    jrow = json_pack("{ s : s, s : o }",
                     SCHEMA_COLUMN(Openflow_Tag, name), name,
                     SCHEMA_COLUMN(Openflow_Tag, device_value),
                     ovsdb_tran_array_to_set(jvalues, true));
    if (jrow == NULL)
    {
        LOGD("%s: failed to generate JSON for upsert", __func__);

        return false;
    }

    ret = updater(SCHEMA_TABLE(Openflow_Tag), SCHEMA_COLUMN(Openflow_Tag, name),
                  name, jrow, NULL);
    if (ret)
    {
        LOGD("%s: Updated Openflow_Tag: %s with new IP set.", __func__,
             name);
        return true;
    }
    LOGD("%s: Return value from OVSDB update was: %d", __func__, ret);

    return false;
}


bool
fsm_dns_upsert_local_tag(struct schema_Openflow_Local_Tag *row,
                         dns_ovsdb_updater updater)
{
    pjs_errmsg_t err;
    json_t *jrow;
    bool ret;

    jrow = schema_Openflow_Local_Tag_to_json(row, err);
    if (jrow == NULL)
    {
        LOGD("%s: failed to generate JSON for upsert: %s", __func__, err);

        return false;
    }

    ret = updater(SCHEMA_TABLE(Openflow_Local_Tag),
                  SCHEMA_COLUMN(Openflow_Local_Tag, name),
                  row->name, jrow, NULL);
    if (ret)
    {
        LOGD("%s: Updated Openflow_Local_Tag: %s with new IP set.", __func__,
             row->name);
        return true;
    }
    LOGD("%s: Return value from OVSDB update was: %d", __func__, ret);

    return false;
}
