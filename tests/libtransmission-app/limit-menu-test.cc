// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/values.h>

#include "libtransmission-app/limit-menu.h"
#include "libtransmission-app/option-ranges.h"

#include "test-fixtures.h"
#include "test-prefs.h"

using tr::app::LimitMenu;
using tr::Values::Speed;

namespace
{

struct MenuCase {
    LimitMenu menu;
    tr_quark limit_key;
    tr_quark limited_key;
};

constexpr auto SpeedCases = std::to_array<MenuCase>({
    { .menu = tr::app::DownloadSpeedLimitMenu,
      .limit_key = TR_KEY_speed_limit_down,
      .limited_key = TR_KEY_speed_limit_down_enabled },
    { .menu = tr::app::UploadSpeedLimitMenu, .limit_key = TR_KEY_speed_limit_up, .limited_key = TR_KEY_speed_limit_up_enabled },
});

constexpr auto RatioCase = MenuCase{
    .menu = tr::app::SeedRatioLimitMenu,
    .limit_key = TR_KEY_seed_ratio_limit,
    .limited_key = TR_KEY_seed_ratio_limited,
};

constexpr auto MenuCases = std::array{ SpeedCases[0], SpeedCases[1], RatioCase };

// Chooses the stock limit at `stock_index`, turns it on or off, then forgets those changes.
void set_up(TestPrefs& prefs, LimitMenu const& menu, size_t const stock_index, bool const limited)
{
    menu.choose_stock(prefs, stock_index);
    menu.set_limited(prefs, limited);
    prefs.clear_changed();
}

} // namespace

using LimitMenuTest = TransmissionTest;

TEST_F(LimitMenuTest, choosingAStockLimitSetsItThenTurnsItOn)
{
    for (auto const& [menu, limit_key, limited_key] : MenuCases) {
        SCOPED_TRACE(tr_quark_get_string_view(limit_key));
        auto prefs = TestPrefs{};
        set_up(prefs, menu, 0U, false);

        menu.choose_stock(prefs, 1U);

        EXPECT_EQ(menu.limit_text(prefs), menu.stock_texts()[1]);
        EXPECT_TRUE(menu.is_limited(prefs));
        EXPECT_EQ(prefs.changed_keys(), (std::vector{ limit_key, limited_key }));
    }
}

TEST_F(LimitMenuTest, choosingTheCurrentLimitTurnsItOn)
{
    for (auto const& [menu, limit_key, limited_key] : MenuCases) {
        SCOPED_TRACE(tr_quark_get_string_view(limit_key));
        auto prefs = TestPrefs{};
        set_up(prefs, menu, 1U, false);

        menu.choose_stock(prefs, 1U);

        EXPECT_TRUE(menu.is_limited(prefs));
        EXPECT_EQ(prefs.changed_keys(), std::vector{ limited_key });
    }
}

// The on item turns on the limit as it is when chosen, and the off item turns it off.
TEST_F(LimitMenuTest, turningTheLimitOnOrOffKeepsItsValue)
{
    for (auto const& [menu, limit_key, limited_key] : MenuCases) {
        for (auto const limited : { false, true }) {
            SCOPED_TRACE(tr_quark_get_string_view(limit_key));
            SCOPED_TRACE(limited);
            auto prefs = TestPrefs{};
            set_up(prefs, menu, 1U, !limited);

            menu.set_limited(prefs, limited);

            EXPECT_EQ(menu.limit_text(prefs), menu.stock_texts()[1]);
            EXPECT_EQ(menu.is_limited(prefs), limited);
            EXPECT_EQ(prefs.changed_keys(), std::vector{ limited_key });
        }
    }
}

TEST_F(LimitMenuTest, choosingAnIndexPastTheStockLimitsDoesNothing)
{
    for (auto const& [menu, limit_key, limited_key] : MenuCases) {
        SCOPED_TRACE(tr_quark_get_string_view(limit_key));
        auto prefs = TestPrefs{};
        set_up(prefs, menu, 1U, false);

        menu.choose_stock(prefs, std::size(menu.stock_texts()));
        menu.choose_stock(prefs, std::numeric_limits<size_t>::max());

        EXPECT_EQ(menu.limit_text(prefs), menu.stock_texts()[1]);
        EXPECT_FALSE(menu.is_limited(prefs));
        EXPECT_TRUE(std::empty(prefs.changed_keys()));
    }
}

// The on item and the checked item follow the prefs, whoever set them.
TEST_F(LimitMenuTest, readsTheCurrentLimit)
{
    for (auto const& [menu, limit_key, limited_key] : SpeedCases) {
        SCOPED_TRACE(tr_quark_get_string_view(limit_key));
        auto prefs = TestPrefs{};
        auto const limit = Speed{ 123, Speed::Units::KByps };
        prefs.set(limit_key, limit);
        prefs.set(limited_key, true);

        EXPECT_EQ(menu.limit_text(prefs), limit.to_string());
        EXPECT_TRUE(menu.is_limited(prefs));

        prefs.set(limited_key, false);
        EXPECT_FALSE(menu.is_limited(prefs));
    }

    auto prefs = TestPrefs{};
    prefs.set(RatioCase.limit_key, 1.25);
    prefs.set(RatioCase.limited_key, true);

    EXPECT_EQ(RatioCase.menu.limit_text(prefs), tr::Values::Ratio::from_double(1.25).to_string());
    EXPECT_TRUE(RatioCase.menu.is_limited(prefs));
}

TEST_F(LimitMenuTest, stockItemsSetTheStockLimits)
{
    for (auto const& [menu, limit_key, limited_key] : SpeedCases) {
        SCOPED_TRACE(tr_quark_get_string_view(limit_key));
        auto const texts = menu.stock_texts();
        ASSERT_EQ(std::size(texts), std::size(tr::app::StockSpeedLimits));

        for (size_t i = 0; i < std::size(texts); ++i) {
            auto const expected = Speed{ tr::app::StockSpeedLimits[i], Speed::Units::KByps };
            auto prefs = TestPrefs{};

            menu.choose_stock(prefs, i);

            EXPECT_EQ(prefs.get<Speed>(limit_key), expected);
            EXPECT_EQ(texts[i], expected.to_string());
        }
    }

    auto const texts = RatioCase.menu.stock_texts();
    ASSERT_EQ(std::size(texts), std::size(tr::app::StockSeedRatioLimits));

    for (size_t i = 0; i < std::size(texts); ++i) {
        auto const expected = tr::app::StockSeedRatioLimits[i];
        auto prefs = TestPrefs{};

        RatioCase.menu.choose_stock(prefs, i);

        EXPECT_EQ(prefs.get<double>(RatioCase.limit_key), expected);
        EXPECT_EQ(texts[i], tr::Values::Ratio::from_double(expected).to_string());
    }
}
