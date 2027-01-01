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

#include <event2/event.h>

#include <fmt/format.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE
#include "libtransmission/log.h"
#include "libtransmission/port-forwarding-natpmp.h"
#include "libtransmission/port-forwarding-upnp.h"
#include "libtransmission/port-forwarding.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils-ev.h"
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
        return {
            .state = result.state,
            .local_port = result.local_port,
            .advertised_port = result.advertised_port,
            .renew_time = natpmp_.renewTime(),
            .has_replied = natpmp_.hasReplied(),
            .reply_socket = natpmp_.replySocket(),
            .resend_wait = natpmp_.resendWait(),
        };
    }

    [[nodiscard]] time_t attempt_secs() const override
    {
        return 8;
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

    [[nodiscard]] time_t attempt_secs() const override
    {
        return 30;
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
        stopForwarding();
    }

    tr_port_forwarding_impl(tr_port_forwarding_impl&&) = delete;
    tr_port_forwarding_impl(tr_port_forwarding_impl const&) = delete;
    tr_port_forwarding_impl& operator=(tr_port_forwarding_impl&&) = delete;
    tr_port_forwarding_impl& operator=(tr_port_forwarding_impl const&) = delete;

    void local_port_changed() override
    {
        if (is_enabled_) {
            startForwarding();
        }
    }

    void protocol_changed() override
    {
        if (!is_enabled_) {
            return;
        }

        if (active_) {
            if (isAllowed(factories_[active_index_].name)) {
                return;
            }

            releaseActive();
        }

        active_index_ = 0;
        startForwarding();
    }

    void set_enabled(bool enabled) override
    {
        is_enabled_ = enabled;

        if (enabled) {
            startForwarding();
        } else {
            stopForwarding();
        }
    }

    [[nodiscard]] bool is_enabled() const noexcept override
    {
        return is_enabled_;
    }

    [[nodiscard]] tr_port_forwarding_state state() const noexcept override
    {
        return state_;
    }

private:
    static constexpr auto MinRetryWait = 8s;
    static constexpr auto MaxRetryWait = 960s;
    static constexpr auto PollWait = 333ms; // for a protocol that gives no `resend_wait`

    void stopTimer()
    {
        timer_.reset();
    }

    void startForwarding()
    {
        retry_wait_ = MinRetryWait;
        attempt_began_at_ = tr_time();
        stopTimer();
        natPulse(false);
        startTimer();
    }

    void stopForwarding()
    {
        tr_logAddTrace("stopped");

        if (active_) {
            releaseActive();
        }

        active_index_ = 0;
        setState(TR_PORT_UNMAPPED);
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
            // check back at `renew_time` to renew the port forwarding,
            // and at least once a minute to see if the router changed
            do_port_check_ = true;
            retry_wait_ = MinRetryWait;
            if (auto const now = tr_time(); renew_time_ > now) {
                timer_->start_single_shot(std::min(std::chrono::seconds{ renew_time_ - now }, 60s));
            } else // ???
            {
                timer_->start_single_shot(1min);
            }
            break;

        case TR_PORT_ERROR:
            // every protocol failed. wait, then start again with the first
            timer_->start_single_shot(retry_wait_);
            retry_wait_ = std::min(retry_wait_ * 2, MaxRetryWait);
            break;

        default:
            // in progress
            timer_->start_single_shot(progress_wait_);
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

    void waitForReply(tr_socket_t socket)
    {
        if (!is_valid_socket(socket)) {
            return;
        }

        reply_event_.reset(
            tr::evhelpers::event_new_pri2(
                mediator_.event_base(),
                static_cast<evutil_socket_t>(socket),
                EV_READ,
                [](evutil_socket_t /*fd*/, short /*what*/, void* vself) {
                    static_cast<tr_port_forwarding_impl*>(vself)->onTimer();
                },
                this));
        event_add(reply_event_.get(), nullptr);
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

        case TR_PORT_ERROR:
            return "Failed";

        default:
            return "???";
        }
    }

    void setState(tr_port_forwarding_state new_state)
    {
        if (auto const old_state = std::exchange(state_, new_state); new_state != old_state) {
            tr_logAddInfo(
                fmt::format(
                    "State changed from '{old_state}' to '{state}'",
                    fmt::arg("old_state", getNatStateStr(old_state)),
                    fmt::arg("state", getNatStateStr(new_state))));
        }
    }

    [[nodiscard]] tr_port_forwarding_protocol::Result pulseActive(bool is_enabled, bool do_check)
    {
        reply_event_.reset(); // the pulse may close the socket
        return active_->pulse(
            { .advertised_port = mediator_.advertised_peer_port(),
              .local_port = mediator_.local_peer_port(),
              .is_enabled = is_enabled,
              .do_port_check = do_check,
              .bindaddr = mediator_.incoming_peer_address().display_name() });
    }

    // whether the port_forwarding_protocol setting lets `name` run.
    // A choice that names no protocol, such as "auto", allows them all
    [[nodiscard]] bool isAllowed(std::string_view name) const
    {
        auto const chosen = mediator_.port_forwarding_protocol();
        return chosen == name ||
            std::ranges::none_of(factories_, [chosen](Factory const& factory) { return factory.name == chosen; });
    }

    // removes the active protocol's mapping
    void releaseActive()
    {
        static_cast<void>(pulseActive(false, false));
        active_.reset();
    }

    void natPulse(bool do_check)
    {
        // the timer may have slept since the last pulse, so a mapping lasts until now
        if (state_ == TR_PORT_MAPPED) {
            attempt_began_at_ = tr_time();
        }

        for (; active_index_ < std::size(factories_); ++active_index_) {
            if (!active_) {
                if (!isAllowed(factories_[active_index_].name)) {
                    continue;
                }

                active_ = factories_[active_index_].create();
                attempt_began_at_ = tr_time();
            }

            auto const result = pulseActive(true, do_check);

            if (result.state == TR_PORT_MAPPED ||
                (result.state != TR_PORT_ERROR &&
                 (result.has_replied || tr_time() - attempt_began_at_ < active_->attempt_secs()))) {
                renew_time_ = result.renew_time;
                progress_wait_ = result.resend_wait > 0ms ? result.resend_wait : PollWait;
                if (!result.has_replied) { // wake up in time for the next protocol's turn
                    auto const attempt_ends_at = attempt_began_at_ + active_->attempt_secs();
                    progress_wait_ = std::min<std::chrono::milliseconds>(
                        progress_wait_,
                        std::chrono::seconds{ attempt_ends_at - tr_time() });
                }

                if (!std::empty(result.local_port) && !std::empty(result.advertised_port)) {
                    mediator_.on_port_forwarded(result.advertised_port);
                    if (state_ != TR_PORT_MAPPED) {
                        tr_logAddInfo(
                            fmt::format(
                                "Mapped private port {private_port} to public port {public_port}",
                                fmt::arg("private_port", result.local_port.host()),
                                fmt::arg("public_port", result.advertised_port.host())));
                    }
                }

                setState(result.state);
                waitForReply(result.reply_socket);
                return;
            }

            releaseActive();
        }

        active_index_ = 0;
        setState(TR_PORT_ERROR);
    }

    Mediator& mediator_;

    bool is_enabled_ = false;
    bool do_port_check_ = false;

    std::vector<Factory> const factories_;
    size_t active_index_ = 0; // into `factories_`
    std::unique_ptr<tr_port_forwarding_protocol> active_; // null while forwarding is off or waits to retry
    time_t attempt_began_at_ = 0; // when `active_` started or last had a mapping, or the port changed
    tr_port_forwarding_state state_ = TR_PORT_UNMAPPED;
    time_t renew_time_ = 0;
    std::chrono::milliseconds progress_wait_ = PollWait;
    std::chrono::seconds retry_wait_ = MinRetryWait;

    std::unique_ptr<tr::Timer> timer_;
    tr::evhelpers::event_unique_ptr reply_event_; // runs while `active_` waits for a reply
};
} // namespace

std::unique_ptr<tr_port_forwarding> tr_port_forwarding::create(Mediator& mediator, std::vector<Factory> factories)
{
    if (std::empty(factories)) {
        factories = { { .name = "natpmp", .create = [] { return std::make_unique<NatpmpProtocol>(); } },
                      { .name = "upnp", .create = [] { return std::make_unique<UpnpProtocol>(); } } };
    }

    return std::make_unique<tr_port_forwarding_impl>(mediator, std::move(factories));
}
