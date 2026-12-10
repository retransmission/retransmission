// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/window.h>

#include <glibmm/refptr.h>

#include <memory>
#include <string>

namespace tr::app
{
class Session;
struct TransferStats;
} // namespace tr::app

class SystemTrayIcon
{
public:
    SystemTrayIcon(Gtk::Window& main_window, tr::app::Session& core);
    SystemTrayIcon(SystemTrayIcon&&) = delete;
    SystemTrayIcon(SystemTrayIcon const&) = delete;
    SystemTrayIcon& operator=(SystemTrayIcon&&) = delete;
    SystemTrayIcon& operator=(SystemTrayIcon const&) = delete;
    ~SystemTrayIcon();

    // paints the tooltip for `stats`
    void refresh(tr::app::TransferStats const& stats);

    // Whether the desktop shows the icon, so that clicking it can bring back a hidden window.
    [[nodiscard]] bool is_shown() const;

    // While the session closes: says `message` where the tray can, and offers nothing to do.
    void set_shutting_down(std::string const& message);

    [[nodiscard]] static bool is_available();
    [[nodiscard]] static std::unique_ptr<SystemTrayIcon> create(Gtk::Window& main_window, tr::app::Session& core);

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
