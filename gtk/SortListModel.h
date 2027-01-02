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
#include <gtkmm/liststore.h>
#include <gtkmm/treemodel.h>

#include <vector>
#endif

template<typename ItemT>
class SorterBase;

template<typename ItemT>
class SortListModel : public IF_GTKMM4(Gtk::SortListModel, Gtk::ListStore)
{
public:
    using SorterType = SorterBase<ItemT>;

public:
    SortListModel(Glib::RefPtr<Gio::ListModel> const& model, Glib::RefPtr<SorterType> const& sorter);

#if !GTKMM_CHECK_VERSION(4, 0, 0)
    // redraws the row of the item at `position` in the model
    void item_changed(guint position);
#endif

    [[nodiscard]] static Glib::RefPtr<SortListModel<ItemT>> create(
        Glib::RefPtr<Gio::ListModel> const& model,
        Glib::RefPtr<SorterType> const& sorter);

private:
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    // GTK 3's views read a TreeModel, so this is a ListStore whose rows follow `model_`'s items
    void on_items_changed(guint position, guint removed, guint added);
    void sort();

    Glib::RefPtr<Gio::ListModel> const model_;
    Glib::RefPtr<SorterType> const sorter_;
    std::vector<Gtk::TreeModel::iterator> rows_; // by position in `model_`; a sort keeps them valid
#endif
};
