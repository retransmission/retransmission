// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include "libtransmission-app/free-space.h"

#include "../libtransmission/fake-timer.h"
#include "test-fixtures.h"

namespace
{

using namespace std::literals;
using tr::app::FreeSpace;
using Status = FreeSpace::Status;
using tr::test::FakeTimerMaker;

class AppFreeSpaceTest : public EmbeddedRpcSessionTest<>
{
protected:
    [[nodiscard]] tr::test::FakeTimer const& timer() const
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
    EXPECT_GT(free_space.bytes(), 0);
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
    EXPECT_EQ(0, free_space.bytes());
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

// A restart stops the session while a request is in flight; its reply is dropped,
// and the new session is asked at once, so the asking carries on.
TEST_F(AppFreeSpaceTest, aStopPausesTheAskingUntilANewSource)
{
    auto free_space = FreeSpace{ session_, timer_maker_ };
    free_space.set_path(sandbox_dir());

    session_.stopped();
    EXPECT_FALSE(timer().isRunning());
    loop_.drain();
    EXPECT_EQ(Status::Asking, free_space.status());
    EXPECT_FALSE(timer().isRunning());

    session_.source_changed();
    EXPECT_EQ(Status::Asking, free_space.status());
    ASSERT_TRUE(answered(free_space));
    EXPECT_EQ(Status::Known, free_space.status());
    EXPECT_TRUE(timer().isRunning());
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
