// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <gtkmm/builder.h>
#include <gtkmm/scrolledwindow.h>

#include <glibmm/refptr.h>
#include <glibmm/ustring.h>

#include <memory>

namespace tr::app
{
class FileTreeController;
} // namespace tr::app

// A view of a `tr::app::FileTreeController`: the details dialog's Files tab, or an add dialog's files
class FileList : public Gtk::ScrolledWindow
{
public:
    FileList(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::ustring const& view_name,
        tr::app::FileTreeController& files);
    FileList(FileList&&) = delete;
    FileList(FileList const&) = delete;
    FileList& operator=(FileList&&) = delete;
    FileList& operator=(FileList const&) = delete;
    ~FileList() override;

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
