// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <ctime> // time_t
#include <span>

#include "libtransmission/types.h" // tr_torrent_id_t

namespace tr::app
{

class Session;

// Which torrent actions a client enables for its selection.
// Each client applies them to its own menu items and buttons.
struct TorrentActions {
    // a torrent is selected: Properties, Set Location, Remove, Delete, the queue moves, and Deselect All
    bool any_selected = false;

    bool start = false; // a selected torrent is paused
    bool start_now = false; // a selected torrent is paused or queued
    bool pause = false; // a selected torrent isn't paused
    bool verify = false; // a selected torrent `can_verify()`
    bool reannounce = false; // a selected torrent `can_manual_announce_at()` now
    bool open_folder = false; // one torrent is selected, and `can_open_path()` it
    bool copy_magnet_link = false; // one torrent is selected

    bool start_all = false; // a torrent is paused
    bool pause_all = false; // a torrent isn't paused
    bool select_all = false; // the session has torrents

    [[nodiscard]] bool operator==(TorrentActions const&) const noexcept = default;
};

// `selected`: the selected torrents' ids. An id that `session.torrents()` doesn't list is skipped.
// `now`: the time at which `reannounce` is decided.
[[nodiscard]] TorrentActions torrent_actions(Session const& session, std::span<tr_torrent_id_t const> selected, time_t now);

} // namespace tr::app
