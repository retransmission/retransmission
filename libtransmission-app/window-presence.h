// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

namespace tr::app
{

// The main window hides only behind a tray icon that the desktop shows: `tray_shown`.
// Without one the window stays, and closing it quits, as with the tray icon turned off.
// Where it doesn't hide, a client presents it: shown, unminimized, raised and focused.

// At launch, when `asked` to start as a tray icon alone
[[nodiscard]] constexpr bool hides_at_launch(bool const asked, bool const tray_shown) noexcept
{
    return asked && tray_shown;
}

// On a click on the tray icon, or its menu's item that shows the window. `on_screen`: shown,
// though maybe behind other windows; neither minimized nor hidden.
[[nodiscard]] constexpr bool hides_on_tray_activation(bool const on_screen, bool const tray_shown) noexcept
{
    return on_screen && tray_shown;
}

// On the window's close button, or anything else asking the window to close; else the app quits
[[nodiscard]] constexpr bool hides_on_close(bool const tray_shown) noexcept
{
    return tray_shown;
}

} // namespace tr::app
