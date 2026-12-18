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

#ifndef OSN_MDNS_H_INCLUDED
#define OSN_MDNS_H_INCLUDED

#include <stdbool.h>
#include <time.h>

#include "const.h"
#include "osn_types.h"

/**
 * @file osn_mdns.h
 *
 * @brief OpenSync mDNS Service Discovery API
 *
 * @addtogroup OSN
 * @{
 *
 * @defgroup OSN_MDNS OpenSync mDNS Service Discovery
 *
 * OpenSync mDNS (DNS-SD) service discovery APIs
 *
 * An osn_mdns_t object represents one instance browsing for one
 * DNS-SD service type on one interface.
 *
 * Multiple objects may exist at the same time; the backend shares the system
 * infrastructure needed for browsing (for instance a single mDNS daemon)
 * between them.
 *
 * @{
 */

/*
 * ===========================================================================
 * OpenSync mDNS Service Discovery API
 * ===========================================================================
 */

/** Maximum number of keys in a TXT filter. */
#define OSN_MDNS_TXT_FILTER_MAX 32

/**
 * Maximum TXT key length including the terminating NUL.
 */
#define OSN_MDNS_TXT_KEY_LEN 64

/** Maximum service instance name length including the terminating NUL. */
#define OSN_MDNS_NAME_LEN 129

/** Maximum osn_mdns_t object name length including the terminating NUL. */
#define OSN_MDNS_SOURCE_LEN 129

/** Maximum host name length including the terminating NUL. */
#define OSN_MDNS_HOSTNAME_LEN 257

/** Maximum number of TXT entries of a discovered service. */
#define OSN_MDNS_TXT_MAX 32

/** Maximum TXT value length including the terminating NUL. */
#define OSN_MDNS_TXT_VALUE_LEN 257

/**
 * A TXT record entry of a discovered service.
 */
struct osn_mdns_txt
{
    char key[OSN_MDNS_TXT_KEY_LEN];
    char value[OSN_MDNS_TXT_VALUE_LEN];
};

/**
 * A discovered and resolved service.
 *
 * A service is identified by (name, source, addr_family): the same service
 * instance can be discovered by several osn_mdns_t objects and over both
 * address families.
 */
struct osn_mdns_discovered_service
{
    char ms_name[OSN_MDNS_NAME_LEN];              /**< Service instance name, unescaped */
    char ms_source[OSN_MDNS_SOURCE_LEN];          /**< Name of the osn_mdns_t object that discovered it */
    char ms_interface[C_IFNAME_LEN];              /**< Interface the service was discovered on */
    int ms_addr_family;                           /**< AF_INET or AF_INET6 */
    char ms_hostname[OSN_MDNS_HOSTNAME_LEN];      /**< Host name, empty if unknown */
    osn_ipany_addr_t ms_address;                  /**< Address of the service */
    int ms_port;                                  /**< Port of the service */
    struct osn_mdns_txt ms_txt[OSN_MDNS_TXT_MAX]; /**< TXT entries that passed the TXT filter */
    int ms_txt_len;                               /**< Number of TXT entries */
    time_t ms_last_seen;                          /**< Time of the last resolve */
};

/** Service notification event */
enum osn_mdns_event
{
    OSN_MDNS_RESOLVED, /**< A service was discovered and resolved */
    OSN_MDNS_REMOVED,  /**< A previously resolved service is gone */
};

/**
 * Service notification callback type.
 *
 * OSN_MDNS_RESOLVED is reported when a service is discovered and resolved.
 * OSN_MDNS_REMOVED is reported only for services previously reported as
 * resolved: when the service disappears from the network and when browsing
 * stops.
 *
 * The service pointer is valid only for the duration of the call.
 *
 * @param[in] event    the event
 * @param[in] service  the service the event is about
 */
typedef void osn_mdns_service_notify_fn_t(enum osn_mdns_event event, const struct osn_mdns_discovered_service *service);

