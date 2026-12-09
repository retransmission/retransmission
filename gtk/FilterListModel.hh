// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "FilterBase.hh"
#include "FilterListModel.h"

template<typename ItemT>
FilterListModel<ItemT>::FilterListModel(Glib::RefPtr<ModelType> const& model, Glib::RefPtr<FilterType> const& filter)
#if GTKMM_CHECK_VERSION(4, 0, 0)
    : Gtk::FilterListModel(model, filter)
{
}
#else
    : Gtk::TreeModelFilter(model)
    , matches_all_(filter->matches_all())
    , matches_none_(filter->matches_none())
    , signal_changed_tag_{ filter->signal_changed().connect([this, filter](auto /*changes*/) {
        matches_all_ = filter->matches_all();
        matches_none_ = filter->matches_none();
        refilter();
    }) }
{
    static auto const& self_col = ItemT::get_columns().self;

    auto const filter_func = [this, filter](const_iterator const& iter) {
        if (matches_all_) {
            return true;
        }

        if (matches_none_) {
            return false;
        }

        auto const* const self = iter->get_value(self_col);
        g_return_val_if_fail(self != nullptr, false);

        return filter->match(*self);
    };

    set_visible_func(filter_func);
}

template<typename ItemT>
FilterListModel<ItemT>::~FilterListModel()
{
    signal_changed_tag_.disconnect();
}

template<typename ItemT>
guint FilterListModel<ItemT>::get_n_items() const
{
    return children().size();
}

#endif

template<typename ItemT>
Glib::RefPtr<FilterListModel<ItemT>> FilterListModel<ItemT>::create(
    Glib::RefPtr<ModelType> const& model,
    Glib::RefPtr<FilterType> const& filter)
{
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    return Glib::make_refptr_for_instance(new FilterListModel(model, filter));
}
