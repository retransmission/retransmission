// This file Copyright © Retransmission authors and contributors.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <chrono>
#include <ctime>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include <event2/event.h>
#include <event2/util.h>

#include <gtest/gtest.h>

#include <libtransmission/net.h>
#include <libtransmission/port-forwarding.h>
#include <libtransmission/utils-ev.h>
#include <libtransmission/utils.h> // tr_time(), tr_timeUpdate()

#include "fake-timer.h"
#include "test-fixtures.h"

using namespace std::literals;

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
        return local_port_;
    }

    [[nodiscard]] tr_address incoming_peer_address() const override
    {
        return tr_address::any(TR_AF_INET);
    }

    [[nodiscard]] std::string_view port_forwarding_protocol() const override
    {
        return protocol_;
    }

    [[nodiscard]] struct event_base* event_base() override
    {
        return event_base_.get();
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return timer_maker_;
    }

    void on_port_forwarded(tr_port advertised_port) override
    {
        forwarded_ports_.push_back(advertised_port);
    }

    tr_port local_port_ = LocalPort;
    std::string_view protocol_ = "auto";
    tr::evhelpers::evbase_unique_ptr event_base_{ event_base_new() };
    FakeTimerMaker timer_maker_;
    std::vector<tr_port> forwarded_ports_;
};

// what a scripted protocol answers, and what it was asked
struct Script {
    tr_port_forwarding_protocol::Result result = { .state = TR_PORT_UNMAPPED, .local_port = {}, .advertised_port = {} };
    std::vector<tr_port_forwarding_protocol::Request> requests;
    time_t attempt_secs = 8;
    int created = 0;
    int destroyed = 0;
};

class ScriptedProtocol final : public tr_port_forwarding_protocol
{
public:
    explicit ScriptedProtocol(Script& script)
        : script_{ script }
    {
        ++script_.created;
    }

    ScriptedProtocol(ScriptedProtocol&&) = delete;
    ScriptedProtocol(ScriptedProtocol const&) = delete;
    ScriptedProtocol& operator=(ScriptedProtocol&&) = delete;
    ScriptedProtocol& operator=(ScriptedProtocol const&) = delete;

    ~ScriptedProtocol() override
    {
        ++script_.destroyed;
    }

    [[nodiscard]] Result pulse(Request const& request) override
    {
        script_.requests.push_back(request);
        return script_.result;
    }

    [[nodiscard]] time_t attempt_secs() const override
    {
        return script_.attempt_secs;
    }

private:
    Script& script_;
};

[[nodiscard]] tr_port_forwarding::Factory scripted(std::string_view name, Script& script)
{
    return { .name = name, .create = [&script] { return std::make_unique<ScriptedProtocol>(script); } };
}

// a socket that becomes readable when the test says so
class PendingReply
{
public:
    PendingReply()
    {
        EXPECT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, std::data(sockets_)));
    }

    ~PendingReply()
    {
        evutil_closesocket(sockets_[0]);
        evutil_closesocket(sockets_[1]);
    }

    PendingReply(PendingReply&&) = delete;
    PendingReply(PendingReply const&) = delete;
    PendingReply& operator=(PendingReply&&) = delete;
    PendingReply& operator=(PendingReply const&) = delete;

    [[nodiscard]] tr_socket_t socket() const noexcept
    {
        return static_cast<tr_socket_t>(sockets_[0]);
    }

    void arrive() const
    {
        EXPECT_EQ(1, send(sockets_[1], "x", 1, 0));
    }

private:
    std::array<evutil_socket_t, 2> sockets_ = {};
};

class PortForwardingTest : public TransmissionTest
{
protected:
    void SetUp() override
    {
        TransmissionTest::SetUp();
        saved_time_ = tr_time();
        tr_timeUpdate(std::time(nullptr));
        second_.attempt_secs = 30;
    }

