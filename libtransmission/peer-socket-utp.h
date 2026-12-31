// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <memory>

#include "libtransmission/peer-socket.h"

struct UTPSocket;
struct struct_utp_context;
struct tr_socket_address;

namespace tr
{
class TimerMaker;
}

class tr_peer_socket_utp : public tr_peer_socket
{
public:
    // `receive_window` caps the window the connection advertises; UTP_RCVBUF caps the data it holds unread.
    [[nodiscard]] static std::shared_ptr<tr_peer_socket_utp> create(
        tr_socket_address const& socket_address,
        UTPSocket* sock,
        tr::TimerMaker& timer_maker,
        int receive_window);
    [[nodiscard]] static std::shared_ptr<tr_peer_socket_utp> create(
        tr_socket_address const& socket_address,
        struct_utp_context* ctx,
        tr::TimerMaker& timer_maker,
        int receive_window);

    // Sets `ctx`'s callbacks for its sockets' reads, errors and state changes.
    static void init(struct_utp_context* ctx);

    // The UTP_ON_STATE_CHANGE callback that init() sets, for a caller that sets its own.
    static void on_state_change(UTPSocket* sock, int state);

    // Hands the data that sockets on this thread received since the last call to their
    // peer IOs, so that the ACKs which follow advertise the window after that read.
    // Call it after a batch of incoming UDP packets, before issuing deferred ACKs.
    static void read_received();

    // Lets the sockets on this thread that libutp reported writable since the last call write.
    // Call it after a batch of incoming UDP packets and after utp_check_timeouts().
    static void write_writable();

    // The receive window of a µTP connection on a UDP socket whose SO_RCVBUF, as getsockopt()
    // reports it, is `udp_buffer`; 0 or less means unknown.
    [[nodiscard]] static int socket_window(int udp_buffer) noexcept;

protected:
    explicit tr_peer_socket_utp(tr_socket_address const& socket_address);
};
