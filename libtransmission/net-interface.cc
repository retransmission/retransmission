// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

// The parts of net.h that bind a socket to a network interface
// and ask the OS about that interface.

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <winsock2.h> // must come before iphlpapi.h
#include <iphlpapi.h>
#include <ws2tcpip.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#ifdef __APPLE__
#include <net/route.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#endif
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

std::optional<tr_address> tr_net_interface_ipv4([[maybe_unused]] tr_interface_binding const& binding)
{
#ifndef _WIN32
    struct ifaddrs* ifa = nullptr;
    if (binding.kind != tr_interface_binding::Kind::Interface || getifaddrs(&ifa) != 0) {
        return {};
    }
    auto const ifa_uniq = std::unique_ptr<ifaddrs, void (*)(struct ifaddrs*)>{ ifa, freeifaddrs };
    for (; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr != nullptr && ifa->ifa_addr->sa_family == AF_INET && ifa->ifa_name == binding.name) {
            return tr_socket_address::from_sockaddr(ifa->ifa_addr).transform([](auto const& addr) { return addr.address(); });
        }
    }
#endif
    return {};
}

std::optional<tr_address> tr_net_interface_gateway([[maybe_unused]] tr_interface_binding const& binding)
{
#ifdef __APPLE__
    if (binding.kind != tr_interface_binding::Kind::Interface) {
        return {};
    }

    // the IPv4 routes that go through a router
    auto mib = std::array{ CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY };
    auto len = size_t{};
    if (sysctl(std::data(mib), std::size(mib), nullptr, &len, nullptr, 0) != 0) {
        return {};
    }
    auto routes = std::vector<char>(len);
    if (sysctl(std::data(mib), std::size(mib), std::data(routes), &len, nullptr, 0) != 0) {
        return {};
    }

    for (auto offset = size_t{}; offset + sizeof(rt_msghdr) <= len;) {
        auto header = rt_msghdr{};
        std::memcpy(&header, &routes[offset], sizeof(header));
        if (header.rtm_msglen == 0U) {
            break;
        }

        // the destination and the router follow the header, each padded to 4 bytes
        static auto constexpr Wanted = RTA_DST | RTA_GATEWAY;
        if (header.rtm_index == binding.index && (header.rtm_addrs & Wanted) == Wanted) {
            auto const* walk = &routes[offset + sizeof(header)];
            auto destination = sockaddr_in{};
            std::memcpy(&destination, walk, sizeof(destination));
            walk += (std::max<size_t>(destination.sin_len, 1U) + 3U) & ~size_t{ 3U };
            auto router = sockaddr_in{};
            std::memcpy(&router, walk, sizeof(router));

            // a destination of 0.0.0.0 is a default route, or a VPN client's 0.0.0.0/1
            if (destination.sin_addr.s_addr == INADDR_ANY && router.sin_family == AF_INET) {
                auto address = tr_address{};
                address.type = TR_AF_INET;
                address.addr.addr4 = router.sin_addr;
                return address;
            }
        }

        offset += header.rtm_msglen;
    }
#endif
    return {};
}

std::optional<uint32_t> tr_net_interface_mtu([[maybe_unused]] tr_interface_binding const& binding)
{
#ifdef __APPLE__
    if (binding.kind != tr_interface_binding::Kind::Interface) {
        return {};
    }

    auto const sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (!is_valid_socket(sock)) {
        return {};
    }

    auto request = ifreq{};
    binding.name.copy(static_cast<char*>(request.ifr_name), sizeof(request.ifr_name) - 1U);
    auto const ok = ioctl(sock, SIOCGIFMTU, &request) == 0;
    tr_net_close_socket(sock);
    if (ok) {
        return static_cast<uint32_t>(request.ifr_mtu);
    }
#endif
    return {};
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
