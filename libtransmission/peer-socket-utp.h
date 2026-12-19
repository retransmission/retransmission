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
    [[nodiscard]] static std::shared_ptr<tr_peer_socket_utp> create(
        tr_socket_address const& socket_address,
        UTPSocket* sock,
        tr::TimerMaker& timer_maker);
    // An outgoing connection. With `icmp_errors_soft`, no ICMP error ends it while it connects
    // (a BEP 55 hole punch, whose first SYNs may reach the peer's NAT before the peer opens it).
    [[nodiscard]] static std::shared_ptr<tr_peer_socket_utp> create(
        tr_socket_address const& socket_address,
        struct_utp_context* ctx,
        tr::TimerMaker& timer_maker,
        bool icmp_errors_soft);

    static void init(struct_utp_context* ctx);

    // Hands the data that sockets on this thread received since the last call to their
    // peer IOs, so that the ACKs which follow advertise the window after that read.
    // Call it after a batch of incoming UDP packets, before issuing deferred ACKs.
    static void read_received();

protected:
    explicit tr_peer_socket_utp(tr_socket_address const& socket_address);
};
