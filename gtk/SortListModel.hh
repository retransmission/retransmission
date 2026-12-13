// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "SorterBase.hh"
#include "SortListModel.h"

#if !GTKMM_CHECK_VERSION(4, 0, 0)
#include "Utils.h"

#include <gtkmm/liststore.h>

#include <algorithm>
#include <iterator>
#endif

template<typename ItemT>
SortListModel<ItemT>::SortListModel(Glib::RefPtr<Gio::ListModel> const& model, Glib::RefPtr<SorterType> const& sorter)
#if GTKMM_CHECK_VERSION(4, 0, 0)
    : Gtk::SortListModel(model, sorter)
{
}
#else
    : Gtk::TreeModelSort(Gtk::ListStore::create(ItemT::get_columns()))
{
    follow(model);

    static auto const& self_col = ItemT::get_columns().self;

    auto const sort_func = [sorter](const_iterator const& lhs, const_iterator const& rhs) {
        auto const* const lhs_self = lhs->get_value(self_col);
        auto const* const rhs_self = rhs->get_value(self_col);

        if (lhs_self == nullptr && rhs_self == nullptr) {
            g_return_val_if_reached(0);
        }

        g_return_val_if_fail(lhs_self != nullptr, -1);
        g_return_val_if_fail(rhs_self != nullptr, 1);

        return sorter->compare(*lhs_self, *rhs_self);
    };

    set_default_sort_func(sort_func);

    signal_changed_tag_ = sorter->signal_changed().connect(
        [this, sort_func](auto /*changes*/) { set_default_sort_func(sort_func); });
}

template<typename ItemT>
SortListModel<ItemT>::~SortListModel()
{
    signal_changed_tag_.disconnect();
    items_changed_tag_.disconnect();
    std::ranges::for_each(row_tags_, &sigc::connection::disconnect);
}

template<typename ItemT>
void SortListModel<ItemT>::follow(Glib::RefPtr<Gio::ListModel> const& model)
{
    auto const on_items_changed = [this, model = model.get()](guint position, guint removed, guint added) {
        static auto const& columns = ItemT::get_columns();
        auto const store = gtr_ptr_static_cast<Gtk::ListStore>(get_model());

        auto const tags = std::next(row_tags_.begin(), position);
        std::ranges::for_each(tags, std::next(tags, removed), &sigc::connection::disconnect);
        row_tags_.erase(tags, std::next(tags, removed));

        for (auto row = std::next(store->children().begin(), position), end = std::next(row, removed); row != end;) {
            row = store->erase(row);
        }

        for (auto i = 0U; i < added; ++i) {
            auto* const item = gtr_ptr_dynamic_cast<ItemT>(model->get_object(position + i)).get();

            // filled as it is inserted, since the sort reads a row as soon as it appears
            auto self = Glib::Value<ItemT*>{};
            self.init(columns.self.type());
            self.set(item);
            auto column = columns.self.index();
            gtk_list_store_insert_with_valuesv(store->gobj(), nullptr, static_cast<int>(position + i), &column, self.gobj(), 1);

            // tells the views, and the sort, that the row changed
            auto const row = store->children()[position + i];
            row_tags_.insert(
                std::next(row_tags_.begin(), position + i),
                gtr_object_signal_notify(*item).connect(
                    [store = store.get(), row](auto const& /*object*/) { store->row_changed(store->get_path(row), row); }));
        }
    };

    items_changed_tag_ = model->signal_items_changed().connect(on_items_changed);
    on_items_changed(0, 0, model->get_n_items());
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
