// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef LIBTRANSMISSION_PORT_FORWARDING_MODULE
#error only the libtransmission port forwarding module should #include this header.
#endif

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <ctime> // time_t
#include <cstdint>
#include <functional>
#include <utility> // std::move()

#include "natpmp.h"

#include "libtransmission/net.h" // tr_port
#include "libtransmission/types.h"

class tr_natpmp
{
public:
    explicit tr_natpmp(std::function<in_addr_t()> find_gateway = defaultGateway)
        : find_gateway_{ std::move(find_gateway) }
    {
        natpmp_.s = static_cast<decltype(natpmp_.s)>(TR_BAD_SOCKET);
    }

    ~tr_natpmp()
    {
        closenatpmp(&natpmp_);
    }

    tr_natpmp(tr_natpmp const&) = delete;
    tr_natpmp(tr_natpmp&&) = delete;
    tr_natpmp& operator=(tr_natpmp const&) = delete;
    tr_natpmp& operator=(tr_natpmp&&) = delete;

    [[nodiscard]] constexpr auto renewTime() const noexcept
    {
        return renew_time_;
    }

    [[nodiscard]] constexpr auto hasReplied() const noexcept
    {
        return has_replied_;
    }

    // readable when the reply arrives; TR_BAD_SOCKET when none is due
    [[nodiscard]] tr_socket_t replySocket() const noexcept;

    // time until pulse() sends the unanswered request again (RFC 6886 section 3.1); 0 when there is none
    [[nodiscard]] std::chrono::milliseconds resendWait();

    struct PulseResult {
        tr_port_forwarding_state state = TR_PORT_ERROR;

        tr_port local_port;
        tr_port advertised_port;
    };

    [[nodiscard]] PulseResult pulse(tr_port local_port, bool is_enabled);

private:
    enum class State : uint8_t { Idle, Err, Discover, RecvPub, SendMap, RecvMap, SendUnmap, RecvUnmap };

    static constexpr auto LifetimeSecs = uint32_t{ 3600 };
    static constexpr auto CommandWaitSecs = time_t{ 8 };

    // mapped one after the other; the reported state and port are TCP's
    static constexpr auto Protocols = std::array{ NATPMP_PROTOCOL_TCP, NATPMP_PROTOCOL_UDP };

    // the default route's router, or 0 if there is none
    [[nodiscard]] static in_addr_t defaultGateway();

    [[nodiscard]] bool canSendCommand() const;

    void setCommandTime();

    [[nodiscard]] int readResponse(natpmpresp_t& response);

    // the mapping is gone, or we can't know that it is there
    void forgetMapping();

    // unmaps the next protocol, or ends
    void onUnmapAnswered();

    natpmp_t natpmp_ = {};

    std::function<in_addr_t()> const find_gateway_;

    tr_port local_port_;
    std::array<tr_port, std::size(Protocols)> advertised_port_;
    size_t protocol_ = 0; // the one being mapped or unmapped

    time_t renew_time_ = 0;
    time_t command_time_ = 0;
    State state_ = State::Discover;

    bool is_mapped_ = false;
    bool has_replied_ = false; // the router answered, with success or a refusal
};
