// This file Copyright © Retransmission authors and contributors.
// This file is licensed under the MIT (SPDX: MIT) license,
// A copy of this license can be found in licenses/ .

#include "TorrentListModel.h"

#include "Notify.h"

#include <libtransmission-app/notices.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>

#include <gdkmm/pixbuf.h>

#include <giomm/memoryinputstream.h>

#include <glibmm/error.h>
#include <glibmm/miscutils.h>

#include <string_view>
#include <vector>

using tr::app::FaviconCache;
using tr::app::TorrentList;

namespace
{

// stretched to the cache's size, as every icon in a list is the same size
[[nodiscard]] Glib::RefPtr<Gdk::Pixbuf> decode_favicon(std::string_view const bytes)
{
    using Cache = FaviconCache<Glib::RefPtr<Gdk::Pixbuf>>;

    try {
        auto const stream = Gio::MemoryInputStream::create();
        stream->add_data(std::data(bytes), static_cast<gssize>(std::size(bytes)), nullptr);
        return Gdk::Pixbuf::create_from_stream_at_scale(stream, Cache::Width, Cache::Height, false);
    } catch (Glib::Error const&) {
        return {};
    }
}

} // namespace

TorrentListModel::TorrentListModel(tr::app::Session& session, tr::app::Prefs const& prefs)
    : session_{ session }
    , prefs_{ prefs }
    , sorter_{ TorrentSorter::create(prefs) }
    , sorted_model_{ SortListModel<Torrent>::create(raw_model_, sorter_) }
    , favicon_cache_{ session, Glib::get_user_cache_dir(), &decode_favicon }
{
    signal_torrents_changed_.connect(sigc::mem_fun(*sorter_, &TorrentSorter::update));

    if (auto const count = std::size(session.torrents()); count > 0U) {
        on_rows_inserted(0U, count);
    }

    torrent_list_tags_ = {
        session.torrents().rows_inserted.connect_scoped(&TorrentListModel::on_rows_inserted, this),
        session.torrents().rows_removing.connect_scoped(&TorrentListModel::on_rows_removing, this),
        session.torrents().changed.connect_scoped(&TorrentListModel::on_torrents_changed, this),
    };
}

TorrentListModel::~TorrentListModel()
{
    // A view may still hold a `Torrent`, so detach each one while `session_.torrents()` is still alive.
    for (guint i = 0U, n = raw_model_->get_n_items(); i < n; ++i) {
        if (auto const torrent = raw_model_->get_item(i)) {
            torrent->detach();
        }
    }
}

TorrentList& TorrentListModel::torrents() const noexcept
{
    return session_.torrents();
}

Glib::RefPtr<Gio::ListModel> TorrentListModel::get_model() const
{
    return raw_model_;
}

Glib::RefPtr<TorrentListModel::Model> TorrentListModel::get_sorted_model() const
{
    return sorted_model_;
}

void TorrentListModel::on_rows_inserted(size_t const row, size_t const count)
{
    auto const& torrents = session_.torrents();

    auto items = std::vector<Glib::RefPtr<Torrent>>{};
    items.reserve(count);
    for (auto i = row; i < row + count; ++i) {
        items.emplace_back(Torrent::create(torrents[i]));
    }

    raw_model_->splice(static_cast<guint>(row), 0U, items);
}

void TorrentListModel::on_rows_removing(size_t const row, size_t const count)
{
    // A view may still hold one of these, so give it a copy of the torrent the list is about to destroy.
    for (auto i = row; i < row + count; ++i) {
        if (auto const torrent = raw_model_->get_item(static_cast<guint>(i))) {
            torrent->detach();
        }
    }

    raw_model_->splice(static_cast<guint>(row), static_cast<guint>(count), {});
}

void TorrentListModel::on_torrents_changed(TorrentList::Changes const& changes)
{
    for (auto const& notice : tr::app::notices(session_, prefs_, changes)) {
        gtr_notify(session_, notice);
    }

    if (std::empty(changes.changed)) {
        return;
    }

    for (auto const& change : changes.changed) {
        if (auto const torrent = raw_model_->get_item(static_cast<guint>(change.row))) {
            torrent->update(change.fields);
        }
    }

    signal_torrents_changed_.emit(changes.changed_fields);

#if !GTKMM_CHECK_VERSION(4, 0, 0)
    for (auto const& change : changes.changed) {
        if ((change.fields & Torrent::RowFields).any()) {
            sorted_model_->item_changed(static_cast<guint>(change.row));
        }
    }
#endif
}
