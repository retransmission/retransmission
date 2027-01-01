// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <ctime>
#include <memory>
#include <utility>
#include <vector>

#include <fmt/format.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE
#include "libtransmission/log.h"
#include "libtransmission/port-forwarding-natpmp.h"
#include "libtransmission/port-forwarding-upnp.h"
#include "libtransmission/port-forwarding.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils.h" // for _()

using namespace std::literals;

namespace
{
class NatpmpProtocol final : public tr_port_forwarding_protocol
{
public:
    [[nodiscard]] Result pulse(Request const& request) override
    {
        auto const result = natpmp_.pulse(request.local_port, request.is_enabled);
        return { result.state, result.local_port, result.advertised_port, natpmp_.renewTime() };
    }

private:
    tr_natpmp natpmp_;
};

class UpnpProtocol final : public tr_port_forwarding_protocol
{
public:
    UpnpProtocol() = default;
    UpnpProtocol(UpnpProtocol&&) = delete;
    UpnpProtocol(UpnpProtocol const&) = delete;
    UpnpProtocol& operator=(UpnpProtocol&&) = delete;
    UpnpProtocol& operator=(UpnpProtocol const&) = delete;

    ~UpnpProtocol() override
    {
        tr_upnpClose(upnp_);
    }

    [[nodiscard]] Result pulse(Request const& request) override
    {
        auto const state = tr_upnpPulse(
            upnp_,
            request.advertised_port,
            request.local_port,
            request.is_enabled,
            request.do_port_check,
            request.bindaddr);
        return { .state = state, .local_port = {}, .advertised_port = {} };
    }

private:
    tr_upnp* const upnp_ = tr_upnpInit();
};

class tr_port_forwarding_impl final : public tr_port_forwarding
{
public:
    tr_port_forwarding_impl(Mediator& mediator, std::vector<Factory> factories)
        : mediator_{ mediator }
        , factories_{ std::move(factories) }
    {
    }

    // NOLINTNEXTLINE(bugprone-exception-escape): logging throws
    ~tr_port_forwarding_impl() override
    {
        is_shutting_down_ = true;
        stopForwarding();
    }

    tr_port_forwarding_impl(tr_port_forwarding_impl&&) = delete;
    tr_port_forwarding_impl(tr_port_forwarding_impl const&) = delete;
    tr_port_forwarding_impl& operator=(tr_port_forwarding_impl&&) = delete;
    tr_port_forwarding_impl& operator=(tr_port_forwarding_impl const&) = delete;

    void local_port_changed() override
    {
        if (!is_enabled_) {
            return;
        }

        stopTimer();
        natPulse(false);
        startTimer();
    }

    void set_enabled(bool enabled) override
    {
        if (enabled) {
            is_enabled_ = true;
            startTimer();
        } else {
            is_enabled_ = false;
            stopForwarding();
        }
    }

    [[nodiscard]] bool is_enabled() const noexcept override
    {
        return is_enabled_;
    }

    [[nodiscard]] tr_port_forwarding_state state() const noexcept override
    {
        return std::empty(states_) ? TR_PORT_UNMAPPED : *std::max_element(std::begin(states_), std::end(states_));
    }

private:
    void stopTimer()
    {
        timer_.reset();
    }

    void stopForwarding()
    {
        tr_logAddTrace("stopped");
        natPulse(false);

        protocols_.clear();
        states_.clear();

        stopTimer();
    }

    void startTimer()
    {
        timer_ = mediator_.timer_maker().create([this] { this->onTimer(); });
        restartTimer();
    }

    void restartTimer()
    {
        if (!timer_) {
            return;
        }

        // when to wake up again
        switch (state()) {
        case TR_PORT_MAPPED:
            // if we're mapped, everything is fine... check back at `renew_time`
            // to renew the port forwarding if it's expired
            do_port_check_ = true;
            if (auto const now = tr_time(); renew_time_ > now) {
                timer_->start_single_shot(std::chrono::seconds{ renew_time_ - now });
            } else // ???
            {
                timer_->start_single_shot(1min);
            }
            break;

        case TR_PORT_ERROR:
            // some kind of an error. wait a minute and retry
            timer_->start_single_shot(1min);
            break;

        default:
            // in progress. pulse frequently.
            timer_->start_single_shot(333ms);
            break;
        }
    }

    void onTimer()
    {
        TR_ASSERT(timer_);

        // do something
        natPulse(do_port_check_);
        do_port_check_ = false;

        // set up the timer for the next pulse
        restartTimer();
    }

    [[nodiscard]] static constexpr char const* getNatStateStr(int state)
    {
        switch (state) {
        case TR_PORT_MAPPING:
            return "Starting";

        case TR_PORT_MAPPED:
            return "Forwarded";

        case TR_PORT_UNMAPPING:
            return "Stopping";

        case TR_PORT_UNMAPPED:
            return "Not forwarded";

        default:
            return "???";
        }
    }

    void natPulse(bool do_check)
    {
        auto const is_enabled = is_enabled_ && !is_shutting_down_;

        if (std::empty(protocols_)) {
            for (auto const& factory : factories_) {
                protocols_.push_back(factory());
            }

            states_.assign(std::size(protocols_), TR_PORT_UNMAPPED);
        }

        auto const old_state = state();
        renew_time_ = 0;

        for (size_t i = 0; i < std::size(protocols_); ++i) {
            // `on_port_forwarded()` may change the ports the next protocol gets
            auto const result = protocols_[i]->pulse(
                { mediator_.advertised_peer_port(),
                  mediator_.local_peer_port(),
                  is_enabled,
                  do_check,
                  mediator_.incoming_peer_address().display_name() });
            states_[i] = result.state;
            renew_time_ = std::max(renew_time_, result.renew_time);

            if (!std::empty(result.local_port) && !std::empty(result.advertised_port)) {
                mediator_.on_port_forwarded(result.advertised_port);
                tr_logAddInfo(
                    fmt::format(
                        "Mapped private port {private_port} to public port {public_port}",
                        fmt::arg("private_port", result.local_port.host()),
                        fmt::arg("public_port", result.advertised_port.host())));
            }
        }

        if (auto const new_state = state(); new_state != old_state) {
            tr_logAddInfo(
                fmt::format(
                    "State changed from '{old_state}' to '{state}'",
                    fmt::arg("old_state", getNatStateStr(old_state)),
                    fmt::arg("state", getNatStateStr(new_state))));
        }
    }

    Mediator& mediator_;

    bool is_enabled_ = false;
    bool is_shutting_down_ = false;
    bool do_port_check_ = false;

    std::vector<Factory> const factories_;
    std::vector<std::unique_ptr<tr_port_forwarding_protocol>> protocols_;
    std::vector<tr_port_forwarding_state> states_; // one per protocol
    time_t renew_time_ = 0;

    std::unique_ptr<tr::Timer> timer_;
};
} // namespace

std::unique_ptr<tr_port_forwarding> tr_port_forwarding::create(Mediator& mediator, std::vector<Factory> factories)
{
    if (std::empty(factories)) {
        factories = { [] { return std::make_unique<NatpmpProtocol>(); }, [] { return std::make_unique<UpnpProtocol>(); } };
    }

    return std::make_unique<tr_port_forwarding_impl>(mediator, std::move(factories));
}
