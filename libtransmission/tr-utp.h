// This file Copyright © Juliusz Chroboczek.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint32_t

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

void tr_utp_issue_deferred_acks(tr_session* ss);

// Sizes µTP's receive and send windows to what the session's UDP sockets can queue:
// `udp_rcvbuf` and `udp_sndbuf` are the smallest SO_RCVBUF and SO_SNDBUF that getsockopt()
// reported for them, 0 if unknown. Without a µTP context yet, changes nothing.
void tr_utp_set_udp_buffers(tr_session* session, int udp_rcvbuf, int udp_sndbuf);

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
