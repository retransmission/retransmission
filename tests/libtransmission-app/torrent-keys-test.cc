// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>

#include "libtransmission-app/torrent-keys.h"

using namespace tr::app;

namespace
{

[[nodiscard]] bool has(TorrentKeySet const set, tr_quark const key)
{
    return std::ranges::binary_search(torrent_keys(set), key);
}

} // namespace

// Sorted, unique, carrying `id` and `hash_string`, and feeding only `Torrent` fields are torrent-keys.cc's static_asserts.

// a details poll asks for the files, peers and trackers only while a tab that shows them is shown
TEST(TorrentKeysTest, aPollLeavesOutWhatHiddenTabsShow)
{
    for (auto const key : { TR_KEY_file_stats, TR_KEY_peers, TR_KEY_webseeds_ex, TR_KEY_tracker_stats, TR_KEY_trackers }) {
        EXPECT_FALSE(has(TorrentKeySet::DetailPoll, key));
    }
    EXPECT_FALSE(has(TorrentKeySet::DetailPollPeers, TR_KEY_tracker_stats));
    EXPECT_FALSE(has(TorrentKeySet::DetailPollTrackers, TR_KEY_peers));
}

// the known peers can number thousands, so only a poll that shows them asks for them
TEST(TorrentKeysTest, onlyTheKnownPeersPollAsksForTheKnownPeers)
{
    EXPECT_TRUE(has(TorrentKeySet::DetailPollKnownPeers, TR_KEY_known_peers));
    EXPECT_TRUE(
        std::ranges::includes(torrent_keys(TorrentKeySet::DetailPollKnownPeers), torrent_keys(TorrentKeySet::DetailPollPeers)));

    for (auto const set : { TorrentKeySet::DetailPollPeers, TorrentKeySet::DetailAll }) {
        EXPECT_FALSE(has(set, TR_KEY_known_peers));
    }
}

// A poll refreshes only what changes on its own; a stats set that carried `name`
// would ask the session to send every name every few seconds.
TEST(TorrentKeysTest, statsSetsOmitTheInfoOnlyFields)
{
    for (
        auto const set : { TorrentKeySet::MainStats,
                           TorrentKeySet::DetailPoll,
                           TorrentKeySet::DetailPollFiles,
                           TorrentKeySet::DetailPollPeers,
                           TorrentKeySet::DetailPollTrackers }) {
        EXPECT_FALSE(has(set, TR_KEY_name));
        EXPECT_FALSE(has(set, TR_KEY_added_date));
    }
}

// The GTK client shows "Stalled" and a webseed list with download speeds,
// so those keys travel with the sets that refresh those views.
TEST(TorrentKeysTest, carriesTheFieldsBothClientsShow)
{
    EXPECT_TRUE(has(TorrentKeySet::MainStats, TR_KEY_is_stalled));
    EXPECT_TRUE(has(TorrentKeySet::DetailPollPeers, TR_KEY_webseeds_ex));
}

// A completion move out of `incomplete_dir` changes `current_dir` on its own and
// can share a second with an earlier edit, so both the torrent list's Open Folder
// and a details dialog poll it.
TEST(TorrentKeysTest, currentDirIsPolled)
{
    EXPECT_TRUE(has(TorrentKeySet::MainStats, TR_KEY_current_dir));
    EXPECT_TRUE(has(TorrentKeySet::MainAll, TR_KEY_current_dir));
    EXPECT_TRUE(has(TorrentKeySet::DetailPoll, TR_KEY_current_dir));
    EXPECT_TRUE(has(TorrentKeySet::DetailAll, TR_KEY_current_dir));
}

// Once a renumbering lists its torrent anew, an open tracker dialog can save again.
TEST(TorrentKeysTest, aNewlyListedTorrentHasItsTrackerList)
{
    EXPECT_TRUE(has(TorrentKeySet::MainAll, TR_KEY_tracker_list));
}

// Renaming a file can change the torrent's primary MIME type without moving `edit_date`
// when it shares a second with an earlier edit.
TEST(TorrentKeysTest, renameRefreshesThePrimaryMimeType)
{
    EXPECT_TRUE(has(TorrentKeySet::Rename, TR_KEY_primary_mime_type));
}

// A `torrent_set` re-fetches the set that a poll for its tab asks for, and the widgets then show the result.
// `edit_date` tells that the metainfo changed; `labels` and `tracker_list` show it even when the date did not move.
TEST(TorrentKeysTest, aPollShowsWhatItsTabEdits)
{
    for (
        auto const key : { TR_KEY_bandwidth_priority,
                           TR_KEY_download_limit,
                           TR_KEY_download_limited,
                           TR_KEY_edit_date,
                           TR_KEY_honors_session_limits,
                           TR_KEY_labels,
                           TR_KEY_peer_limit,
                           TR_KEY_seed_idle_limit,
                           TR_KEY_seed_idle_mode,
                           TR_KEY_seed_ratio_limit,
                           TR_KEY_seed_ratio_mode,
                           TR_KEY_upload_limit,
                           TR_KEY_upload_limited }) {
        EXPECT_TRUE(has(TorrentKeySet::DetailPoll, key)) << tr_quark_get_string_view(key);
    }
    EXPECT_TRUE(has(TorrentKeySet::DetailPollFiles, TR_KEY_file_stats));
    EXPECT_TRUE(has(TorrentKeySet::DetailPollTrackers, TR_KEY_tracker_list));
    EXPECT_TRUE(has(TorrentKeySet::MainStats, TR_KEY_edit_date));
}
