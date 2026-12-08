// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <optional>

#include <gtest/gtest.h>

#include "libtransmission-app/option-field.h"

using tr::app::OptionField;
using tr::app::OptionNumber;

namespace
{

constexpr auto Mixed = OptionNumber<int>{ .value = 25, .mixed = true };
constexpr auto Uniform = OptionNumber<int>{ .value = 25, .mixed = false };

[[nodiscard]] constexpr OptionField<int> showing(OptionNumber<int> const& number) noexcept
{
    auto field = OptionField<int>{};
    field.show(number);
    return field;
}

} // namespace

TEST(AppOptionFieldTest, showsMixedTorrentsAsBlankOverTheFirstOnesValue)
{
    auto const field = showing(Mixed);

    EXPECT_TRUE(field.mixed());
    EXPECT_EQ(25, field.value()) << "the arrows step from the first torrent's value";
}

TEST(AppOptionFieldTest, showReportsWhetherTheFieldChanged)
{
    auto field = showing(Mixed);

    EXPECT_FALSE(field.show(Mixed)) << "a refresh with nothing new leaves the user's typing alone";
    EXPECT_TRUE(field.show(Uniform));
    EXPECT_FALSE(field.mixed());
    EXPECT_TRUE(field.show({ .value = 30, .mixed = false }));
    EXPECT_EQ(30, field.value());
}

TEST(AppOptionFieldTest, anUntouchedFieldSendsNothing)
{
    auto uniform = showing(Uniform);
    EXPECT_EQ(std::nullopt, uniform.commit(25));

    // a blank field holds the first torrent's value, which the others don't share
    auto mixed = showing(Mixed);
    EXPECT_EQ(std::nullopt, mixed.commit(std::nullopt));
    EXPECT_TRUE(mixed.mixed());
}

TEST(AppOptionFieldTest, anEmptiedFieldSendsNothingAndKeepsItsValue)
{
    auto field = showing(Uniform);

    EXPECT_EQ(std::nullopt, field.commit(std::nullopt));
    EXPECT_EQ(25, field.value());
    EXPECT_FALSE(field.mixed());
}

TEST(AppOptionFieldTest, aChangedValueIsSent)
{
    auto field = showing(Uniform);

    EXPECT_EQ(30, field.commit(30));
    EXPECT_EQ(30, field.value());
    EXPECT_EQ(std::nullopt, field.commit(30)) << "the field now holds it";
}

TEST(AppOptionFieldTest, anyEditOfABlankFieldIsSentToEveryTorrent)
{
    auto typed = showing(Mixed);
    EXPECT_EQ(25, typed.commit(25)) << "the torrents differ, so the first one's value is news to the rest";
    EXPECT_FALSE(typed.mixed());

    auto stepped = showing(Mixed);
    EXPECT_EQ(30, stepped.commit(30));
    EXPECT_FALSE(stepped.mixed());
}

TEST(AppOptionFieldTest, theSessionsAnswerToAnEditIsNothingNew)
{
    auto field = showing(Mixed);
    ASSERT_EQ(30, field.commit(30));

    EXPECT_FALSE(field.show({ .value = 30, .mixed = false }));
}

TEST(AppOptionFieldTest, aFieldThatShowsNoTorrentsSendsNothing)
{
    auto field = OptionField<int>{};

    EXPECT_EQ(std::nullopt, field.commit(1)) << "a spin's starting value is no edit of the torrents' number";
    EXPECT_FALSE(field.mixed());
}

TEST(AppOptionFieldTest, comparesDoublesExactly)
{
    auto field = OptionField<double>{};
    field.show({ .value = 1.5, .mixed = false });

    EXPECT_EQ(std::nullopt, field.commit(1.5));
    EXPECT_EQ(1.505, field.commit(1.505));
}
