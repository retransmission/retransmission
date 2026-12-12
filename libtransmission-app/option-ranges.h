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

// The values that a limit's spin box offers, inclusive. Each spans what
// libtransmission stores, so a spin never clamps a value that another client
// or the session's settings file set; where libtransmission stores a wider
// type, the range stops at a round number that fits in an `int`.
template<typename T>
struct OptionRange {
    T min;
    T max;
};

// kB/s, for a torrent's limits and the session's normal and alt-speed limits
inline constexpr auto SpeedLimitRange = OptionRange<int>{ .min = 0, .max = 999'999'999 };

// for a torrent's seed ratio limit and the session's
inline constexpr auto SeedRatioLimitRange = OptionRange<double>{ .min = 0.0, .max = 999'999'999.0 };

// the step of a seed ratio limit spin's arrows, which land on each of `StockSeedRatioLimits`
inline constexpr auto SeedRatioLimitStep = 0.25;

// minutes, for a torrent's idle seeding limit and the session's
inline constexpr auto SeedIdleLimitRange = OptionRange<int>{ .min = 1, .max = std::numeric_limits<uint16_t>::max() };

// for a torrent's peer limit and the session's per-torrent and global limits
inline constexpr auto PeerLimitRange = OptionRange<int>{ .min = 1, .max = std::numeric_limits<uint16_t>::max() };

// how many downloads may run at once; 0 keeps every queued download waiting
inline constexpr auto DownloadQueueSizeRange = OptionRange<int>{ .min = 0, .max = 999'999'999 };

// the minutes without data after which a download stops taking up a place in the queue
inline constexpr auto QueueStalledMinutesRange = OptionRange<int>{ .min = 1, .max = 999'999'999 };

// a TCP or UDP port, e.g. one to listen on
inline constexpr auto PortRange = OptionRange<int>{ .min = 1, .max = std::numeric_limits<uint16_t>::max() };

// for the port of the daemon that a connection dialog connects to
inline constexpr auto RemoteSessionPortRange = PortRange;

// kB/s, the speeds that the statusbar's speed-limit menus offer
inline constexpr auto StockSpeedLimits = std::array{ 50, 100, 250, 500, 1'000, 2'500, 5'000, 10'000 };

// the ratios that the statusbar's seed-ratio menu offers
inline constexpr auto StockSeedRatioLimits = std::array{ 0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0 };

} // namespace tr::app
