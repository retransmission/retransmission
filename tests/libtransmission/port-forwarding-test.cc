// This file Copyright © Retransmission authors and contributors.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <memory>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/net.h>
#include <libtransmission/port-forwarding.h>

#include "fake-timer.h"
#include "test-fixtures.h"

namespace tr::test
{
namespace
{

constexpr auto LocalPort = tr_port::from_host(51413);

class FakeMediator final : public tr_port_forwarding::Mediator
{
public:
    [[nodiscard]] tr_port advertised_peer_port() const override
    {
        return LocalPort;
    }

    [[nodiscard]] tr_port local_peer_port() const override
    {
        return LocalPort;
    }

    [[nodiscard]] tr_address incoming_peer_address() const override
    {
        return tr_address::any(TR_AF_INET);
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return timer_maker_;
    }

    void on_port_forwarded(tr_port advertised_port) override
    {
        forwarded_ports_.push_back(advertised_port);
    }

    FakeTimerMaker timer_maker_;
    std::vector<tr_port> forwarded_ports_;
};

// what a scripted protocol answers, and what it was asked
struct Script {
    tr_port_forwarding_protocol::Result result = { .state = TR_PORT_UNMAPPED, .local_port = {}, .advertised_port = {} };
    std::vector<tr_port_forwarding_protocol::Request> requests;
};

class ScriptedProtocol final : public tr_port_forwarding_protocol
{
public:
    explicit ScriptedProtocol(Script& script)
        : script_{ script }
    {
    }

    [[nodiscard]] Result pulse(Request const& request) override
    {
        script_.requests.push_back(request);
        return script_.result;
    }

private:
    Script& script_;
};

[[nodiscard]] tr_port_forwarding::Factory scripted(Script& script)
{
    return [&script] {
        return std::make_unique<ScriptedProtocol>(script);
    };
}

using PortForwardingTest = TransmissionTest;

TEST_F(PortForwardingTest, pulsesEveryProtocolWithThePeerPort)
{
    auto mediator = FakeMediator{};
    auto first = Script{};
    auto second = Script{};
    auto const forwarding = tr_port_forwarding::create(mediator, { scripted(first), scripted(second) });

    forwarding->set_enabled(true);
    ASSERT_EQ(1U, std::size(mediator.timer_maker_.timers()));
    mediator.timer_maker_.timers().front()->fire();

    for (auto const* const script : { &first, &second }) {
        ASSERT_EQ(1U, std::size(script->requests));
        EXPECT_EQ(LocalPort, script->requests.front().local_port);
        EXPECT_TRUE(script->requests.front().is_enabled);
    }
}

TEST_F(PortForwardingTest, publishesThePortAProtocolMapped)
{
    static auto constexpr MappedPort = tr_port::from_host(51414);

    auto mediator = FakeMediator{};
    auto script = Script{};
    script.result = { .state = TR_PORT_MAPPED, .local_port = LocalPort, .advertised_port = MappedPort };
    auto const forwarding = tr_port_forwarding::create(mediator, { scripted(script) });

    forwarding->set_enabled(true);
    ASSERT_EQ(1U, std::size(mediator.timer_maker_.timers()));
    mediator.timer_maker_.timers().front()->fire();

    EXPECT_EQ(std::vector{ MappedPort }, mediator.forwarded_ports_);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding->state());
}

} // namespace
} // namespace tr::test
