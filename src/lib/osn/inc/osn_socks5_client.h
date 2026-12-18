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

#ifndef OSN_SOCKS5_CLIENT_H_INCLUDED
#define OSN_SOCKS5_CLIENT_H_INCLUDED

#include <stdbool.h>

#include "const.h"
#include "osn_types.h"

/**
 * @file osn_socks5_client.h
 *
 * @brief OpenSync SOCKS5 Client API
 *
 * @addtogroup OSN
 * @{
 *
 * @defgroup OSN_SOCKS5_CLIENT OpenSync SOCKS5 Client
 *
 * OpenSync SOCKS5 client APIs
 *
 * An osn_socks5_client_t object represents one SOCKS5 client configured on
 * the system.
 *
 * The backend forwards the traffic handed to it through one SOCKS5
 * proxy server.
 *
 * How traffic is handed to the backend is implementation
 * specific. A backend may create a network interface and forward what is
 * routed into it, another may intercept traffic without any interface.
 *
 * Steering traffic to the client, by routing or otherwise, is not part of
 * this API.
 *
 * @{
 */

/*
 * ===========================================================================
 * OpenSync SOCKS5 Client API
 * ===========================================================================
 */

/** Default SOCKS5 proxy server port */
#define OSN_SOCKS5_CLIENT_DEF_PORT 1080

/** Maximum number of SOCKS5 clients applied on the system at the same time */
#define OSN_SOCKS5_CLIENT_MAX_NUM_ACTIVE 64

/** Maximum osn_socks5_client_t object name length including the terminating NUL */
#define OSN_SOCKS5_CLIENT_NAME_LEN 129

/** Maximum username and password length including the terminating NUL (RFC 1929: 255 bytes) */
#define OSN_SOCKS5_CLIENT_CRED_LEN 256

/** SOCKS5 UDP relay type */
enum osn_socks5_client_udp_relay
{
    OSN_SOCKS5_CLIENT_UDP_RELAY_UDP, /**< Standard SOCKS5 UDP ASSOCIATE */
    OSN_SOCKS5_CLIENT_UDP_RELAY_TCP  /**< UDP relayed over TCP, if the backend and the proxy support it */
};

/** SOCKS5 client status */
enum osn_socks5_client_status
{
    OSN_SOCKS5_CLIENT_STATUS_STOPPED, /**< Not applied on the system */
    OSN_SOCKS5_CLIENT_STATUS_PENDING, /**< Applied, proxy server connectivity not confirmed */
    OSN_SOCKS5_CLIENT_STATUS_ACTIVE,  /**< Applied and working */
    OSN_SOCKS5_CLIENT_STATUS_FAILED   /**< Applied, but the backend failed */
};

/** SOCKS5 client status report */
struct osn_socks5_client_status_info
{
    enum osn_socks5_client_status status; /**< Client status */

    /**
     * Name of the network interface the backend created for this client.
     * Only backends implemented with an interface set it, others leave it
     * empty.
     */
    char if_name[C_IFNAME_LEN];
};

/**
 * Status notification callback type.
 *
 * Called whenever the status of a client changes. This may happen from within
 * @ref osn_socks5_client_apply() and @ref osn_socks5_client_del(). The status pointer is
 * valid only for the duration of the call.
 *
 * The callback must not call back into the client it reports for (i.e. call osn_socks5_client_del()
 * or osn_socks5_client_apply()): doing so may result in undefined behavior.
 *
 * @param[in] name    name of the osn_socks5_client_t object the report is for
 * @param[in] status  the new status
 */
typedef void osn_socks5_client_notify_fn_t(const char *name, const struct osn_socks5_client_status_info *status);

/**
 * OSN SOCKS5 object type.
 *
 * This is an opaque type. The actual structure implementation is hidden as
 * it depends on the platform.
 *
 * A new instance of the object can be obtained by calling
 * @ref osn_socks5_client_new() and must be destroyed using @ref osn_socks5_client_del().
 */
typedef struct osn_socks5_client osn_socks5_client_t;

/**
 * Create a new instance of osn_socks5_client_t object.
 *
 * The port defaults to @ref OSN_SOCKS5_CLIENT_DEF_PORT, the UDP relay type to
 * @ref OSN_SOCKS5_CLIENT_UDP_RELAY_UDP and no proxy authentication is used.
 *
 * @param[in] name   a name for this client. Must be unique and shorter than
 *                   @ref OSN_SOCKS5_CLIENT_NAME_LEN.
 * @param[in] addr   SOCKS5 proxy server address, see
 *                   @ref osn_socks5_client_address_set()
 *
 * @return a valid osn_socks5_client_t object or NULL on error.
 */
