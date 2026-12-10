// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <gtest/gtest.h>

#include "libtransmission-app/window-presence.h"

using tr::app::hides_at_launch;
using tr::app::hides_on_close;
using tr::app::hides_on_tray_activation;

TEST(AppWindowPresenceTest, launchesHiddenOnlyBehindAShownTray)
{
    EXPECT_TRUE(hides_at_launch(true, true));
    EXPECT_FALSE(hides_at_launch(true, false));
    EXPECT_FALSE(hides_at_launch(false, true));
    EXPECT_FALSE(hides_at_launch(false, false));
}

// a minimized or hidden window is presented
TEST(AppWindowPresenceTest, trayActivationHidesOnlyAnOnScreenWindowBehindAShownTray)
{
    EXPECT_TRUE(hides_on_tray_activation(true, true));
    EXPECT_FALSE(hides_on_tray_activation(false, true));
    EXPECT_FALSE(hides_on_tray_activation(true, false));
    EXPECT_FALSE(hides_on_tray_activation(false, false));
}

TEST(AppWindowPresenceTest, closingHidesOnlyBehindAShownTray)
{
    EXPECT_TRUE(hides_on_close(true));
    EXPECT_FALSE(hides_on_close(false));
}
