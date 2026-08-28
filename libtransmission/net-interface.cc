// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

// The parts of net.h that bind a socket to a network interface
// and ask the OS about that interface.

#include <cerrno>
#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <winsock2.h> // must come before iphlpapi.h
#include <iphlpapi.h>
#include <ws2tcpip.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <fmt/format.h>

#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/transmission.h"

tr_interface_binding tr_interface_binding::resolve(std::string_view const name)
{
    if (std::empty(name)) {
        return {};
    }

    if (name == TrBindInterfaceBlocked) {
        return { .kind = Kind::Blocked, .name = std::string{ name }, .index = 0U };
    }

    auto const index = TrNetCanBindInterface ? if_nametoindex(std::string{ name }.c_str()) : 0U;
    return { .kind = index != 0U ? Kind::Interface : Kind::Unavailable, .name = std::string{ name }, .index = index };
}

bool tr_net_interface_has_ipv4([[maybe_unused]] tr_interface_binding const& binding)
{
#ifndef _WIN32
    struct ifaddrs* ifa = nullptr;
    if (binding.kind != tr_interface_binding::Kind::Interface || getifaddrs(&ifa) != 0) {
        return false;
    }
    auto const ifa_uniq = std::unique_ptr<ifaddrs, void (*)(struct ifaddrs*)>{ ifa, freeifaddrs };
    for (; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr != nullptr && ifa->ifa_addr->sa_family == AF_INET && ifa->ifa_name == binding.name) {
            return true;
        }
    }
#endif
    return false;
}

bool tr_netSetSocketInterface(
    tr_socket_t const sock,
    [[maybe_unused]] tr_address_type const type,
    tr_interface_binding const& binding)
{
    if (!binding.is_set()) {
        return true;
    }

#ifdef __APPLE__
    if (binding.kind == tr_interface_binding::Kind::Interface) {
        auto const level = type == TR_AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
        auto const option = type == TR_AF_INET ? IP_BOUND_IF : IPV6_BOUND_IF;
        auto const index = static_cast<int>(binding.index);
        if (setsockopt(sock, level, option, reinterpret_cast<char const*>(&index), sizeof(index)) == -1) {
            auto const err = sockerrno;
            tr_logAddWarn(
                fmt::format("Couldn't bind socket to interface '{}': {} ({})", binding.name, tr_net_strerror(err), err));
            set_sockerrno(err); // logging can change it
            return false;
        }

        tr_logAddTrace(fmt::format("Bound socket {} to interface '{}'", sock, binding.name));
        return true;
    }
#endif

    // the session logs the reason once, when the binding takes effect
    tr_logAddTrace(fmt::format("Refusing socket {}: interface binding is '{}'", sock, binding.name));
    set_sockerrno(ENETDOWN);
    return false;
}
