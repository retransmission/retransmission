// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "SorterBase.hh"
#include "SortListModel.h"

#if !GTKMM_CHECK_VERSION(4, 0, 0)
#include "Utils.h"

#include <sigc++/adaptors/hide.h>
#include <sigc++/functors/mem_fun.h>

#include <iterator>
#endif

#if GTKMM_CHECK_VERSION(4, 0, 0)

template<typename ItemT>
SortListModel<ItemT>::SortListModel(Glib::RefPtr<Gio::ListModel> const& model, Glib::RefPtr<SorterType> const& sorter)
    : Gtk::SortListModel(model, sorter)
{
}

#else

template<typename ItemT>
SortListModel<ItemT>::SortListModel(Glib::RefPtr<Gio::ListModel> const& model, Glib::RefPtr<SorterType> const& sorter)
    : Gtk::ListStore(ItemT::get_columns())
    , model_(model)
    , sorter_(sorter)
{
    sort();
    set_sort_column(DEFAULT_SORT_COLUMN_ID, Gtk::SORT_ASCENDING);
    sorter_->signal_changed().connect(sigc::hide(sigc::mem_fun(*this, &SortListModel::sort)));

    on_items_changed(0U, 0U, model_->get_n_items());
    model_->signal_items_changed().connect(sigc::mem_fun(*this, &SortListModel::on_items_changed));
}

template<typename ItemT>
void SortListModel<ItemT>::sort()
{
    static auto const& self_col = ItemT::get_columns().self;

    // setting it sorts the rows
    set_default_sort_func([sorter_ptr = sorter_.get()](const_iterator const& lhs, const_iterator const& rhs) {
        return sorter_ptr->compare(*lhs->get_value(self_col), *rhs->get_value(self_col));
    });
}

template<typename ItemT>
void SortListModel<ItemT>::item_changed(guint const position)
{
    auto const& row = rows_[position];
    row_changed(get_path(row), row);
}

template<typename ItemT>
void SortListModel<ItemT>::on_items_changed(guint const position, guint const removed, guint const added)
{
    static auto const& self_col = ItemT::get_columns().self;

    auto const old_rows = std::next(rows_.begin(), position);
    for (auto row = old_rows; row != std::next(old_rows, removed); ++row) {
        erase(*row);
    }
    rows_.erase(old_rows, std::next(old_rows, removed));

    // add many, then sort once
    if (added > 1U) {
        set_sort_column(GTK_TREE_SORTABLE_UNSORTED_SORT_COLUMN_ID, Gtk::SORT_ASCENDING);
    }

    auto new_rows = std::vector<Gtk::TreeModel::iterator>{};
    new_rows.reserve(added);
    for (auto i = 0U; i < added; ++i) {
        // filled as it is inserted, since the sort and the filter read a row as soon as it appears
        auto self = Glib::Value<ItemT*>{};
        self.init(self_col.type());
        self.set(gtr_ptr_dynamic_cast<ItemT>(model_->get_object(position + i)).get());
        auto column = self_col.index();
        auto iter = GtkTreeIter{};
        gtk_list_store_insert_with_valuesv(gobj(), &iter, -1, &column, self.gobj(), 1);
        new_rows.emplace_back(GTK_TREE_MODEL(gobj()), &iter);
    }
    rows_.insert(std::next(rows_.begin(), position), new_rows.begin(), new_rows.end());

    if (added > 1U) {
        set_sort_column(DEFAULT_SORT_COLUMN_ID, Gtk::SORT_ASCENDING);
    }
}

#endif

template<typename ItemT>
Glib::RefPtr<SortListModel<ItemT>> SortListModel<ItemT>::create(
    Glib::RefPtr<Gio::ListModel> const& model,
    Glib::RefPtr<SorterType> const& sorter)
{
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    return Glib::make_refptr_for_instance(new SortListModel(model, sorter));
}