osn_socks5_client_t *osn_socks5_client_new(const char *name, const osn_ipany_addr_t *addr);

/**
 * Set the SOCKS5 proxy server address.
 *
 * The address is an IPv4 or IPv6 host address, without a prefix.
 *
 * Note: A backend implementation may support only one address family.
 *
 * @param[in] self   a valid pointer to @ref osn_socks5_client_t object
 * @param[in] addr   SOCKS5 proxy server address
 *
 * @return true on success
 */
bool osn_socks5_client_address_set(osn_socks5_client_t *self, const osn_ipany_addr_t *addr);

/**
 * Set the SOCKS5 proxy server port.
 *
 * @param[in] self   a valid pointer to @ref osn_socks5_client_t object
 * @param[in] port   proxy server port, 1 to 65535
 *
 * @return true on success
 */
bool osn_socks5_client_port_set(osn_socks5_client_t *self, int port);

/**
 * Set the UDP relay type.
 *
 * @param[in] self       a valid pointer to @ref osn_socks5_client_t object
 * @param[in] udp_relay  UDP relay type
 *
 * @return true on success
 */
bool osn_socks5_client_udp_relay_set(osn_socks5_client_t *self, enum osn_socks5_client_udp_relay udp_relay);

/**
 * Set the proxy server authentication credentials.
 *
 * Authentication is used only when both are set. NULL or an empty string
 * unsets a credential. Each must be shorter than @ref OSN_SOCKS5_CLIENT_CRED_LEN.
 *
 * @param[in] self      a valid pointer to @ref osn_socks5_client_t object
 * @param[in] username  username or NULL
 * @param[in] password  password or NULL
 *
 * @return true on success
 */
bool osn_socks5_client_user_pass_set(osn_socks5_client_t *self, const char *username, const char *password);

/**
 * Set an optional firewall mark for the connections to the proxy server.
 *
 * Default is no mark (0).
 *
 * If the backend supports it, the mark (Linux SO_MARK/fwmark) is set on the
 * sockets the client opens to the upstream SOCKS5 proxy server.
 *
 * Paired with an appropriate policy routing rule, this lets the marked proxy
 * traffic skip the client's interface and use the normal route, while
 * everything else goes into the tunnel, which prevents a routing loop.
 * Installing such rules is not part of this API.
 *
 * @param[in] self  a valid pointer to @ref osn_socks5_client_t object
 * @param[in] mark  firewall mark, 0 for no mark
 *
 * @return true if the backend supports marks and the mark was set. Unsetting
 *         (mark 0) always succeeds.
 */
bool osn_socks5_client_mark_set(osn_socks5_client_t *self, int mark);

/**
 * Set the status notification callback.
 *
 * See @ref osn_socks5_client_notify_fn_t.
 *
 * @param[in] self  a valid pointer to @ref osn_socks5_client_t object
 * @param[in] fn    callback, or NULL to unset
 *
 * @return true on success
 */
bool osn_socks5_client_notify_cb_set(osn_socks5_client_t *self, osn_socks5_client_notify_fn_t *fn);

/**
 * Apply the configuration on the system.
 *
 * This function must be called after all the configuration parameters have
 * been set for the changes to take effect. A client whose configuration
 * changed since it was last applied is reapplied.
 *
 * @param[in] self   a valid pointer to @ref osn_socks5_client_t object
 *
 * @return true on success
 */
bool osn_socks5_client_apply(osn_socks5_client_t *self);

/**
 * Destroy a valid osn_socks5_client_t object. The client is removed from the system.
 *
 * @param[in] self   a valid pointer to @ref osn_socks5_client_t object
 *
 * @return true on success.
 *
 *         After return of this function (regardless of its return value)
 *         the input parameter should be considered invalid and must no longer
 *         be used.
 */
bool osn_socks5_client_del(osn_socks5_client_t *self);

/**
 * Get the string representation of @ref enum osn_socks5_client_status.
 *
 * @param[in] status  client status
 *
 * @return a pointer to a statically allocated string, must not be freed.
 */
static inline const char *osn_socks5_client_status_to_str(enum osn_socks5_client_status status)
{
    switch (status)
    {
        case OSN_SOCKS5_CLIENT_STATUS_STOPPED:
            return "stopped";
        case OSN_SOCKS5_CLIENT_STATUS_PENDING:
            return "pending";
        case OSN_SOCKS5_CLIENT_STATUS_ACTIVE:
            return "active";
        case OSN_SOCKS5_CLIENT_STATUS_FAILED:
            return "failed";
    }

    return "unknown";
}

/** @} OSN_SOCKS5_CLIENT */
/** @} OSN */

#endif /* OSN_SOCKS5_CLIENT_H_INCLUDED */
