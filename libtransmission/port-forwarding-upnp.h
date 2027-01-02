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

#include <functional>
#include <string>

class tr_port;
struct UPNPDev;
struct tr_upnp;

// Searches for devices of one type, and returns what freeUPNPDevlist() frees.
using tr_upnp_search_func = std::function<UPNPDev*(char const* device_type, char const* bindaddr)>;

// Without `search`, miniupnpc searches the network.
[[nodiscard]] tr_upnp* tr_upnpInit(tr_upnp_search_func search = {});

// Ends a discovery in progress, and returns once it sends nothing more. That takes as long
// as the step it is at: up to 2 seconds for a search, longer if a router answers slowly.
void tr_upnpStopDiscovery(tr_upnp* handle);

void tr_upnpClose(tr_upnp const* handle);

[[nodiscard]] tr_port_forwarding_state tr_upnpPulse(
    tr_upnp* handle,
    tr_port advertised_port,
    tr_port local_port,
    bool is_enabled,
    bool do_port_check,
    std::string bindaddr);

/* @} */
