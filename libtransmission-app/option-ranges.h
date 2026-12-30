// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstdint> // uint16_t
#include <limits>

namespace tr::app
{

// What a number option's spin offers, `min` and `max` included. `max` is the most that libtransmission
// stores, so a spin never lowers another client's value; for a wider type it is a round number that fits
// in an `int`, more than anyone sets. Where `min` is 1, a stored 0 shows as 1.
struct OptionRange {
    double min = 0.0;
    double max = 0.0;
    double step = 1.0; // of the spin's arrows
    int decimals = 0;
};

// kB/s, for a torrent's limits and the session's normal and alt-speed limits
inline constexpr auto SpeedLimitRange = OptionRange{ .min = 0, .max = 999'999'999, .step = 5 };

// the step lands on each of `StockSeedRatioLimits`
inline constexpr auto SeedRatioLimitRange = OptionRange{ .min = 0, .max = 999'999'999, .step = 0.25, .decimals = 2 };

// minutes, for a torrent's idle seeding limit and the session's
inline constexpr auto SeedIdleLimitRange = OptionRange{ .min = 1, .max = std::numeric_limits<uint16_t>::max(), .step = 5 };

inline constexpr auto PeerLimitRange = OptionRange{ .min = 1, .max = std::numeric_limits<uint16_t>::max(), .step = 5 };

// how many downloads may run at once; 0 keeps every queued download waiting
inline constexpr auto DownloadQueueSizeRange = OptionRange{ .min = 0, .max = 999'999'999 };

// the minutes without data after which a download stops taking up a place in the queue
inline constexpr auto QueueStalledMinutesRange = OptionRange{ .min = 1, .max = 999'999'999, .step = 5 };

inline constexpr auto PortRange = OptionRange{ .min = 1, .max = std::numeric_limits<uint16_t>::max() };

inline constexpr auto RemoteSessionPortRange = PortRange;

// minutes since midnight, for the alt-speed schedule's start and end
inline constexpr auto ScheduleTimeRange = OptionRange{ .min = 0, .max = (24 * 60) - 1, .step = 15 };

// kB/s, the speeds that the statusbar's speed-limit menus offer
inline constexpr auto StockSpeedLimits = std::array{ 50, 100, 250, 500, 1'000, 2'500, 5'000, 10'000 };

inline constexpr auto StockSeedRatioLimits = std::array{ 0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0 };

} // namespace tr::app
