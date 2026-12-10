// This file Copyright © Retransmission authors and contributors.
// This file is licensed under the MIT (SPDX: MIT) license,
// A copy of this license can be found in licenses/ .

#pragma once

#include "GtkCompat.h"
#include "SortListModel.hh"
#include "Torrent.h"
#include "TorrentSorter.h"

#include <libtransmission-app/favicon-cache.h>
#include <libtransmission-app/torrent-list.h>

#include <gdkmm/pixbuf.h>
#include <gtkmm/treemodel.h>

#include <giomm/liststore.h>

#include <glibmm/refptr.h>

#include <sigslot/signal.hpp>

#include <array>

namespace tr::app
{
class Prefs;
class Session;
} // namespace tr::app

// The session's torrents as a list model, mirrored row for row, and sorted as the prefs say.
// Also keeps their trackers' favicons, and notifies when a torrent is added or completes.
class TorrentListModel
{
public:
    using Model = IF_GTKMM4(Gio::ListModel, Gtk::TreeModel);

    TorrentListModel(tr::app::Session& session, tr::app::Prefs const& prefs);
    TorrentListModel(TorrentListModel&&) = delete;
    TorrentListModel(TorrentListModel const&) = delete;
    TorrentListModel& operator=(TorrentListModel&&) = delete;
    TorrentListModel& operator=(TorrentListModel const&) = delete;
    ~TorrentListModel() = default;

    [[nodiscard]] Glib::RefPtr<Gio::ListModel> get_model() const;
    [[nodiscard]] Glib::RefPtr<Model> get_sorted_model() const;

    [[nodiscard]] tr::app::TorrentList& torrents() const noexcept;

    [[nodiscard]] constexpr tr::app::FaviconCache<Glib::RefPtr<Gdk::Pixbuf>>& favicon_cache() noexcept
    {
        return favicon_cache_;
    }

    // the torrents an update changed, by id, and the union of the fields it changed
    [[nodiscard]] constexpr auto& signal_torrents_changed() noexcept
    {
        return signal_torrents_changed_;
    }

private:
    // keep raw_model_ a mirror of the list's rows
    void on_rows_inserted(size_t row, size_t count);
    void on_rows_removing(size_t row, size_t count);
    void on_torrents_changed(tr::app::TorrentList::Changes const& changes);

    tr::app::Session& session_;
    tr::app::Prefs const& prefs_;

    sigc::signal<void(tr::app::TorrentList::Ids const&, Torrent::Fields const&)> signal_torrents_changed_;
    std::array<sigslot::scoped_connection, 3U> torrent_list_tags_;

    Glib::RefPtr<Gio::ListStore<Torrent>> const raw_model_ = Gio::ListStore<Torrent>::create();
    Glib::RefPtr<TorrentSorter> const sorter_;
    Glib::RefPtr<SortListModel<Torrent>> const sorted_model_;

    tr::app::FaviconCache<Glib::RefPtr<Gdk::Pixbuf>> favicon_cache_;
};
