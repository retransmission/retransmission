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
class Session;
} // namespace tr::app

class StatsDialog : public Gtk::Dialog
{
public:
    StatsDialog(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Gtk::Window& parent,
        tr::app::Session& core);
    StatsDialog(StatsDialog&&) = delete;
    StatsDialog(StatsDialog const&) = delete;
    StatsDialog& operator=(StatsDialog&&) = delete;
    StatsDialog& operator=(StatsDialog const&) = delete;
    ~StatsDialog() override;

    [[nodiscard]] static std::unique_ptr<StatsDialog> create(Gtk::Window& parent, tr::app::Session& core);

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
