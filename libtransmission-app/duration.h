// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm> // std::min()
#include <cstdint> // int64_t, uint64_t, uint8_t
#include <ctime> // time_t
#include <limits>

namespace tr::app
{

// A span of time in its largest whole unit, rounded down: 5,400 seconds is 1 hour.
// Each client maps `unit` to its own plural phrase, and words a count of 0 like any other: "0 seconds left".
struct Duration {
    enum class Unit : uint8_t { Seconds, Minutes, Hours, Days };

    // A negative `seconds` counts as zero.
    [[nodiscard]] static constexpr Duration from_seconds(int64_t const seconds) noexcept
    {
        auto constexpr SecondsPerMinute = int64_t{ 60 };
        auto constexpr SecondsPerHour = int64_t{ 60 } * SecondsPerMinute;
        auto constexpr SecondsPerDay = int64_t{ 24 } * SecondsPerHour;

        if (seconds >= SecondsPerDay) {
            return { .unit = Unit::Days, .count = seconds / SecondsPerDay };
        }

        if (seconds >= SecondsPerHour) {
            return { .unit = Unit::Hours, .count = seconds / SecondsPerHour };
        }

        if (seconds >= SecondsPerMinute) {
            return { .unit = Unit::Minutes, .count = seconds / SecondsPerMinute };
        }

        return { .unit = Unit::Seconds, .count = seconds > 0 ? seconds : 0 };
    }

    Unit unit = Unit::Seconds;
    int64_t count = 0;

    [[nodiscard]] constexpr bool operator==(Duration const&) const noexcept = default;
};

// The seconds from `from` to `to`, or 0 if `to` is not later.
// Defined for any two times, such as a daemon's tracker times against the client's clock.
[[nodiscard]] constexpr int64_t seconds_between(time_t const from, time_t const to) noexcept
{
    if (to <= from) {
        return 0;
    }

    // unsigned subtraction can't overflow, and `to > from` makes it the true difference
    auto const seconds = static_cast<uint64_t>(to) - static_cast<uint64_t>(from);
    return static_cast<int64_t>(std::min(seconds, uint64_t{ std::numeric_limits<int64_t>::max() }));
}

} // namespace tr::app
