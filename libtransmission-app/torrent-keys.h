// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <span>

#include "libtransmission/quark.h"

namespace tr::app
{

// An `Info` set holds fields only an edit changes, so it is fetched on demand;
// a `Stats` set holds fields that change on their own, so it is what a poll refreshes. `DetailStats`
// also holds the fields that a `torrent_set` from the details dialog changes.
// Every set carries `TR_KEY_id`, which `TorrentList` needs to place a row, and `TR_KEY_hash_string`,
// which tells it that the session renumbered its torrents.
enum class TorrentKeySet : uint8_t {
    MainStats, // the torrent list's changing fields: what a poll and a verb re-fetch
    MainAll, // MainStats and the list's fields that only an edit changes: what a new or edited torrent needs
    DetailInfo, // the details dialog's fields that only an edit changes
    DetailStats, // the details dialog's changing fields: what a `torrent_set` re-fetches
    DetailAll, // DetailInfo and DetailStats: what a details dialog needs for a torrent it starts to show
    DetailPoll, // DetailStats without the files, peers and trackers, which only some tabs show
    DetailPollFiles, // DetailPoll with the file stats, for while the info or files tab is shown
    DetailPollPeers, // DetailPoll with the peers and webseeds, for while the peers tab is shown
    DetailPollTrackers, // DetailPoll with the tracker lists and stats, for while the trackers tab is shown
    Rename, // what a `torrent_rename_path` changes
};

// the keys of `set`, ascending and unique
[[nodiscard]] std::span<tr_quark const> torrent_keys(TorrentKeySet set) noexcept;

} // namespace tr::app
