// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "GtkCompat.h"

#include <gtkmm/box.h>
#include <gtkmm/builder.h>
#include <gtkmm/treemodel.h>

#include <giomm/listmodel.h>

#include <glibmm/extraclassinit.h>
#include <glibmm/refptr.h>

#include <sigc++/signal.h>

#include <memory>

namespace tr::app
{
class Prefs;
} // namespace tr::app

class TorrentListModel;

class FilterBarExtraInit : public Glib::ExtraClassInit
{
public:
    FilterBarExtraInit();

private:
    static void class_init(void* klass, void* user_data);
    static void instance_init(GTypeInstance* instance, void* klass);
};

class FilterBar
    : public FilterBarExtraInit
    , public Gtk::Box
{
public:
    using Model = IF_GTKMM4(Gio::ListModel, Gtk::TreeModel);

public:
    FilterBar();
    FilterBar(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        TorrentListModel& model,
        tr::app::Prefs& prefs);
    FilterBar(FilterBar&&) = delete;
    FilterBar(FilterBar const&) = delete;
    FilterBar& operator=(FilterBar&&) = delete;
    FilterBar& operator=(FilterBar const&) = delete;
    ~FilterBar() override;

    [[nodiscard]] Glib::RefPtr<Model> get_filter_model() const;

    // shows every torrent
    void clear();

    // with the number of torrents that pass the filter, when that or the total may have changed
    [[nodiscard]] sigc::signal<void(guint)>& signal_visible_count_changed();

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
