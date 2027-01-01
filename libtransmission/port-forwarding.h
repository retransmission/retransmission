// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <array>
#include <chrono>
#include <ctime> // for time_t
#include <functional>
#include <memory> // for std::unique_ptr
#include <string>
#include <string_view>
#include <vector>

#include "libtransmission/net.h"
#include "libtransmission/types.h" // for tr_port_forwarding_state

struct event_base;

namespace tr
{
class TimerMaker;
}

// one way of asking the router to forward the peer port
class tr_port_forwarding_protocol
{
public:
    struct Request {
        tr_port advertised_port;
        tr_port local_port;
        bool is_enabled;
        bool do_port_check;
        std::string bindaddr;
    };

    struct Result {
        tr_port_forwarding_state state = TR_PORT_UNMAPPED;
        tr_port local_port; // set, with `advertised_port`, when there is a port to publish
        tr_port advertised_port;
        time_t renew_time = 0;
        bool has_replied = false; // the router has answered this protocol, so it gets no time limit
        tr_socket_t reply_socket = TR_BAD_SOCKET; // set while a reply is due; pulse again when it is readable
        std::chrono::milliseconds resend_wait = {}; // set with `reply_socket`: pulse again after this to resend
    };

    virtual ~tr_port_forwarding_protocol() = default;

    [[nodiscard]] virtual Result pulse(Request const& request) = 0;

    // how long a router that has not replied can go without a mapping before the next protocol gets its turn
    [[nodiscard]] virtual time_t attempt_secs() const = 0;
};

class tr_port_forwarding
{
public:
    class Mediator
    {
    public:
        virtual ~Mediator() = default;

        [[nodiscard]] virtual tr_port advertised_peer_port() const = 0;
        [[nodiscard]] virtual tr_port local_peer_port() const = 0;
        [[nodiscard]] virtual tr_address incoming_peer_address() const = 0;
        [[nodiscard]] virtual std::string_view port_forwarding_protocol() const = 0;
        [[nodiscard]] virtual struct event_base* event_base() = 0;
        [[nodiscard]] virtual tr::TimerMaker& timer_maker() = 0;
        virtual void on_port_forwarded(tr_port advertised_port) = 0;
    };

    struct Factory {
        std::string_view name; // one of `ProtocolChoices`
        std::function<std::unique_ptr<tr_port_forwarding_protocol>()> create;
    };

    // the values of the port_forwarding_protocol setting
    static auto constexpr ProtocolChoices = std::array<std::string_view, 3>{ "auto", "natpmp", "upnp" };

    // no factories means NAT-PMP and UPnP
    [[nodiscard]] static std::unique_ptr<tr_port_forwarding> create(Mediator& mediator, std::vector<Factory> factories = {});
    virtual ~tr_port_forwarding() = default;

    [[nodiscard]] virtual bool is_enabled() const = 0;
    [[nodiscard]] virtual tr_port_forwarding_state state() const = 0;

    virtual void local_port_changed() = 0;
    virtual void protocol_changed() = 0;
    virtual void set_enabled(bool enabled) = 0;
};
