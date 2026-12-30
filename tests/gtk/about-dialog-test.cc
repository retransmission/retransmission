// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <optional>
#include <string_view>

#include <gtest/gtest.h>

#include <libtransmission/macros.h>
#include <libtransmission/version.h>

#include "AboutDialog.h"

using namespace std::literals;

TEST(GtkAboutDialogTest, titleMarkupShowsAppAndVersionWithoutRemoteVersion)
{
    auto constexpr Expected = "<span size='x-large' weight='bold'>" TR_PROJ_APPNAME_TITLECASE " " LONG_VERSION_STRING
                              "</span>"sv;
    EXPECT_EQ(Expected, AboutDialog::title_markup(std::nullopt));
    EXPECT_EQ(Expected, AboutDialog::title_markup(""sv));
}

TEST(GtkAboutDialogTest, titleMarkupShowsClientAndServerVersionsForRemoteSession)
{
    auto constexpr Expected = "<span size='x-large' weight='bold'>" TR_PROJ_APPNAME_TITLECASE
                              "</span>\nClient: " LONG_VERSION_STRING "\nServer: 4.1.0 (abc1234)"sv;
    EXPECT_EQ(Expected, AboutDialog::title_markup("4.1.0 (abc1234)"sv));
}

TEST(GtkAboutDialogTest, titleMarkupEscapesSpecialCharactersInServerVersion)
{
    auto const markup = AboutDialog::title_markup("4.1.0 <rc&1>"sv);
    EXPECT_TRUE(markup.contains("\nServer: 4.1.0 &lt;rc&amp;1&gt;")) << markup;
}
