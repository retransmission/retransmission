// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include "libtransmission/quark.h"

#include "libtransmission-app/free-space.h"

#include "../libtransmission/fake-timer.h"
#include "mock-rpc-server.h"
#include "session-fixtures.h"

namespace
{

using namespace std::literals;
using tr::app::FreeSpace;
using Status = FreeSpace::Status;
using tr::test::FakeTimerMaker;

class AppFreeSpaceTest : public EmbeddedRpcSessionTest<>
{
protected:
    [[nodiscard]] tr::test::FakeTimer const& timer() const noexcept
    {
        return *timer_maker_.timers().front();
    }

    // pumps until `free_space`'s status is no longer `Asking`
    [[nodiscard]] bool answered(FreeSpace const& free_space)
    {
        return loop_.pump_until([&free_space] { return free_space.status() != Status::Asking; });
    }

    [[nodiscard]] std::string missing_dir() const
    {
        return fmt::format("{:s}/no-such-dir", sandbox_dir());
    }

    FakeTimerMaker timer_maker_;
};

TEST_F(AppFreeSpaceTest, startsIdleAndAsksNothingWithoutAPath)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    EXPECT_EQ(Status::Idle, free_space.status());

    free_space.set_path({});
    EXPECT_EQ(Status::Idle, free_space.status());
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_FALSE(timer().isRunning());
}

TEST_F(AppFreeSpaceTest, asksWhenThePathIsSetThenAgainAfterAnInterval)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    auto n_changed = 0;
    auto const tag = free_space.changed.connect_scoped([&n_changed] { ++n_changed; });

    free_space.set_path(sandbox_dir());
    EXPECT_EQ(Status::Asking, free_space.status());
    EXPECT_EQ(sandbox_dir(), free_space.path());
    EXPECT_EQ(1, n_changed);

    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Known, free_space.status());
    EXPECT_GT(free_space.bytes(), 0U);
    EXPECT_EQ(2, n_changed);
    EXPECT_TRUE(timer().isRunning());
    EXPECT_FALSE(timer().is_repeating());
    EXPECT_EQ(std::chrono::milliseconds{ FreeSpace::Interval }, timer().interval());

    // a refresh asks without going back to `Asking`
    auto const n_starts = timer().startCount();
    timer().fire();
    EXPECT_FALSE(timer().isRunning());
    EXPECT_EQ(Status::Known, free_space.status());
    ASSERT_TRUE(loop_.pump_until([this, n_starts] { return timer().startCount() > n_starts; }));
    EXPECT_EQ(Status::Known, free_space.status());
}

TEST_F(AppFreeSpaceTest, theSamePathAsksNothingNew)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    free_space.set_path(sandbox_dir());
    ASSERT_TRUE(answered(free_space));

    auto const n_starts = timer().startCount();
    free_space.set_path(sandbox_dir());
    EXPECT_EQ(Status::Known, free_space.status());
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ(n_starts, timer().startCount());
}

TEST_F(AppFreeSpaceTest, aPathTheSessionCantMeasureFails)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };

    free_space.set_path(missing_dir());
    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Failed, free_space.status());
    EXPECT_EQ(0U, free_space.bytes());
    EXPECT_TRUE(timer().isRunning()); // it may turn up

    free_space.set_path("relative/path");
    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Failed, free_space.status());
}

// The answer about a path the caller has since replaced is dropped.
TEST_F(AppFreeSpaceTest, aNewPathDropsTheOldPathsAnswer)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    auto statuses = std::vector<Status>{};
    auto const tag = free_space.changed.connect_scoped([&] { statuses.push_back(free_space.status()); });

    free_space.set_path(missing_dir());
    free_space.set_path(sandbox_dir());
    loop_.drain();

    EXPECT_EQ((std::vector{ Status::Asking, Status::Known }), statuses);
}

// Stopping the session cancels any timer or request in flight, clears the state,
// and keeps set_path() idle until a new source arrives.
TEST_F(AppFreeSpaceTest, aStopClearsStateAndPausesAskingUntilANewSource)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    free_space.set_path(sandbox_dir());
    ASSERT_TRUE(answered(free_space));
    ASSERT_TRUE(timer().isRunning());

    session_.stop();
    EXPECT_EQ(Status::Idle, free_space.status());
    EXPECT_EQ(0U, free_space.bytes());
    EXPECT_FALSE(timer().isRunning());

    // changing the path while stopped remembers it without polling or failing
    free_space.set_path(missing_dir());
    EXPECT_EQ(Status::Idle, free_space.status());
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ(Status::Idle, free_space.status());
    EXPECT_FALSE(timer().isRunning());

    // once a source returns, it asks about the latest path at once
    free_space.set_path(sandbox_dir());
    rpc_.start(core_);
    session_.source_changed();
    EXPECT_EQ(Status::Asking, free_space.status());
    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Known, free_space.status());
    EXPECT_TRUE(timer().isRunning());
}

