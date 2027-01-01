// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-keys.h"

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <iterator> // std::begin(), std::end(), std::distance()
#include <span>

#include "libtransmission/quark.h"
#include "libtransmission/serializer.h" // tr::serializer::has_key()

#include "libtransmission-app/torrent.h"

namespace tr::app
{

namespace
{

// `std::to_array<tr_quark>`: the `TR_KEY_*` enumerators are an anonymous enum,
// so a bare `std::array{ ... }` would deduce that enum as its element type.
// clang-format off
constexpr auto MainInfoKeys = std::to_array<tr_quark>({
    TR_KEY_added_date,
    TR_KEY_download_dir,
    TR_KEY_file_count,
    TR_KEY_hash_string,
    TR_KEY_id,
    TR_KEY_is_folder,
    TR_KEY_labels,
    TR_KEY_name,
    TR_KEY_primary_mime_type,
    TR_KEY_total_size,
    TR_KEY_tracker_list,
    TR_KEY_trackers,
});

// Two of these rarely change:
// - `current_dir`: a finished download leaves the incomplete dir, and `edit_date` misses
//   that move within the second of the last edit
// - `total_size`: it comes with a magnet's metadata; a torrent with metadata but no size counts as complete
constexpr auto MainStatsKeys = std::to_array<tr_quark>({
    TR_KEY_checked_bytes,
    TR_KEY_current_dir,
    TR_KEY_downloaded_ever,
    TR_KEY_edit_date,
    TR_KEY_error,
    TR_KEY_error_string,
    TR_KEY_eta,
    TR_KEY_hash_string,
    TR_KEY_have_unchecked,
    TR_KEY_have_valid,
    TR_KEY_id,
    TR_KEY_is_finished,
    TR_KEY_is_stalled,
    TR_KEY_left_until_done,
    TR_KEY_metadata_have,
    TR_KEY_metadata_percent_complete,
    TR_KEY_metadata_size,
    TR_KEY_peers_connected,
    TR_KEY_peers_getting_from_us,
    TR_KEY_peers_sending_to_us,
    TR_KEY_queue_position,
    TR_KEY_rate_download,
    TR_KEY_rate_upload,
    TR_KEY_recheck_progress,
    TR_KEY_seed_ratio_limit,
    TR_KEY_seed_ratio_mode,
    TR_KEY_size_when_done,
    TR_KEY_status,
    TR_KEY_total_size,
    TR_KEY_upload_ratio,
    TR_KEY_uploaded_ever,
    TR_KEY_webseeds_sending_to_us,
});

constexpr auto DetailInfoKeys = std::to_array<tr_quark>({
    TR_KEY_comment,
    TR_KEY_creator,
    TR_KEY_date_created,
    TR_KEY_files,
    TR_KEY_hash_string,
    TR_KEY_id,
    TR_KEY_is_private,
    TR_KEY_labels,
    TR_KEY_piece_count,
    TR_KEY_piece_size,
    TR_KEY_tracker_list,
    TR_KEY_trackers,
});

// The details dialog's changing fields but its files, peers and trackers, plus these, so that a
// `torrent_set` shows its result from its own re-fetch:
// - `edit_date`, so a set that edits the metainfo, e.g. labels, reports `TorrentList::Changes::edited`
// - `labels`, for when `edit_date` didn't move: two edits within a second share a date
// - the seed ratio keys, so the ratio widgets don't show the old limit until the next list poll
constexpr auto DetailPollKeys = std::to_array<tr_quark>({
    TR_KEY_activity_date,
    TR_KEY_bandwidth_priority,
    TR_KEY_corrupt_ever,
    TR_KEY_current_dir,
    TR_KEY_desired_available,
    TR_KEY_download_limit,
    TR_KEY_download_limited,
    TR_KEY_downloaded_ever,
    TR_KEY_edit_date,
    TR_KEY_hash_string,
    TR_KEY_have_unchecked,
    TR_KEY_have_valid,
    TR_KEY_honors_session_limits,
    TR_KEY_id,
    TR_KEY_labels,
    TR_KEY_peer_limit,
    TR_KEY_seed_idle_limit,
    TR_KEY_seed_idle_mode,
    TR_KEY_seed_ratio_limit,
    TR_KEY_seed_ratio_mode,
    TR_KEY_start_date,
    TR_KEY_upload_limit,
    TR_KEY_upload_limited,
});

// what `DetailPollFiles`, `DetailPollPeers` and `DetailPollTrackers` add to `DetailPollKeys`
constexpr auto DetailFilesKeys = std::to_array<tr_quark>({
    TR_KEY_file_stats,
});

constexpr auto DetailPeersKeys = std::to_array<tr_quark>({
    TR_KEY_peers,
    TR_KEY_webseeds_ex,
});

// what `DetailPollKnownPeers` adds to `DetailPollPeersKeys`
constexpr auto DetailKnownPeersKeys = std::to_array<tr_quark>({
    TR_KEY_known_peers,
});

// also the lists themselves, since two edits within a second share an `edit_date`
constexpr auto DetailTrackersKeys = std::to_array<tr_quark>({
    TR_KEY_tracker_list,
    TR_KEY_tracker_stats,
    TR_KEY_trackers,
});

constexpr auto RenameKeys = std::to_array<tr_quark>({
    TR_KEY_file_stats,
    TR_KEY_files,
    TR_KEY_hash_string,
    TR_KEY_id,
    TR_KEY_name,
    TR_KEY_primary_mime_type,
});
// clang-format on

// The sorted union of two sorted unique key arrays. Template arguments, since the result's
// length must be a constant expression, which a function parameter never is.
template<auto Lhs, auto Rhs>
[[nodiscard]] consteval auto merge_keys()
{
    constexpr auto Count = [] consteval {
        auto scratch = std::array<tr_quark, std::size(Lhs) + std::size(Rhs)>{};
        auto const end = std::ranges::set_union(Lhs, Rhs, std::begin(scratch)).out;
        return static_cast<size_t>(std::distance(std::begin(scratch), end));
    }();

    auto keys = std::array<tr_quark, Count>{};
    std::ranges::set_union(Lhs, Rhs, std::begin(keys));
    return keys;
}

constexpr auto DetailPollFilesKeys = merge_keys<DetailPollKeys, DetailFilesKeys>();
constexpr auto DetailPollPeersKeys = merge_keys<DetailPollKeys, DetailPeersKeys>();
constexpr auto DetailPollKnownPeersKeys = merge_keys<DetailPollPeersKeys, DetailKnownPeersKeys>();
constexpr auto DetailPollTrackersKeys = merge_keys<DetailPollKeys, DetailTrackersKeys>();

constexpr auto MainAllKeys = merge_keys<MainInfoKeys, MainStatsKeys>();
constexpr auto DetailAllKeys = merge_keys<
    merge_keys<DetailInfoKeys, DetailPollFilesKeys>(),
    merge_keys<DetailPollPeersKeys, DetailPollTrackersKeys>()>();

// Sorted, unique, carries `id` and `hash_string`, and every other key feeds a `Torrent` member.
// `Torrent::Fields` has no `id` entry: the id places the row, it is not a field.
// `have_valid` and `have_unchecked` come together: a piece that passes its check moves
// from one to the other, so with only one of them fetched, their sum would jump.
template<size_t N>
[[nodiscard]] consteval bool is_valid_key_set(std::array<tr_quark, N> const& keys)
{
    return std::ranges::is_sorted(keys) && std::ranges::adjacent_find(keys) == std::end(keys) &&
        std::ranges::binary_search(keys, TR_KEY_id) && std::ranges::binary_search(keys, TR_KEY_hash_string) &&
        std::ranges::binary_search(keys, TR_KEY_have_valid) == std::ranges::binary_search(keys, TR_KEY_have_unchecked) &&
        std::ranges::all_of(keys, [](tr_quark const key) { return key == TR_KEY_id || tr::serializer::has_key<Torrent>(key); });
}

static_assert(is_valid_key_set(MainStatsKeys));
static_assert(is_valid_key_set(MainAllKeys));
static_assert(is_valid_key_set(DetailInfoKeys));
static_assert(is_valid_key_set(DetailAllKeys));
static_assert(is_valid_key_set(RenameKeys));
static_assert(is_valid_key_set(DetailPollKeys));
static_assert(is_valid_key_set(DetailPollFilesKeys));
static_assert(is_valid_key_set(DetailPollPeersKeys));
static_assert(is_valid_key_set(DetailPollKnownPeersKeys));
static_assert(is_valid_key_set(DetailPollTrackersKeys));

} // namespace

std::span<tr_quark const> torrent_keys(TorrentKeySet const set) noexcept
{
    switch (set) {
    case TorrentKeySet::MainStats:
        return MainStatsKeys;
    case TorrentKeySet::MainAll:
        return MainAllKeys;
    case TorrentKeySet::DetailInfo:
        return DetailInfoKeys;
    case TorrentKeySet::DetailAll:
        return DetailAllKeys;
    case TorrentKeySet::Rename:
        return RenameKeys;
    case TorrentKeySet::DetailPoll:
        return DetailPollKeys;
    case TorrentKeySet::DetailPollFiles:
        return DetailPollFilesKeys;
    case TorrentKeySet::DetailPollPeers:
        return DetailPollPeersKeys;
    case TorrentKeySet::DetailPollKnownPeers:
        return DetailPollKnownPeersKeys;
    case TorrentKeySet::DetailPollTrackers:
        return DetailPollTrackersKeys;
    }

    return {};
}

} // namespace tr::app
