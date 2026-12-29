// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "GtkCompat.h"

#include <giomm/listmodel.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/sortlistmodel.h>
#else
#include <gtkmm/treemodelsort.h>

#include <sigc++/connection.h>

#include <vector>
#endif

template<typename ItemT>
class SorterBase;

template<typename ItemT>
class SortListModel : public IF_GTKMM4(Gtk::SortListModel, Gtk::TreeModelSort)
{
public:
    using SorterType = SorterBase<ItemT>;

public:
    SortListModel(Glib::RefPtr<Gio::ListModel> const& model, Glib::RefPtr<SorterType> const& sorter);

#if !GTKMM_CHECK_VERSION(4, 0, 0)
    ~SortListModel() override;

    SortListModel(SortListModel const& other) = delete;
    SortListModel(SortListModel&& other) = delete;
    SortListModel operator=(SortListModel const& other) = delete;
    SortListModel operator=(SortListModel&& other) = delete;
#endif

    [[nodiscard]] static Glib::RefPtr<SortListModel<ItemT>> create(
        Glib::RefPtr<Gio::ListModel> const& model,
        Glib::RefPtr<SorterType> const& sorter);

private:
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    // GTK 3's views read a TreeModel, so the sorted model is a ListStore whose rows follow `model_`'s items
    void follow();

    Glib::RefPtr<Gio::ListModel> model_;
    Glib::RefPtr<SorterType> sorter_;
    std::vector<sigc::connection> row_tags_; // each row's item's changed signal, in row order
    sigc::connection items_changed_tag_;
    sigc::connection signal_changed_tag_;
#endif
};
