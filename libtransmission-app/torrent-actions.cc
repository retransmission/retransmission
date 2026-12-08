// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-actions.h"

#include <algorithm>
#include <ctime> // time_t
#include <iterator> // std::empty(), std::size()
#include <span>

#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/open-path.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

TorrentActions torrent_actions(Session const& session, std::span<tr_torrent_id_t const> const selected, time_t const now)
{
    auto ids = TorrentList::Ids(selected.begin(), selected.end());
    TorrentList::normalize(ids);

    auto const& torrents = session.torrents();
    auto const found = torrents.find(ids);
    auto const one = std::size(found) == 1U;
    auto const all = torrents.torrents();

    auto actions = TorrentActions{};
    actions.any_selected = !std::empty(found);
    actions.start = std::ranges::any_of(found, &Torrent::is_paused);
    actions.start_now = std::ranges::any_of(found, [](Torrent const* const tor) {
        return tor->is_paused() || tor->is_queued();
    });
    actions.pause = !std::ranges::all_of(found, &Torrent::is_paused);
    actions.verify = std::ranges::any_of(found, &Torrent::can_verify);
    actions.reannounce = std::ranges::any_of(found, [now](Torrent const* const tor) {
        return tor->can_manual_announce_at(now);
    });
    actions.open_folder = one && can_open_path(session, *found.front());
    actions.copy_magnet_link = one;
    actions.start_all = std::ranges::any_of(all, &Torrent::is_paused);
    actions.pause_all = !std::ranges::all_of(all, &Torrent::is_paused);
    actions.select_all = !std::empty(torrents);
    return actions;
}

} // namespace tr::app
