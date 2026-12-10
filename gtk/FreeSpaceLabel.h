// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/builder.h>
#include <gtkmm/label.h>

#include <glibmm/refptr.h>

#include <memory>
#include <string_view>

namespace tr::app
{
class Session;
} // namespace tr::app

class FreeSpaceLabel : public Gtk::Label
{
public:
    explicit FreeSpaceLabel(tr::app::Session& core, std::string_view dir = {});
    FreeSpaceLabel(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        tr::app::Session& core,
        std::string_view dir = {});
    FreeSpaceLabel(FreeSpaceLabel&&) = delete;
    FreeSpaceLabel(FreeSpaceLabel const&) = delete;
    FreeSpaceLabel& operator=(FreeSpaceLabel&&) = delete;
    FreeSpaceLabel& operator=(FreeSpaceLabel const&) = delete;
    ~FreeSpaceLabel() override;

    void set_dir(std::string_view dir);

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
