// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef LIBTRANSMISSION_PORT_FORWARDING_MODULE
#error only the libtransmission port forwarding module should #include this header.
#endif

/**
 * @addtogroup port_forwarding Port Forwarding
 * @{
 */

#include <string>
#include <string_view>

class tr_port;
struct tr_upnp;

[[nodiscard]] tr_upnp* tr_upnpInit();

// true when miniupnpc lets us bind its sockets to an interface. Without that,
// don't call tr_upnpPulse() while bound: its requests would use any route.
[[nodiscard]] bool tr_upnpCanBindInterface() noexcept;

// Both ways to close a handle also cancel its discovery. The worker thread may
// outlive the handle, but it starts no new connection or search. If
// tr_upnpCanBindInterface() is false, it may first finish the step it is on:
// searching for gateways, or querying the ones it found.

// The handle must be unmapped already, which a tr_upnpPulse() with
// is_enabled=false does by contacting the gateway; see tr_upnpDiscard.
void tr_upnpClose(tr_upnp const* handle);

// Close the handle without any network I/O, forgetting any mapping and
// gateway it holds. For when the route they were reached over is gone.
void tr_upnpDiscard(tr_upnp* handle);

// All traffic goes through `bind_interface`, or isn't sent. When that is empty,
// the OS picks the route, and `bindaddr` picks the interface to discover on.
[[nodiscard]] tr_port_forwarding_state tr_upnpPulse(
    tr_upnp* handle,
    tr_port advertised_port,
    tr_port local_port,
    bool is_enabled,
    bool do_port_check,
    std::string bindaddr,
    std::string_view bind_interface);

/* @} */