    void TearDown() override
    {
        tr_timeUpdate(saved_time_);
        TransmissionTest::TearDown();
    }

    // the running timer is the newest one
    [[nodiscard]] FakeTimer& timer() const
    {
        return *mediator_.timer_maker_.timers().back();
    }

    void runEvents() const
    {
        event_base_loop(mediator_.event_base_.get(), EVLOOP_NONBLOCK);
    }

    void fireAfter(time_t secs) const
    {
        tr_timeUpdate(tr_time() + secs);
        timer().fire();
    }

    static void expectReleased(Script const& script)
    {
        ASSERT_FALSE(std::empty(script.requests));
        EXPECT_FALSE(script.requests.back().is_enabled);
        EXPECT_EQ(script.created, script.destroyed);
    }

    void expectHandOverAfterEightSeconds() const
    {
        fireAfter(7);
        EXPECT_EQ(0, first_.destroyed);
        EXPECT_EQ(0, second_.created);

        fireAfter(1);
        expectReleased(first_);
        EXPECT_EQ(1, second_.created);
    }

    // `action` must end a wait that has grown past the first 8 seconds
    void expectStartsTheRoundNow(std::function<void()> const& action)
    {
        first_.result = Error;
        second_.result = Error;
        forwarding_->set_enabled(true);
        timer().fire();
        timer().fire();
        ASSERT_LT(8s, timer().interval());

        auto const created = first_.created;
        action();

        EXPECT_EQ(created + 1, first_.created);
        EXPECT_TRUE(timer().isRunning());
        EXPECT_EQ(8s, timer().interval());
    }

    static constexpr auto Error = tr_port_forwarding_protocol::Result{ .state = TR_PORT_ERROR,
                                                                       .local_port = {},
                                                                       .advertised_port = {} };
    static constexpr auto Mapping = tr_port_forwarding_protocol::Result{ .state = TR_PORT_MAPPING,
                                                                         .local_port = {},
                                                                         .advertised_port = {} };
    static constexpr auto Mapped = tr_port_forwarding_protocol::Result{ .state = TR_PORT_MAPPED,
                                                                        .local_port = {},
                                                                        .advertised_port = {} };

    time_t saved_time_ = {};
    FakeMediator mediator_;
    Script first_;
    Script second_;
    std::unique_ptr<tr_port_forwarding> forwarding_ = tr_port_forwarding::create(
        mediator_,
        { scripted("natpmp", first_), scripted("upnp", second_) });
};

TEST_F(PortForwardingTest, runsOnlyTheFirstWhileItMaps)
{
    first_.result = Mapped;
    forwarding_->set_enabled(true);

    for (int i = 0; i < 100; ++i) {
        fireAfter(60);
    }

    EXPECT_EQ(1, first_.created);
    EXPECT_EQ(0, first_.destroyed);
    EXPECT_EQ(0, second_.created);
    ASSERT_FALSE(std::empty(first_.requests));
    EXPECT_EQ(LocalPort, first_.requests.back().local_port);
    EXPECT_TRUE(first_.requests.back().is_enabled);
}

TEST_F(PortForwardingTest, handsOverAtOnceOnAnError)
{
    first_.result = Mapping;
    second_.result = Mapping;
    forwarding_->set_enabled(true);
    timer().fire();
    ASSERT_EQ(0, second_.created);

    first_.result = Error;
    timer().fire();

    expectReleased(first_);
    ASSERT_FALSE(std::empty(second_.requests));
    EXPECT_TRUE(second_.requests.back().is_enabled);
    EXPECT_EQ(TR_PORT_MAPPING, forwarding_->state());
}

TEST_F(PortForwardingTest, handsOverAfterTheAttemptTime)
{
    first_.result = Mapping;
    forwarding_->set_enabled(true);
    timer().fire();

    expectHandOverAfterEightSeconds();

    // UPnP reports "unmapped" while it looks for the router
    fireAfter(29);
    EXPECT_EQ(0, second_.destroyed);
    EXPECT_EQ(TR_PORT_UNMAPPED, forwarding_->state());

    fireAfter(1);
    expectReleased(second_);
    EXPECT_EQ(TR_PORT_ERROR, forwarding_->state());
}

