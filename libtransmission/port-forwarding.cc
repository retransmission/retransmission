// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>

#include <fmt/format.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/port-forwarding-natpmp.h"
#include "libtransmission/port-forwarding-upnp.h"
#include "libtransmission/port-forwarding.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils.h" // for _()

struct tr_upnp;

using namespace std::literals;

namespace
{
class tr_port_forwarding_impl final : public tr_port_forwarding
{
public:
    explicit tr_port_forwarding_impl(Mediator& mediator)
        : mediator_{ mediator }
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
        if (!is_enabled_) {
            return;
        }

        stopTimer();
        natPulse(false, is_enabled_);
        startTimer();
    }

    void bind_interface_changing() override
    {
        if (!is_enabled_) {
            return;
        }

        // unmap as set_enabled(false) does, but keep the setting
        stopForwarding();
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
        return std::max(natpmp_state_, upnp_state_);
    }

private:
    void stopTimer()
    {
        timer_.reset();
    }

    void stopForwarding()
    {
        tr_logAddTrace("stopped");
        natPulse(false, false);

        natpmp_.reset();
        natpmp_state_ = TR_PORT_UNMAPPED;

        tr_upnpClose(upnp_);
        upnp_ = nullptr;
        upnp_state_ = TR_PORT_UNMAPPED;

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
            if (auto const now = tr_time(); natpmp_ && natpmp_->renewTime() > now) {
                timer_->start_single_shot(std::chrono::seconds{ natpmp_->renewTime() - now });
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
        natPulse(do_port_check_, is_enabled_);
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

    // `is_enabled` false removes the mappings
    void natPulse(bool const do_check, bool const is_enabled)
    {
        auto const& binding = mediator_.interface_binding();
        auto const is_interface_bound = binding.is_set();

        // NAT-PMP asks one router. Bound, it is the interface's own, and without one there
        // is nobody to ask. The interface can get another router, e.g. on another Wi-Fi
        // network. A change of binding drops natpmp_ in bind_interface_changing().
        if (is_interface_bound) {
            if (auto const gateway = tr_net_interface_gateway(binding);
                gateway && (!natpmp_ || natpmp_->gateway() != *gateway)) {
                natpmp_ = std::make_unique<tr_natpmp>(binding, *gateway);
            }
        } else if (!natpmp_) {
            natpmp_ = std::make_unique<tr_natpmp>();
        }

        if (upnp_ == nullptr) {
            upnp_ = tr_upnpInit();
        }

        auto const old_state = state();

        if (natpmp_) {
            auto const result = natpmp_->pulse(mediator_.local_peer_port(), is_enabled);
            natpmp_state_ = result.state;
            if (!std::empty(result.local_port) && !std::empty(result.advertised_port)) {
                mediator_.on_port_forwarded(result.advertised_port);
                tr_logAddInfo(
                    fmt::format(
                        "Mapped private port {private_port} to public port {public_port}",
                        fmt::arg("private_port", result.local_port.host()),
                        fmt::arg("public_port", result.advertised_port.host())));
            }
        } else {
            natpmp_state_ = TR_PORT_UNMAPPED;
        }

        // Bound, UPnP gets the interface's address, not its name. miniupnpc goes on with the
        // default interface when it can't select the one it was given, but it also binds to an
        // address, and that fails when the address is gone.
        auto const upnp_address = is_interface_bound ? tr_net_interface_ipv4(binding) :
                                                       std::optional{ mediator_.incoming_peer_address() };
        // UPnP runs over a bound interface only while that interface can carry it:
        // - a binding that refuses every peer socket would get a mapping no peer can use
        // - miniupnpc fails discovery at once on an interface without an IPv4 address,
        //   so it would retry on every pulse
        // Until then UPnP sends nothing at all: even an unmap would reach the gateway over
        // whatever other route there is. A mapping it holds is forgotten, so it isn't
        // reported as still forwarded.
        if (upnp_address) {
            upnp_state_ = tr_upnpPulse(
                upnp_,
                mediator_.advertised_peer_port(),
                mediator_.local_peer_port(),
                is_enabled,
                do_check,
                upnp_address->display_name());
        } else if (upnp_state_ == TR_PORT_MAPPED) {
            tr_upnpDiscard(upnp_);
            upnp_ = nullptr;
            upnp_state_ = TR_PORT_UNMAPPED;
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
    bool do_port_check_ = false;

    tr_port_forwarding_state natpmp_state_ = TR_PORT_UNMAPPED;
    tr_port_forwarding_state upnp_state_ = TR_PORT_UNMAPPED;

    tr_upnp* upnp_ = nullptr;
    std::unique_ptr<tr_natpmp> natpmp_;

    std::unique_ptr<tr::Timer> timer_;
};
} // namespace

std::unique_ptr<tr_port_forwarding> tr_port_forwarding::create(Mediator& mediator)
{
    return std::make_unique<tr_port_forwarding_impl>(mediator);
}
