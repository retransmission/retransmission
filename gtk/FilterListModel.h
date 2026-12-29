// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "GtkCompat.h"

#include <giomm/listmodel.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/filterlistmodel.h>
#else
#include <gtkmm/treemodelfilter.h>
#endif

template<typename ItemT>
class FilterBase;

template<typename ItemT>
class FilterListModel : public IF_GTKMM4(Gtk::FilterListModel, Gtk::TreeModelFilter)
{
public:
    using FilterType = FilterBase<ItemT>;
    using ModelType = IF_GTKMM4(Gio::ListModel, Gtk::TreeModel);

public:
    FilterListModel(Glib::RefPtr<ModelType> const& model, Glib::RefPtr<FilterType> const& filter);

#if !GTKMM_CHECK_VERSION(4, 0, 0)
    ~FilterListModel() override;

    FilterListModel(FilterListModel const&) = delete;
    FilterListModel(FilterListModel&&) = delete;
    FilterListModel& operator=(FilterListModel const&) = delete;
    FilterListModel& operator=(FilterListModel&&) = delete;

    [[nodiscard]] guint get_n_items() const;
#endif

    [[nodiscard]] static Glib::RefPtr<FilterListModel<ItemT>> create(
        Glib::RefPtr<ModelType> const& model,
        Glib::RefPtr<FilterType> const& filter);

private:
#if !GTKMM_CHECK_VERSION(4, 0, 0)
    Glib::RefPtr<FilterType> filter_;
    bool matches_all_ = false;

    sigc::connection signal_changed_tag_;
#endif
};