TEST_F(PortForwardingTest, keepsAProtocolThatMapsAfterTwoSeconds)
{
    first_.result = Mapping;
    forwarding_->set_enabled(true);
    timer().fire();

    first_.result = Mapped;
    fireAfter(2);
    fireAfter(60);

    EXPECT_EQ(0, first_.destroyed);
    EXPECT_EQ(0, second_.created);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, keepsASlowProtocolWhoseRouterReplied)
{
    first_.result = Mapping;
    first_.result.has_replied = true;
    forwarding_->set_enabled(true);

    for (int i = 0; i < 10; ++i) {
        fireAfter(60);
    }
    EXPECT_EQ(0, first_.destroyed);
    EXPECT_EQ(0, second_.created);

    first_.result.state = TR_PORT_ERROR;
    timer().fire();
    expectReleased(first_);
    EXPECT_EQ(1, second_.created);
}

TEST_F(PortForwardingTest, sleepsUntilTheRenewTimeButAtMostAMinute)
{
    first_.result = Mapped;
    first_.result.renew_time = tr_time() + 90;
    forwarding_->set_enabled(true);

    EXPECT_TRUE(timer().isRunning());
    EXPECT_EQ(60s, timer().interval());

    fireAfter(60);
    EXPECT_EQ(30s, timer().interval());
}

TEST_F(PortForwardingTest, pulsesWhenTheReplyArrives)
{
    auto const reply = PendingReply{};
    first_.result = Mapping;
    first_.result.reply_socket = reply.socket();
    forwarding_->set_enabled(true);
    runEvents();
    EXPECT_EQ(1U, std::size(first_.requests)); // nothing to read yet

    first_.result = Mapped;
    reply.arrive();
    runEvents();

    EXPECT_EQ(2U, std::size(first_.requests));
    EXPECT_EQ(TR_PORT_MAPPED, forwarding_->state());
    EXPECT_EQ(1min, timer().interval());
}

TEST_F(PortForwardingTest, sleepsUntilTheResendButAtMostTheAttemptTime)
{
    first_.result = Mapping;
    first_.result.resend_wait = 500ms;
    forwarding_->set_enabled(true);
    EXPECT_EQ(500ms, timer().interval());

    first_.result.resend_wait = 8s;
    fireAfter(7);
    EXPECT_EQ(1s, timer().interval());

    first_.result.has_replied = true; // no time limit
    timer().fire();
    EXPECT_EQ(8s, timer().interval());
}

