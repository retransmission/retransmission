// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cmath> // std::fmod()
#include <functional> // std::ranges::greater_equal

#include <gtest/gtest.h>

#include "libtransmission-app/option-ranges.h"

using tr::app::OptionRange;

namespace
{

// so each menu offers its stock values in order, and only values that its limit's spin accepts
template<typename T>
[[nodiscard]] constexpr bool ascend_within(auto const& values, OptionRange<T> const& range) noexcept
{
    return std::ranges::adjacent_find(values, std::ranges::greater_equal{}) == std::ranges::end(values) &&
        std::ranges::all_of(values, [&range](T const value) { return range.min <= value && value <= range.max; });
}

} // namespace

TEST(AppOptionRangesTest, stockSpeedLimitsAscendWithinTheirRange)
{
    EXPECT_TRUE(ascend_within(tr::app::StockSpeedLimits, tr::app::SpeedLimitRange));
}

TEST(AppOptionRangesTest, stockSeedRatioLimitsAscendWithinTheirRange)
{
    EXPECT_TRUE(ascend_within(tr::app::StockSeedRatioLimits, tr::app::SeedRatioLimitRange));
}

// so a ratio spin's arrows land on each of the menu's ratios
TEST(AppOptionRangesTest, stockSeedRatioLimitsAreMultiplesOfTheStep)
{
    for (auto const ratio : tr::app::StockSeedRatioLimits) {
        EXPECT_DOUBLE_EQ(0.0, std::fmod(ratio, tr::app::SeedRatioLimitStep)) << ratio;
    }
}
