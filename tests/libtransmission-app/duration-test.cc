// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // int64_t, INT64_MAX, INT64_MIN
#include <ctime> // time_t
#include <limits>

#include <gtest/gtest.h>

#include "libtransmission-app/duration.h"

using tr::app::Duration;
using Unit = Duration::Unit;

TEST(AppDurationTest, picksTheLargestWholeUnit)
{
    EXPECT_EQ((Duration{ .unit = Unit::Seconds, .count = 1 }), Duration::from_seconds(1));
    EXPECT_EQ((Duration{ .unit = Unit::Seconds, .count = 59 }), Duration::from_seconds(59));
    EXPECT_EQ((Duration{ .unit = Unit::Minutes, .count = 1 }), Duration::from_seconds(60));
    EXPECT_EQ((Duration{ .unit = Unit::Minutes, .count = 59 }), Duration::from_seconds(3'599));
    EXPECT_EQ((Duration{ .unit = Unit::Hours, .count = 1 }), Duration::from_seconds(3'600));
    EXPECT_EQ((Duration{ .unit = Unit::Hours, .count = 23 }), Duration::from_seconds(86'399));
    EXPECT_EQ((Duration{ .unit = Unit::Days, .count = 1 }), Duration::from_seconds(86'400));
    EXPECT_EQ((Duration{ .unit = Unit::Days, .count = 400 }), Duration::from_seconds(int64_t{ 400 } * 86'400));
    EXPECT_EQ((Duration{ .unit = Unit::Days, .count = INT64_MAX / 86'400 }), Duration::from_seconds(INT64_MAX));
}

TEST(AppDurationTest, roundsDown)
{
    EXPECT_EQ((Duration{ .unit = Unit::Minutes, .count = 1 }), Duration::from_seconds(119));
    EXPECT_EQ((Duration{ .unit = Unit::Hours, .count = 1 }), Duration::from_seconds(7'199));
    EXPECT_EQ((Duration{ .unit = Unit::Days, .count = 1 }), Duration::from_seconds(172'799));
}

TEST(AppDurationTest, zeroAndNegativeAreZeroSeconds)
{
    auto constexpr Zero = Duration{ .unit = Unit::Seconds, .count = 0 };
    static_assert(Duration::from_seconds(0) == Zero);
    EXPECT_EQ(Zero, Duration::from_seconds(-1));
    EXPECT_EQ(Zero, Duration::from_seconds(-86'400));
    EXPECT_EQ(Zero, Duration::from_seconds(INT64_MIN));
}

TEST(AppDurationTest, secondsBetweenCountsForwardOnly)
{
    using tr::app::seconds_between;

    static_assert(seconds_between(100, 160) == 60);
    EXPECT_EQ(0, seconds_between(160, 100));
    EXPECT_EQ(0, seconds_between(100, 100));
}

TEST(AppDurationTest, secondsBetweenHandlesAnyTimes)
{
    using tr::app::seconds_between;

    auto constexpr Min = std::numeric_limits<time_t>::min();
    auto constexpr Max = std::numeric_limits<time_t>::max();
    EXPECT_EQ(int64_t{ Max } - 1, seconds_between(1, Max));
    EXPECT_EQ(0, seconds_between(Max, Min));
    // the clamp to INT64_MAX applies only where `time_t` is 64 bits
    auto constexpr Widest = sizeof(time_t) < sizeof(int64_t) ? int64_t{ Max } - int64_t{ Min } : INT64_MAX;
    EXPECT_EQ(Widest, seconds_between(Min, Max));
}