TEST_F(PortForwardingTest, offIgnoresALateReply)
{
    auto const reply = PendingReply{};
    first_.result = Mapping;
    first_.result.reply_socket = reply.socket();
    forwarding_->set_enabled(true);
    forwarding_->set_enabled(false);
    auto const n_requests = std::size(first_.requests);

    reply.arrive();
    runEvents();

    EXPECT_EQ(n_requests, std::size(first_.requests));
    EXPECT_EQ(TR_PORT_UNMAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, givesARenewalTheWholeAttemptTime)
{
    first_.result = Mapped;
    first_.result.renew_time = tr_time() + 1800;
    forwarding_->set_enabled(true);
    timer().fire();

    first_.result = Mapping;
    fireAfter(1800);
    expectHandOverAfterEightSeconds();
}

TEST_F(PortForwardingTest, releasesTheFirstBeforeTheSecondWhenARenewalIsRefused)
{
    auto second = scripted("upnp", second_);
    second.create = [this, create = second.create] {
        expectReleased(first_);
        return create();
    };
    forwarding_ = tr_port_forwarding::create(mediator_, { scripted("natpmp", first_), second });
    first_.result = Mapped;
    second_.result = Mapped;
    forwarding_->set_enabled(true);
    timer().fire();
    ASSERT_EQ(0, second_.created);

    first_.result = Error;
    fireAfter(60);

    EXPECT_EQ(1, second_.created);
    EXPECT_EQ(1, first_.created);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, waitsAndDoublesWhenAllFail)
{
    first_.result = Error;
    second_.result = Error;
    forwarding_->set_enabled(true);

    auto rounds = 1;
    for (auto const wait : { 8s, 16s, 32s, 64s, 128s, 256s, 512s, 960s, 960s }) {
        EXPECT_EQ(TR_PORT_ERROR, forwarding_->state());
        EXPECT_EQ(rounds, first_.created);
        expectReleased(first_);
        expectReleased(second_);
        EXPECT_TRUE(timer().isRunning());
        EXPECT_EQ(wait, timer().interval());
        fireAfter(wait.count());
        ++rounds;
    }
}

TEST_F(PortForwardingTest, aMappingResetsTheWait)
{
    first_.result = Error;
    second_.result = Error;
    forwarding_->set_enabled(true);
    timer().fire();
    ASSERT_LT(8s, timer().interval());

    first_.result = Mapped;
    timer().fire();
    ASSERT_EQ(TR_PORT_MAPPED, forwarding_->state());

    first_.result = Error;
    timer().fire();
    EXPECT_EQ(8s, timer().interval());
}

TEST_F(PortForwardingTest, portChangeStartsTheRoundNow)
{
    expectStartsTheRoundNow([this] { forwarding_->local_port_changed(); });
}

TEST_F(PortForwardingTest, forwardingOnStartsTheRoundNow)
{
    expectStartsTheRoundNow([this] { forwarding_->set_enabled(true); });
}

TEST_F(PortForwardingTest, startsTheRoundNowWhenTheChoiceChangesInBackOff)
{
    expectStartsTheRoundNow([this] {
        mediator_.protocol_ = "natpmp";
        forwarding_->protocol_changed();
    });
}

TEST_F(PortForwardingTest, ignoresANewChoiceWhileOff)
{
    mediator_.protocol_ = "upnp";
    forwarding_->protocol_changed();

    EXPECT_EQ(0, first_.created);
    EXPECT_EQ(0, second_.created);
    EXPECT_TRUE(std::empty(mediator_.timer_maker_.timers()));
}

TEST_F(PortForwardingTest, portChangePulsesOnlyTheActiveOne)
{
    static auto constexpr NewPort = tr_port::from_host(51500);

    first_.result = Error;
    second_.result = Mapped;
    forwarding_->set_enabled(true);
    timer().fire();
    auto const n_first = std::size(first_.requests);

    mediator_.local_port_ = NewPort;
    forwarding_->local_port_changed();

    EXPECT_EQ(n_first, std::size(first_.requests));
    EXPECT_EQ(1, first_.created);
    EXPECT_EQ(1, second_.created);
    EXPECT_EQ(0, second_.destroyed);
    EXPECT_EQ(NewPort, second_.requests.back().local_port);
    EXPECT_TRUE(second_.requests.back().is_enabled);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, portChangeRestartsTheAttemptTime)
{
    first_.result = Mapping;
    forwarding_->set_enabled(true);
    fireAfter(7);

    forwarding_->local_port_changed();
    expectHandOverAfterEightSeconds();
}

TEST_F(PortForwardingTest, offReleasesTheActiveOne)
{
    first_.result = Mapped;
    forwarding_->set_enabled(true);
    timer().fire();
    ASSERT_EQ(TR_PORT_MAPPED, forwarding_->state());

    forwarding_->set_enabled(false);

    expectReleased(first_);
    EXPECT_EQ(0, second_.created);
    EXPECT_EQ(TR_PORT_UNMAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, onAfterOffStartsWithTheFirst)
{
    first_.result = Error;
    second_.result = Mapped;
    forwarding_->set_enabled(true);
    ASSERT_EQ(1, second_.created);

    forwarding_->set_enabled(false);
    first_.result = Mapped;
    forwarding_->set_enabled(true);

    EXPECT_EQ(2, first_.created);
    EXPECT_EQ(1, second_.created);
}

TEST_F(PortForwardingTest, offDuringTheWaitLeavesNoTimer)
{
    first_.result = Error;
    second_.result = Error;
    forwarding_->set_enabled(true);
    timer().fire();
    ASSERT_EQ(TR_PORT_ERROR, forwarding_->state());
    auto const created = first_.created;

    auto const alive = timer().watch();
    ASSERT_FALSE(alive.expired());
    forwarding_->set_enabled(false);

    EXPECT_EQ(TR_PORT_UNMAPPED, forwarding_->state());
    EXPECT_TRUE(alive.expired());
    EXPECT_EQ(created, first_.created);
}

TEST_F(PortForwardingTest, shutdownReleasesAProtocolThatIsNotMapped)
{
    first_.result = Error;
    forwarding_->set_enabled(true);
    timer().fire();
    ASSERT_EQ(1, second_.created);

    forwarding_.reset();

    expectReleased(second_);
}

TEST_F(PortForwardingTest, publishesThePortAProtocolMapped)
{
    static auto constexpr MappedPort = tr_port::from_host(51414);

    auto mediator = FakeMediator{};
    auto script = Script{};
    script.result = { .state = TR_PORT_MAPPED, .local_port = LocalPort, .advertised_port = MappedPort };
    auto const forwarding = tr_port_forwarding::create(mediator, { scripted("natpmp", script) });

    forwarding->set_enabled(true);

    EXPECT_EQ(std::vector{ MappedPort }, mediator.forwarded_ports_);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding->state());
}

TEST_F(PortForwardingTest, runsOnlyTheNamedProtocol)
{
    mediator_.protocol_ = "upnp";
    second_.result = Mapped;
    forwarding_->set_enabled(true);
    timer().fire();

    EXPECT_EQ(0, first_.created);
    EXPECT_EQ(1, second_.created);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, doesNotHandOverFromANamedProtocol)
{
    mediator_.protocol_ = "natpmp";
    first_.result = Error;
    forwarding_->set_enabled(true);

    EXPECT_EQ(TR_PORT_ERROR, forwarding_->state());
    EXPECT_EQ(8s, timer().interval());

    fireAfter(8);
    EXPECT_EQ(2, first_.created);
    EXPECT_EQ(0, second_.created);
}

TEST_F(PortForwardingTest, keepsTheActiveProtocolThatTheNewChoiceAllows)
{
    first_.result = Mapped;
    forwarding_->set_enabled(true);

    mediator_.protocol_ = "natpmp";
    forwarding_->protocol_changed();

    EXPECT_EQ(1, first_.created);
    EXPECT_EQ(0, first_.destroyed);
    EXPECT_EQ(0, second_.created);
}

TEST_F(PortForwardingTest, releasesTheActiveProtocolThatTheNewChoiceForbids)
{
    first_.result = Mapped;
    second_.result = Mapped;
    forwarding_->set_enabled(true);

    mediator_.protocol_ = "upnp";
    forwarding_->protocol_changed();

    expectReleased(first_);
    EXPECT_EQ(1, second_.created);
    EXPECT_EQ(TR_PORT_MAPPED, forwarding_->state());
}

TEST_F(PortForwardingTest, takesAnUnknownChoiceAsAuto)
{
    mediator_.protocol_ = "igd";
    first_.result = Error;
    second_.result = Mapped;
    forwarding_->set_enabled(true);

    EXPECT_EQ(1, first_.created);
    EXPECT_EQ(1, second_.created);
}

} // namespace
} // namespace tr::test
