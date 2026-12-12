// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>

namespace tr::app
{

// Where a client's main window is.
enum class WindowState : uint8_t {
    Shown, // on screen, though maybe behind other windows
    Minimized, // minimized to the taskbar or dock
    Hidden, // neither on screen nor on the taskbar
};

// What happens to the main window.
enum class WindowEvent : uint8_t {
    Launch, // the app starts; the state is where it was asked to open, `Hidden` to start in the tray
    TrayActivated, // a click on the tray icon, or its menu's item that shows the window
    CloseRequested, // the window's close button, or anything else asking the window to close
};

// What a client does with its main window.
enum class WindowPresence : uint8_t {
    Present, // shown, unminimized, raised and focused
    HideToTray, // hidden, leaving the tray icon to bring it back
    Quit, // the app quits
};

// The window hides only behind a tray icon that the desktop shows: `tray_shown`.
// Without one, closing the window quits, as it does with the tray icon turned off.
[[nodiscard]] constexpr WindowPresence next_presence(
    WindowState const state,
    WindowEvent const event,
    bool const tray_shown) noexcept
{
    switch (event) {
    case WindowEvent::Launch:
        return state == WindowState::Hidden && tray_shown ? WindowPresence::HideToTray : WindowPresence::Present;
    case WindowEvent::TrayActivated:
        return state == WindowState::Shown && tray_shown ? WindowPresence::HideToTray : WindowPresence::Present;
    case WindowEvent::CloseRequested:
        return tray_shown ? WindowPresence::HideToTray : WindowPresence::Quit;
    }

    return WindowPresence::Present;
}

} // namespace tr::app
