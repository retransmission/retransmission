// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/builder.h>
#include <gtkmm/window.h>

#include <glibmm/refptr.h>

#include <memory>

namespace tr::app
{
class Prefs;
} // namespace tr::app

class MessageLogWindow : public Gtk::Window
{
public:
    MessageLogWindow(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Gtk::Window& parent,
        tr::app::Prefs& prefs);
    MessageLogWindow(MessageLogWindow&&) = delete;
    MessageLogWindow(MessageLogWindow const&) = delete;
    MessageLogWindow& operator=(MessageLogWindow&&) = delete;
    MessageLogWindow& operator=(MessageLogWindow const&) = delete;
    ~MessageLogWindow() override;

    [[nodiscard]] static std::unique_ptr<MessageLogWindow> create(Gtk::Window& parent, tr::app::Prefs& prefs);

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
