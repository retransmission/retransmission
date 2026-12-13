// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <type_traits> // std::is_same_v
#include <vector>

#include <gtest/gtest.h>

#include "libtransmission-app/sum.h"

namespace
{

struct Item {
    [[nodiscard]] constexpr uint32_t count() const noexcept
    {
        return count_;
    }

    uint32_t count_ = 0;
};

} // namespace

TEST(SumTest, noItemsSumToZero)
{
    auto const items = std::vector<Item const*>{};

    EXPECT_EQ(tr::app::sum(items, &Item::count), 0U);
}

TEST(SumTest, totalsWhatTheGetterYields)
{
    auto const a = Item{ 1 };
    auto const b = Item{ 2 };
    auto const c = Item{ 3 };
    auto const items = std::vector{ &a, &b, &c };

    auto const total = tr::app::sum(items, &Item::count);

    static_assert(std::is_same_v<decltype(total), uint32_t const>);
    EXPECT_EQ(total, 6U);
}

TEST(SumTest, acceptsAnyCallable)
{
    auto const a = Item{ 3 };
    auto const b = Item{ 5 };
    auto const items = std::vector{ &a, &b };

    EXPECT_EQ(tr::app::sum(items, [](Item const& item) { return item.count() * 2U; }), 16U);
}