TEST_F(AppFreeSpaceTest, aReconnectAsksAgain)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    free_space.set_path(sandbox_dir());
    ASSERT_TRUE(answered(free_space));
    ASSERT_EQ(Status::Known, free_space.status());

    session_.reconnected();
    EXPECT_EQ(Status::Asking, free_space.status());
    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Known, free_space.status());
}

struct RemoteSession : SessionUnderTest<> {
    explicit RemoteSession(MockRpcServer const& server)
    {
        prefs_.set(TR_KEY_remote_session_enabled, true);
        prefs_.set(TR_KEY_remote_session_host, std::string{ "127.0.0.1" });
        prefs_.set(TR_KEY_remote_session_port, static_cast<int>(server.port()));
        session_.start();
    }

    [[nodiscard]] tr::test::FakeTimer const& timer() const noexcept
    {
        return *timer_maker_.timers().front();
    }

    [[nodiscard]] bool answered(FreeSpace const& free_space)
    {
        return loop_.pump_until([&free_space] { return free_space.status() != Status::Asking; });
    }

    FakeTimerMaker timer_maker_;
};

// TransmissionTest's suite setup brings up networking (Winsock on Windows) before MockRpcServer binds.
class AppFreeSpaceRemoteTest : public TransmissionTest
{
};

// A real remote restart answers the in-flight request via RpcClient::stop() and drops the late reply,
// asks the restarted session at once, and keeps polling.
TEST_F(AppFreeSpaceRemoteTest, aRestartDropsTheStaleReplyAndResumesPolling)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true,
                                 /*require_auth=*/false,
                                 R"({"jsonrpc":"2.0","id":1,"result":{"size_bytes":123456}})" };
    auto remote = RemoteSession{ server };

    auto stale_landed = false;
    auto free_space = FreeSpace{ remote.session_, remote.timer_maker_ };
    free_space.set_path("/downloads");
    remote.session_.send(TR_KEY_session_stats, {}, [&stale_landed](tr::app::RpcResponse const& response) {
        EXPECT_FALSE(response.success());
        stale_landed = true;
    });
    EXPECT_EQ(Status::Asking, free_space.status());

    remote.session_.restart();
    EXPECT_EQ(Status::Asking, free_space.status());
    ASSERT_TRUE(remote.answered(free_space));
    ASSERT_TRUE(remote.loop_.pump_until([&stale_landed] { return stale_landed; }));
    remote.loop_.drain();
    EXPECT_EQ(Status::Known, free_space.status());
    EXPECT_EQ(uint64_t{ 123456U }, free_space.bytes());
    EXPECT_TRUE(remote.timer().isRunning());
}

TEST_F(AppFreeSpaceRemoteTest, zeroBytesFreeIsKnown)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true,
                                 /*require_auth=*/false,
                                 R"({"jsonrpc":"2.0","id":1,"result":{"size_bytes":0}})" };
    auto remote = RemoteSession{ server };

    auto free_space = FreeSpace{ remote.session_, remote.timer_maker_ };
    free_space.set_path("/full");
    ASSERT_TRUE(remote.answered(free_space));
    EXPECT_EQ(Status::Known, free_space.status());
    EXPECT_EQ(0U, free_space.bytes());
    EXPECT_TRUE(remote.timer().isRunning());
}

// `changed` runs last, so a slot may safely clear or change the path.
TEST_F(AppFreeSpaceTest, changedSlotCanClearOrChangeThePath)
{
    {
        auto free_space = FreeSpace{ session_, timer_maker_ };
        auto const tag = free_space.changed.connect_scoped([&free_space] {
            if (free_space.status() == Status::Known) {
                free_space.set_path({});
            }
        });
        free_space.set_path(sandbox_dir());
        ASSERT_TRUE(loop_.pump_until([&free_space] { return free_space.status() == Status::Idle; }));
        EXPECT_FALSE(timer().isRunning());
    }

    {
        auto free_space = FreeSpace{ session_, timer_maker_ };
        auto stops_after_slot = -1;
        auto const tag = free_space.changed.connect_scoped([this, &free_space, &stops_after_slot] {
            if (free_space.status() == Status::Asking && free_space.path() != sandbox_dir()) {
                free_space.set_path(sandbox_dir());
                stops_after_slot = timer_maker_.timers().back()->stopCount();
            }
        });
        free_space.set_path(missing_dir());
        EXPECT_EQ(stops_after_slot, timer_maker_.timers().back()->stopCount());
        loop_.drain();
        EXPECT_EQ(Status::Known, free_space.status());
        EXPECT_EQ(sandbox_dir(), free_space.path());
    }
}

TEST_F(AppFreeSpaceTest, aNewSourceAsksAgain)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    free_space.set_path(sandbox_dir());
    ASSERT_TRUE(answered(free_space));

    session_.source_changed();
    EXPECT_EQ(Status::Asking, free_space.status());
    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Known, free_space.status());
}

// for ASan: the reply must not reach the destroyed object
TEST_F(AppFreeSpaceTest, aReplyAfterDestructionDoesNothing)
{
    {
        auto free_space = FreeSpace{ session_, timer_maker_ };
        free_space.set_path(sandbox_dir());
    }

    loop_.drain();
}

} // namespace
