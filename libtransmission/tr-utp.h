// This file Copyright © Juliusz Chroboczek.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint16_t, uint32_t
#include <optional>

#ifndef _WIN32
#include <sys/socket.h>
#else
#include <ws2tcpip.h>
#endif

struct tr_session;

void tr_utp_init(tr_session* session);

[[nodiscard]] bool tr_utp_packet(
    unsigned char const* buf,
    size_t buflen,
    struct sockaddr const* from,
    socklen_t fromlen,
    tr_session* ss);

// Hands µTP an ICMP report on one of its datagrams: the datagram's start, where it went, the
// report's sender (nullptr if unknown), and its ICMP or ICMPv6 type and code, and next-hop MTU.
void tr_utp_icmp(
    tr_session* ss,
    unsigned char const* buf,
    size_t buflen,
    struct sockaddr const* to,
    socklen_t tolen,
    struct sockaddr const* offender,
    socklen_t offenderlen,
    bool is_icmp6,
    uint8_t type,
    uint8_t code,
    uint32_t next_hop_mtu);

void tr_utp_issue_deferred_acks(tr_session* ss);

// Sizes µTP's receive window to what the session's UDP sockets can queue: `udp_rcvbuf` is
// the smallest SO_RCVBUF that getsockopt() reported for them, 0 if unknown. Without a µTP
// context yet, changes nothing.
void tr_utp_set_udp_buffers(tr_session* session, int udp_rcvbuf);

// The largest UDP payload libutp may probe on a route of `family` (AF_INET or AF_INET6) with an MTU of
// `route_mtu` bytes, at least the protocol's minimum: what fits the route, or Ethernet if the route is wider.
[[nodiscard]] uint16_t tr_utp_udp_mtu(int family, size_t route_mtu) noexcept;

// The MTU of the route from `from` (the address µTP's socket is bound to) to `to`, on Linux and Windows:
// the outgoing interface's, unless the route sets a lower one or the system has learnt a lower path MTU.
// Unknown on other systems, and where the lookup fails.
[[nodiscard]] std::optional<size_t> tr_utp_route_mtu(
    struct sockaddr const* to,
    socklen_t tolen,
    struct sockaddr const* from,
    socklen_t fromlen);

void tr_utp_close(tr_session* session);

#ifdef WITH_UTP
// Sends a datagram for libutp. `flags` are its UTP_SENDTO flags.
void tr_utp_send_to(
    tr_session const* ss,
    uint8_t const* buf,
    size_t buflen,
    struct sockaddr const* to,
    socklen_t tolen,
    uint32_t flags);
#endif
