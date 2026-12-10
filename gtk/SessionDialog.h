// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/builder.h>
#include <gtkmm/dialog.h>
#include <gtkmm/window.h>

#include <glibmm/refptr.h>

#include <memory>

namespace tr::app
{
class Prefs;
class Session;
} // namespace tr::app

// Picks the session to run: an embedded one, or a daemon's.
class SessionDialog : public Gtk::Dialog
{
public:
    SessionDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Gtk::Window& parent,
        tr::app::Session& core,
        tr::app::Prefs const& prefs);
    SessionDialog(SessionDialog&&) = delete;
    SessionDialog(SessionDialog const&) = delete;
    SessionDialog& operator=(SessionDialog&&) = delete;
    SessionDialog& operator=(SessionDialog const&) = delete;
    ~SessionDialog() override;

    [[nodiscard]] static std::unique_ptr<SessionDialog> create(
        Gtk::Window& parent,
        tr::app::Session& core,
        tr::app::Prefs const& prefs);

    // Says that a local session can't start while another program uses its config dir.
    void show_config_dir_busy() const;

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
