// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <gtest/gtest.h>

#include "libtransmission-app/window-presence.h"

using tr::app::next_presence;
using tr::app::WindowEvent;
using tr::app::WindowPresence;
using tr::app::WindowState;

TEST(AppWindowPresenceTest, launchesHiddenOnlyBehindAShownTray)
{
    EXPECT_EQ(WindowPresence::HideToTray, next_presence(WindowState::Hidden, WindowEvent::Launch, true));
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Hidden, WindowEvent::Launch, false));
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Shown, WindowEvent::Launch, true));
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Shown, WindowEvent::Launch, false));
}

TEST(AppWindowPresenceTest, trayActivationHidesAShownWindow)
{
    EXPECT_EQ(WindowPresence::HideToTray, next_presence(WindowState::Shown, WindowEvent::TrayActivated, true));
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Hidden, WindowEvent::TrayActivated, true));
}

TEST(AppWindowPresenceTest, trayActivationPresentsAMinimizedWindow)
{
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Minimized, WindowEvent::TrayActivated, true));
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Minimized, WindowEvent::TrayActivated, false));
}

TEST(AppWindowPresenceTest, trayActivationNeverHidesWithoutAShownTray)
{
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Shown, WindowEvent::TrayActivated, false));
    EXPECT_EQ(WindowPresence::Present, next_presence(WindowState::Hidden, WindowEvent::TrayActivated, false));
}

TEST(AppWindowPresenceTest, closingHidesToAShownTray)
{
    EXPECT_EQ(WindowPresence::HideToTray, next_presence(WindowState::Shown, WindowEvent::CloseRequested, true));
    EXPECT_EQ(WindowPresence::HideToTray, next_presence(WindowState::Minimized, WindowEvent::CloseRequested, true));
}

TEST(AppWindowPresenceTest, closingQuitsWithoutAShownTray)
{
    EXPECT_EQ(WindowPresence::Quit, next_presence(WindowState::Shown, WindowEvent::CloseRequested, false));
    EXPECT_EQ(WindowPresence::Quit, next_presence(WindowState::Minimized, WindowEvent::CloseRequested, false));
}