/**
 * OSN mDNS object type.
 *
 * This is an opaque type. The actual structure implementation is hidden as
 * it depends on the platform.
 *
 * A new instance of the object can be obtained by calling
 * @ref osn_mdns_new() and must be destroyed using @ref osn_mdns_del().
 */
typedef struct osn_mdns osn_mdns_t;

/**
 * Create a new instance of osn_mdns_t object.
 *
 * @param[in] name   a name for this service browser. Must be unique and
 *                   shorter than @ref OSN_MDNS_SOURCE_LEN.
 *
 * @return a valid osn_mdns_t object or NULL on error.
 */
osn_mdns_t *osn_mdns_new(const char *name);

/**
 * Set the DNS-SD service type to browse for, for instance "_backup._tcp".
 *
 * @param[in] self          a valid pointer to @ref osn_mdns_t object
 * @param[in] service_type  DNS-SD service type
 *
 * @return true on success
 */
bool osn_mdns_service_type_set(osn_mdns_t *self, const char *service_type);

/**
 * Set the interface to browse on.
 *
 * If not set, the LAN bridge interface (CONFIG_TARGET_LAN_BRIDGE_NAME) is used.
 *
 * @param[in] self     a valid pointer to @ref osn_mdns_t object
 * @param[in] if_name  interface name
 *
 * @return true on success
 */
bool osn_mdns_interface_set(osn_mdns_t *self, const char *if_name);

/**
 * Set the address family to browse on.
 *
 * If not set, AF_UNSPEC (both) is used.
 *
 * @param[in] self         a valid pointer to @ref osn_mdns_t object
 * @param[in] addr_family  AF_INET, AF_INET6 or AF_UNSPEC for both
 *
 * @return true on success
 */
bool osn_mdns_addr_family_set(osn_mdns_t *self, int addr_family);

/**
 * Set the TXT record filter.
 *
 * Only TXT keys from this list are reported for discovered services. If not
 * set, or set with keys_len == 0, all TXT keys are reported.
 *
 * @param[in] self      a valid pointer to @ref osn_mdns_t object
 * @param[in] keys      array of TXT keys
 * @param[in] keys_len  number of keys, at most @ref OSN_MDNS_TXT_FILTER_MAX
 *
 * @return true on success
 */
bool osn_mdns_txt_filter_set(osn_mdns_t *self, const char *const keys[], int keys_len);

/**
 * Set the service notification callback.
 *
 * Services already resolved are reported to a newly set callback as
 * OSN_MDNS_RESOLVED. See @ref osn_mdns_service_notify_fn_t.
 *
 * @param[in] self  a valid pointer to @ref osn_mdns_t object
 * @param[in] fn    callback, or NULL to unset
 *
 * @return true on success
 */
bool osn_mdns_notify_service_set(osn_mdns_t *self, osn_mdns_service_notify_fn_t *fn);

/**
 * Enable or disable this service browser.
 *
 * A disabled browser keeps its configuration but does not browse.
 *
 * @param[in] self    a valid pointer to @ref osn_mdns_t object
 * @param[in] enable  true to enable
 *
 * @return true on success
 */
bool osn_mdns_enable_set(osn_mdns_t *self, bool enable);

/**
 * Apply the configuration on the system.
 *
 * This function must be called after all the configuration parameters have
 * been set for the changes to take effect.
 *
 * @param[in] self   a valid pointer to @ref osn_mdns_t object
 *
 * @return true on success
 */
bool osn_mdns_apply(osn_mdns_t *self);

/**
 * Destroy a valid osn_mdns_t object. Browsing for this object stops.
 *
 * @param[in] self   a valid pointer to @ref osn_mdns_t object
 *
 * @return true on success.
 *
 *         After return of this function (regardless of its return value)
 *         the input parameter should be considered invalid and must no longer
 *         be used.
 */
bool osn_mdns_del(osn_mdns_t *self);

/** @} OSN_MDNS */
/** @} OSN */

#endif /* OSN_MDNS_H_INCLUDED */
