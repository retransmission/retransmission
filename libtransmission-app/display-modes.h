// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstdint>

namespace tr::app
{
enum class ShowMode : uint8_t {
    ShowAll,
    ShowActive,
    ShowDownloading,
    ShowSeeding,
    ShowPaused,
    ShowFinished,
    ShowVerifying,
    ShowError,
};
inline auto constexpr ShowModeCount = 8U;
inline auto constexpr DefaultShowMode = ShowMode::ShowAll;

// every show mode, in the order a filter bar lists them
inline auto constexpr ShowModes = std::array{
    ShowMode::ShowAll,    ShowMode::ShowActive,   ShowMode::ShowDownloading, ShowMode::ShowSeeding,
    ShowMode::ShowPaused, ShowMode::ShowFinished, ShowMode::ShowVerifying,   ShowMode::ShowError,
};
static_assert(std::size(ShowModes) == ShowModeCount);

enum class SortMode : uint8_t {
    SortByActivity,
    SortByAge,
    SortByEta,
    SortByName,
    SortByProgress,
    SortByQueue,
    SortByRatio,
    SortBySize,
    SortByState,
    SortById,
};
inline auto constexpr SortModeCount = 10U;
inline auto constexpr DefaultSortMode = SortMode::SortByName;

enum class StatsMode : uint8_t {
    TotalRatio,
    TotalTransfer,
    SessionRatio,
    SessionTransfer,
};
inline auto constexpr StatsModeCount = 4U;
inline auto constexpr DefaultStatsMode = StatsMode::TotalRatio;

} // namespace tr::app
