// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <atomic>
#include <chrono>
#include <cstddef> // size_t
#include <memory>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include <libtransmission/net.h>
#define LIBTRANSMISSION_PORT_FORWARDING_MODULE
#include <libtransmission/port-forwarding-upnp.h>
#include <libtransmission/port-forwarding.h>
#include <libtransmission/transmission.h>

#include "fake-timer.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
#ifdef __APPLE__
auto constexpr LoopbackInterface = "lo0";
#else
auto constexpr LoopbackInterface = "lo";
#endif

class FakeMediator final : public tr_port_forwarding::Mediator
{
public:
    explicit FakeMediator(tr_interface_binding binding)
        : binding_{ std::move(binding) }
    {
    }

    [[nodiscard]] tr_port advertised_peer_port() const override
    {
        ++n_upnp_pulses;
        return tr_port::from_host(51413);
    }

    [[nodiscard]] tr_port local_peer_port() const override
    {
        return tr_port::from_host(51413);
    }

    [[nodiscard]] tr_address incoming_peer_address() const override
    {
        return tr_address::any(TR_AF_INET);
    }

    [[nodiscard]] tr_interface_binding const& interface_binding() const override
    {
        return binding_;
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return timer_maker_;
    }

    void on_port_forwarded(tr_port /*advertised_port*/) override
    {
    }

    mutable size_t n_upnp_pulses = 0U; // only UPnP asks for the advertised port

private:
    tr_interface_binding const binding_;
    FakeTimerMaker timer_maker_;
};
} // namespace

// miniupnpc can't bind its sockets to an interface, so its packets could leave by another one.
TEST(PortForwardingTest, runsNoUpnpWhileAnInterfaceIsBound)
{
    // loopback has no router, so NAT-PMP sends nothing either
    auto mediator = FakeMediator{ { .kind = tr_interface_binding::Kind::Interface, .name = LoopbackInterface, .index = 1U } };
    auto const port_forwarding = tr_port_forwarding::create(mediator);
    port_forwarding->set_enabled(true);
    port_forwarding->local_port_changed();

    EXPECT_EQ(0U, mediator.n_upnp_pulses);
    EXPECT_TRUE(port_forwarding->is_enabled());
    EXPECT_EQ(TR_PORT_UNMAPPED, port_forwarding->state());
}

// A change of binding calls this, so that the search doesn't go on over the default route.
TEST(PortForwardingTest, stopDiscoveryWaitsForTheSearchAndStartsNoOther)
{
    struct Searches {
        std::atomic<size_t> started = 0U;
        std::atomic<size_t> ended = 0U;
    };
    auto const searches = std::make_shared<Searches>();

    // finds nothing, so the discovery would go on with the next device type
    auto* const upnp = tr_upnpInit([searches](char const* /*device_type*/, char const* /*bindaddr*/) -> UPNPDev* {
        ++searches->started;
        std::this_thread::sleep_for(200ms);
        ++searches->ended;
        return nullptr;
    });
    auto const port = tr_port::from_host(51413);
    EXPECT_EQ(TR_PORT_UNMAPPED, tr_upnpPulse(upnp, port, port, true, false, {}));
    ASSERT_TRUE(waitFor([&searches] { return searches->started == 1U; }, 5s));

    tr_upnpStopDiscovery(upnp);
    EXPECT_EQ(searches->started, searches->ended);
    auto const n_searches = searches->started.load();
    EXPECT_LT(n_searches, 4U); // a whole discovery has 4

    std::this_thread::sleep_for(500ms);
    EXPECT_EQ(n_searches, searches->started);

    tr_upnpClose(upnp);
}
} // namespace tr::test
