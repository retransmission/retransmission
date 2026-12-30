// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "FilterBase.hh"
#include "FilterListModel.h"

#if GTKMM_CHECK_VERSION(4, 0, 0)

template<typename ItemT>
FilterListModel<ItemT>::FilterListModel(Glib::RefPtr<ModelType> const& model, Glib::RefPtr<FilterType> const& filter)
    : Gtk::FilterListModel(model, filter)
{
}

#else

template<typename ItemT>
FilterListModel<ItemT>::FilterListModel(Glib::RefPtr<ModelType> const& model, Glib::RefPtr<FilterType> const& filter)
    : Gtk::TreeModelFilter(model)
    , filter_(filter)
{
    static auto const& self_col = ItemT::get_columns().self;

    auto const filter_func = [this](const_iterator const& iter) {
        return filter_->matches_all() || filter_->match(*iter->get_value(self_col));
    };

    set_visible_func(filter_func);
    filter_->signal_changed().connect(sigc::hide(sigc::mem_fun(*this, &FilterListModel::refilter)));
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
