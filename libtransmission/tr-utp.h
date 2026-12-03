// This file Copyright © Juliusz Chroboczek.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint32_t, uint64_t

#ifndef _WIN32
#include <sys/socket.h>
#else
#include <ws2tcpip.h>
#endif

struct tr_session;
struct struct_utp_context;

void tr_utp_init(tr_session* session);

// The clock µTP runs on, in microseconds: monotonic, with an arbitrary epoch.
[[nodiscard]] uint64_t tr_utp_now_us();

// Hands one datagram to µTP, which takes received_us (on tr_utp_now_us()'s clock) as the time it
// arrived and the current time while it handles it. Returns true for a µTP packet.
[[nodiscard]] bool tr_utp_packet(
    unsigned char const* buf,
    size_t buflen,
    struct sockaddr const* from,
    socklen_t fromlen,
    tr_session* ss,
    uint64_t received_us);

void tr_utp_issue_deferred_acks(tr_session* ss);

// While alive, everything libutp does on ctx takes one time as the current time instead of
// reading the clock for each packet: the given time, or one reading of ctx's clock. A scope
// opened while another holds ctx's time changes nothing.
class tr_utp_time_scope
{
public:
    explicit tr_utp_time_scope(struct_utp_context* ctx);
    tr_utp_time_scope(struct_utp_context* ctx, uint64_t now_us);
    ~tr_utp_time_scope();

    tr_utp_time_scope(tr_utp_time_scope const&) = delete;
    tr_utp_time_scope& operator=(tr_utp_time_scope const&) = delete;
    tr_utp_time_scope(tr_utp_time_scope&&) = delete;
    tr_utp_time_scope& operator=(tr_utp_time_scope&&) = delete;

private:
    struct_utp_context* ctx_ = nullptr; // set if this scope set the time
};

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
