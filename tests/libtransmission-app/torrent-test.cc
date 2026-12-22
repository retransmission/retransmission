// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstddef> // size_t
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/crypto-utils.h> // tr_sha1_from_string()
#include <libtransmission/quark.h>
#include <libtransmission/shared-string.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using namespace std::literals;

using tr::app::Torrent;
using Percent = Torrent::Percent;
using Ratio = Torrent::Ratio;
using Speed = Torrent::Speed;
using Storage = Torrent::Storage;

namespace
{

auto constexpr HashString = "f0e1d2c3b4a5968778695a4b3c2d1e0f10203040"sv;

[[nodiscard]] tr_variant::Map make_file(std::string_view const name, int64_t const length)
{
    auto file = tr_variant::Map{ 2U };
    file.try_emplace(TR_KEY_name, name);
    file.try_emplace(TR_KEY_length, length);
    return file;
}

[[nodiscard]] tr_variant::Map make_file_stat(int64_t const bytes_completed, int64_t const priority, bool const wanted)
{
    auto stat = tr_variant::Map{ 3U };
    stat.try_emplace(TR_KEY_bytes_completed, bytes_completed);
    stat.try_emplace(TR_KEY_priority, priority);
    stat.try_emplace(TR_KEY_wanted, wanted);
    return stat;
}

[[nodiscard]] tr_variant::Map make_peer(std::string_view const address, int64_t const rate_to_client)
{
    auto peer = tr_variant::Map{ 2U };
    peer.try_emplace(TR_KEY_address, address);
    peer.try_emplace(TR_KEY_rate_to_client, rate_to_client);
    return peer;
}

[[nodiscard]] tr_variant::Map make_webseed(std::string_view const url, bool const is_downloading, int64_t const byps)
{
    auto webseed = tr_variant::Map{ 3U };
    webseed.try_emplace(TR_KEY_url, url);
    webseed.try_emplace(TR_KEY_is_downloading, is_downloading);
    webseed.try_emplace(TR_KEY_download_bytes_per_second, byps);
    return webseed;
}

// A row that sets every tracked field to a value other than its default.
[[nodiscard]] tr_variant::Map make_full_row()
{
    auto row = tr_variant::Map{};

    row.try_emplace(TR_KEY_id, 1); // immutable; ignored
    row.try_emplace(TR_KEY_activity_date, 1'700'000'001);
    row.try_emplace(TR_KEY_added_date, 1'700'000'002);
    row.try_emplace(TR_KEY_bandwidth_priority, static_cast<int64_t>(TR_PRI_HIGH));
    row.try_emplace(TR_KEY_checked_bytes, 8);
    row.try_emplace(TR_KEY_comment, "a comment"sv);
    row.try_emplace(TR_KEY_corrupt_ever, 11);
    row.try_emplace(TR_KEY_creator, "a creator"sv);
    row.try_emplace(TR_KEY_current_dir, "/incomplete"sv);
    row.try_emplace(TR_KEY_date_created, 1'700'000'003);
    row.try_emplace(TR_KEY_desired_available, 12);
    row.try_emplace(TR_KEY_download_dir, "/downloads"sv);
    row.try_emplace(TR_KEY_download_limit, 100); // KB/s
    row.try_emplace(TR_KEY_download_limited, true);
    row.try_emplace(TR_KEY_downloaded_ever, 13);
    row.try_emplace(TR_KEY_edit_date, 1'700'000'004);
    row.try_emplace(TR_KEY_error, static_cast<int64_t>(tr_stat::Error::TrackerWarning));
    row.try_emplace(TR_KEY_error_string, "a warning"sv);
    row.try_emplace(TR_KEY_eta, 120);
    row.try_emplace(TR_KEY_file_count, 2);
    row.try_emplace(TR_KEY_file_stats, make_list(make_file_stat(5, TR_PRI_HIGH, true), make_file_stat(0, TR_PRI_LOW, false)));
    row.try_emplace(TR_KEY_files, make_list(make_file("dir/a.txt"sv, 10), make_file("dir/b.txt"sv, 20)));
    row.try_emplace(TR_KEY_hash_string, HashString);
    row.try_emplace(TR_KEY_have_unchecked, 14);
    row.try_emplace(TR_KEY_have_valid, 15);
    row.try_emplace(TR_KEY_honors_session_limits, false);
    row.try_emplace(TR_KEY_is_finished, true);
    row.try_emplace(TR_KEY_is_folder, true);
    row.try_emplace(TR_KEY_is_private, true);
    row.try_emplace(TR_KEY_is_stalled, true);
    row.try_emplace(TR_KEY_known_peers, make_list(make_peer("127.0.0.2"sv, 0)));
    row.try_emplace(TR_KEY_labels, make_list(tr_variant{ "red"sv }, tr_variant{ "green"sv }));
    row.try_emplace(TR_KEY_left_until_done, 16);
    row.try_emplace(TR_KEY_metadata_have, 36);
    row.try_emplace(TR_KEY_metadata_percent_complete, 1.0);
    row.try_emplace(TR_KEY_metadata_size, 36);
    row.try_emplace(TR_KEY_name, "a name"sv);
    row.try_emplace(TR_KEY_peer_limit, 17);
    row.try_emplace(TR_KEY_peers, make_list(make_peer("127.0.0.1"sv, 1000)));
    row.try_emplace(TR_KEY_peers_connected, 18);
    row.try_emplace(TR_KEY_peers_getting_from_us, 19);
    row.try_emplace(TR_KEY_peers_sending_to_us, 20);
    row.try_emplace(TR_KEY_piece_count, 23);
    row.try_emplace(TR_KEY_piece_size, 24);
    row.try_emplace(TR_KEY_primary_mime_type, "text/plain"sv);
    row.try_emplace(TR_KEY_queue_position, 25);
    row.try_emplace(TR_KEY_rate_download, 26); // B/s
    row.try_emplace(TR_KEY_rate_upload, 27); // B/s
    row.try_emplace(TR_KEY_recheck_progress, 0.28);
    row.try_emplace(TR_KEY_seed_idle_limit, 29);
    row.try_emplace(TR_KEY_seed_idle_mode, static_cast<int64_t>(TR_IDLELIMIT_SINGLE));
    row.try_emplace(TR_KEY_seed_ratio_limit, 3.0);
    row.try_emplace(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE));
    row.try_emplace(TR_KEY_size_when_done, 31);
    row.try_emplace(TR_KEY_start_date, 1'700'000'006);
    row.try_emplace(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD));
    row.try_emplace(TR_KEY_total_size, 32);
    row.try_emplace(TR_KEY_tracker_list, "https://tracker.example.com/announce\n"sv);
    row.try_emplace(TR_KEY_tracker_stats, make_list(make_tracker("https://tracker.example.com/announce"sv, "example"sv, 0)));
    row.try_emplace(TR_KEY_trackers, make_list(make_tracker("https://tracker.example.com/announce"sv, "example"sv, 0)));
    row.try_emplace(TR_KEY_upload_limit, 200); // KB/s
    row.try_emplace(TR_KEY_upload_limited, true);
    row.try_emplace(TR_KEY_upload_ratio, 0.5);
    row.try_emplace(TR_KEY_uploaded_ever, 33);
    row.try_emplace(TR_KEY_webseeds_ex, make_list(make_webseed("https://webseed.example.com/"sv, true, 34)));
    row.try_emplace(TR_KEY_webseeds_sending_to_us, 35);

    return row;
}

// Splits an object-format row into the keys and values of a table-format row.
[[nodiscard]] std::pair<std::vector<tr_quark>, tr_variant::Vector> to_table_row(tr_variant::Map const& row)
{
    auto keys = std::vector<tr_quark>{};
    auto values = tr_variant::Vector{};

    for (auto const& [key, value] : row) {
        keys.push_back(tr_quark_lookup(key.sv()).value_or(TR_KEY_NONE));
        values.emplace_back(value.clone());
    }

    return { std::move(keys), std::move(values) };
}

template<typename Key>
[[nodiscard]] tr_variant::Map make_row(Key&& key, tr_variant value)
{
    auto row = tr_variant::Map{ 1U };
    row.try_emplace(std::forward<Key>(key), std::move(value));
    return row;
}

[[nodiscard]] std::vector<tr::shared_string> pooled(std::initializer_list<std::string_view> const strings)
{
    return { std::begin(strings), std::end(strings) };
}

[[nodiscard]] tr_variant::Map make_metadata_row(int64_t const have, int64_t const size)
{
    auto row = tr_variant::Map{ 2U };
    row.try_emplace(TR_KEY_metadata_have, have);
    row.try_emplace(TR_KEY_metadata_size, size);
    return row;
}

class AppTorrentTest : public TransmissionTest
{
protected:
    tr::app::Prefs prefs_;
};

} // namespace

TEST_F(AppTorrentTest, parsesObjectRow)
{
    auto tor = Torrent{ prefs_, 1 };
    auto const changed = tor.update(make_full_row());

    EXPECT_EQ(tor.id(), 1);
    EXPECT_EQ(tor.activity_date(), 1'700'000'001);
    EXPECT_EQ(tor.added_date(), 1'700'000'002);
    EXPECT_EQ(tor.bandwidth_priority(), TR_PRI_HIGH);
    EXPECT_EQ(tor.comment(), "a comment"sv);
    EXPECT_EQ(tor.corrupt_ever(), Storage(11, Storage::Units::Bytes));
    EXPECT_EQ(tor.creator(), "a creator"sv);
    EXPECT_EQ(tor.current_dir(), "/incomplete"sv);
    EXPECT_EQ(tor.date_created(), 1'700'000'003);
    EXPECT_EQ(tor.desired_available(), Storage(12, Storage::Units::Bytes));
    EXPECT_EQ(tor.download_dir(), "/downloads"sv);
    EXPECT_EQ(tor.download_limit(), Speed(100, Speed::Units::KByps));
    EXPECT_TRUE(tor.download_limited());
    EXPECT_EQ(tor.downloaded_ever(), Storage(13, Storage::Units::Bytes));
    EXPECT_EQ(tor.error_code(), tr_stat::Error::TrackerWarning);
    EXPECT_TRUE(tor.has_error());
    EXPECT_EQ(tor.error_string(), "a warning"sv);
    EXPECT_EQ(tor.eta(), 120);
    EXPECT_EQ(tor.file_count(), 2U);
    EXPECT_EQ(tor.hash(), *tr_sha1_from_string(HashString));
    EXPECT_EQ(tor.hash_string(), HashString);
    EXPECT_EQ(tor.have_unchecked(), Storage(14, Storage::Units::Bytes));
    EXPECT_EQ(tor.have_total(), Storage(29, Storage::Units::Bytes));
    EXPECT_FALSE(tor.honors_session_limits());
    EXPECT_TRUE(tor.is_finished());
    EXPECT_TRUE(tor.is_folder());
    EXPECT_TRUE(tor.is_private());
    EXPECT_TRUE(tor.is_stalled());
    EXPECT_EQ(tor.labels(), pooled({ "red", "green" }));
    EXPECT_EQ(tor.left_until_done(), Storage(16, Storage::Units::Bytes));
    EXPECT_FALSE(tor.is_done());
    EXPECT_EQ(tor.metadata_percent_complete(), (Percent{ 36U, 36U }));
    EXPECT_TRUE(tor.has_metadata());
    EXPECT_EQ(tor.name(), "a name"sv);
    EXPECT_TRUE(tor.has_name());
    EXPECT_EQ(tor.peer_limit(), 17U);
    EXPECT_EQ(tor.peers_connected(), 18U);
    EXPECT_EQ(tor.peers_getting_from_us(), 19U);
    EXPECT_EQ(tor.peers_sending_to_us(), 20U);
    EXPECT_EQ(tor.percent_complete(), (Percent{ 29U, 32U }));
    EXPECT_EQ(tor.percent_done(), (Percent{ 15U, 31U }));
    EXPECT_EQ(tor.piece_count(), 23U);
    EXPECT_EQ(tor.piece_size(), 24U);
    EXPECT_EQ(tor.primary_mime_type(), "text/plain"sv);
    EXPECT_EQ(tor.queue_position(), 25U);
    EXPECT_EQ(tor.download_speed(), Speed(26, Speed::Units::Byps));
    EXPECT_EQ(tor.upload_speed(), Speed(27, Speed::Units::Byps));
    EXPECT_EQ(tor.recheck_progress(), (Percent{ 8U, 32U }));
    EXPECT_EQ(tor.seed_idle_limit(), 29U);
    EXPECT_EQ(tor.seed_idle_mode(), TR_IDLELIMIT_SINGLE);
    EXPECT_DOUBLE_EQ(tor.seed_ratio_limit(), 3.0);
    EXPECT_EQ(tor.seed_ratio_mode(), TR_RATIOLIMIT_SINGLE);
    EXPECT_EQ(tor.size_when_done(), Storage(31, Storage::Units::Bytes));
    EXPECT_EQ(tor.start_date(), 1'700'000'006);
    EXPECT_EQ(tor.activity(), TR_STATUS_DOWNLOAD);
    EXPECT_TRUE(tor.is_downloading());
    EXPECT_TRUE(tor.is_ready_to_transfer());
    EXPECT_FALSE(tor.is_paused());
    EXPECT_FALSE(tor.is_queued());
    EXPECT_EQ(tor.total_size(), Storage(32, Storage::Units::Bytes));
    EXPECT_FALSE(tor.is_seed());
    EXPECT_EQ(tor.tracker_list(), "https://tracker.example.com/announce\n"sv);
    EXPECT_EQ(tor.upload_limit(), Speed(200, Speed::Units::KByps));
    EXPECT_TRUE(tor.upload_limited());
    EXPECT_EQ(tor.upload_ratio(), (Ratio{ 1U, 2U }));
    EXPECT_EQ(tor.uploaded_ever(), Storage(33, Storage::Units::Bytes));
    EXPECT_EQ(tor.webseeds_sending_to_us(), 35U);
    EXPECT_EQ(tor.active_peers_down(), 55U);
    EXPECT_EQ(tor.active_peer_count(), 74U);

    ASSERT_EQ(std::size(tor.files()), 2U);
    EXPECT_EQ(tor.files()[0].name, "dir/a.txt");
    EXPECT_EQ(tor.files()[0].size, 10U);
    EXPECT_EQ(tor.files()[0].have, 5U);
    EXPECT_EQ(tor.files()[0].priority, TR_PRI_HIGH);
    EXPECT_TRUE(tor.files()[0].wanted);
    EXPECT_EQ(tor.files()[0].index, 0U);
    EXPECT_EQ(tor.files()[1].name, "dir/b.txt");
    EXPECT_EQ(tor.files()[1].size, 20U);
    EXPECT_EQ(tor.files()[1].have, 0U);
    EXPECT_EQ(tor.files()[1].priority, TR_PRI_LOW);
    EXPECT_FALSE(tor.files()[1].wanted);
    EXPECT_EQ(tor.files()[1].index, 1U);

    ASSERT_EQ(std::size(tor.peers()), 1U);
    EXPECT_EQ(tor.peers()[0].address, "127.0.0.1");
    EXPECT_EQ(tor.peers()[0].rate_to_client, Speed(1000, Speed::Units::Byps));

    ASSERT_EQ(std::size(tor.tracker_stats()), 1U);
    EXPECT_EQ(tor.tracker_stats()[0].announce, "https://tracker.example.com/announce");
    EXPECT_EQ(tor.tracker_stats()[0].sitename, "example");
    EXPECT_EQ(tor.sitenames(), pooled({ "example" }));
    EXPECT_TRUE(tor.includes_tracker("example"sv));
    EXPECT_FALSE(tor.includes_tracker("other"sv));

    ASSERT_EQ(std::size(tor.webseeds()), 1U);
    EXPECT_EQ(tor.webseeds()[0].url, "https://webseed.example.com/");
    EXPECT_TRUE(tor.webseeds()[0].is_downloading);
    EXPECT_EQ(tor.webseeds()[0].download_speed, Speed(34, Speed::Units::Byps));

    // every field changed from its default
    EXPECT_EQ(changed, Torrent::all_fields());
}

// sessions older than 4.2 send no `is_folder`
TEST_F(AppTorrentTest, severalFilesMakeAFolder)
{
    auto tor = Torrent{ prefs_, 1 };
    tor.update(make_row(TR_KEY_file_count, tr_variant{ 1 }));
    EXPECT_FALSE(tor.is_folder());

    tor.update(make_row(TR_KEY_file_count, tr_variant{ 2 }));
    EXPECT_TRUE(tor.is_folder());
}

// sessions older than 4.0 send no `file_count`, or 0
TEST_F(AppTorrentTest, fileCountFallsBackToTheFiles)
{
    auto tor = Torrent{ prefs_, 1 };
    auto changed = tor.update(make_row(TR_KEY_files, make_list(make_file("dir/a.txt"sv, 10), make_file("dir/b.txt"sv, 20))));
    EXPECT_EQ(tor.file_count(), 2U);
    EXPECT_TRUE(tor.is_folder());
    EXPECT_EQ(changed, (Torrent::fields<TR_KEY_files, TR_KEY_file_count>()));

    // file progress alone does not dirty `file_count`
    changed = tor.update(
        make_row(TR_KEY_file_stats, make_list(make_file_stat(5, TR_PRI_NORMAL, true), make_file_stat(0, TR_PRI_NORMAL, true))));
    EXPECT_EQ(changed, Torrent::fields<TR_KEY_files>());

    tor.update(make_row(TR_KEY_file_count, tr_variant{ 0 }));
    EXPECT_EQ(tor.file_count(), 2U);
}

TEST_F(AppTorrentTest, percentDoneClampsLeftToSizeWhenDone)
{
    auto tor = Torrent{ prefs_, 1 };
    auto row = tr_variant::Map{ 3U };
    row.try_emplace(TR_KEY_metadata_percent_complete, 1.0);
    row.try_emplace(TR_KEY_size_when_done, 100);
    row.try_emplace(TR_KEY_left_until_done, 200);
    tor.update(row);

    EXPECT_EQ(tor.percent_done(), Percent(0, 100));
}

TEST_F(AppTorrentTest, identicalUpdateChangesNothing)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(make_full_row()).any());

    auto const changed = tor.update(make_full_row());
    EXPECT_TRUE(changed.none());
    EXPECT_EQ(changed.count(), 0U);
    EXPECT_EQ(tor.name(), "a name"sv);
}

TEST_F(AppTorrentTest, tableRowMatchesObjectRow)
{
    auto const row = make_full_row();
    auto const [keys, values] = to_table_row(row);

    auto from_object = Torrent{ prefs_, 1 };
    auto const object_changed = from_object.update(row);

    auto from_table = Torrent{ prefs_, 1 };
    auto const table_changed = from_table.update(keys, values);

    EXPECT_EQ(object_changed, table_changed);
    EXPECT_EQ(table_changed, Torrent::all_fields());
    EXPECT_EQ(from_table.name(), from_object.name());
    EXPECT_EQ(from_table.hash(), from_object.hash());
    EXPECT_EQ(from_table.download_dir(), from_object.download_dir());
    EXPECT_EQ(from_table.total_size(), from_object.total_size());
    EXPECT_EQ(from_table.activity(), from_object.activity());
    EXPECT_EQ(std::size(from_table.files()), std::size(from_object.files()));
    EXPECT_EQ(from_table.files()[1].name, from_object.files()[1].name);
    EXPECT_EQ(from_table.sitenames(), from_object.sitenames());
}

TEST_F(AppTorrentTest, tableRowWithFewerValuesThanKeysAppliesThePairs)
{
    auto const keys = std::vector<tr_quark>{ TR_KEY_name, TR_KEY_total_size, TR_KEY_eta };
    auto values = tr_variant::Vector{};
    values.emplace_back("short row"sv);
    values.emplace_back(99);

    auto tor = Torrent{ prefs_, 1 };
    auto const changed = tor.update(keys, values);

    EXPECT_EQ(changed, (Torrent::fields<TR_KEY_name, TR_KEY_total_size>()));
    EXPECT_EQ(tor.name(), "short row"sv);
    EXPECT_EQ(tor.total_size(), Storage(99, Storage::Units::Bytes));
    EXPECT_EQ(tor.eta(), std::nullopt);
}

TEST_F(AppTorrentTest, onlyANonNegativeEtaIsADuration)
{
    auto const eta_of = [this](int64_t const eta) {
        auto tor = Torrent{ prefs_, 1 };
        tor.update(std::array{ tr_quark{ TR_KEY_eta } }, std::array{ tr_variant{ eta } });
        return tor.eta();
    };

    EXPECT_EQ(std::optional{ time_t{ 0 } }, eta_of(0));
    for (auto const eta : { int64_t{ TR_ETA_NOT_AVAIL }, int64_t{ TR_ETA_UNKNOWN }, int64_t{ -3 } }) {
        EXPECT_EQ(std::nullopt, eta_of(eta)) << eta;
    }
}

TEST_F(AppTorrentTest, ignoresUnknownKeysAndWrongTypes)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(make_full_row()).any());

    // untracked keys
    EXPECT_TRUE(tor.update(make_row(TR_KEY_id, tr_variant{ 2 })).none());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_magnet_link, tr_variant{ "magnet:?xt=urn:btih:00"sv })).none());
    EXPECT_TRUE(tor.update(make_row("a_key_from_a_newer_session"sv, tr_variant{ 2 })).none());
    EXPECT_EQ(tor.id(), 1);

    // wrong types keep the old values
    EXPECT_TRUE(tor.update(make_row(TR_KEY_name, tr_variant{ 42 })).none());
    EXPECT_EQ(tor.name(), "a name"sv);
    EXPECT_TRUE(tor.update(make_row(TR_KEY_total_size, tr_variant{ "lots"sv })).none());
    EXPECT_EQ(tor.total_size(), Storage(32, Storage::Units::Bytes));
    EXPECT_TRUE(tor.update(make_row(TR_KEY_files, tr_variant{ "not a list"sv })).none());
    EXPECT_EQ(std::size(tor.files()), 2U);
    EXPECT_TRUE(tor.update(make_row(TR_KEY_hash_string, tr_variant{ "not a hash"sv })).none());
    EXPECT_EQ(tor.hash_string(), HashString);

    // enum values out of range
    EXPECT_TRUE(tor.update(make_row(TR_KEY_status, tr_variant{ 99 })).none());
    EXPECT_EQ(tor.activity(), TR_STATUS_DOWNLOAD);
    EXPECT_TRUE(tor.update(make_row(TR_KEY_error, tr_variant{ -1 })).none());
    EXPECT_EQ(tor.error_code(), tr_stat::Error::TrackerWarning);
    EXPECT_TRUE(tor.update(make_row(TR_KEY_bandwidth_priority, tr_variant{ 2 })).none());
    EXPECT_EQ(tor.bandwidth_priority(), TR_PRI_HIGH);
}

TEST_F(AppTorrentTest, partialRowLeavesOtherFieldsIntact)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(make_full_row()).any());

    auto const changed = tor.update(make_row(TR_KEY_status, tr_variant{ static_cast<int64_t>(TR_STATUS_SEED) }));

    EXPECT_EQ(changed, Torrent::fields<TR_KEY_status>());
    EXPECT_TRUE(tor.is_seeding());
    EXPECT_EQ(tor.name(), "a name"sv);
    EXPECT_EQ(tor.total_size(), Storage(32, Storage::Units::Bytes));
    EXPECT_EQ(std::size(tor.files()), 2U);
}

TEST_F(AppTorrentTest, metadataPercentFromCounts)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_EQ(tor.update(make_metadata_row(500, 1000)), (Torrent::fields<TR_KEY_metadata_have, TR_KEY_metadata_size>()));
    EXPECT_EQ(tor.metadata_percent_complete(), (Percent{ 500U, 1000U }));
    EXPECT_FALSE(tor.has_metadata());

    EXPECT_EQ(tor.update(make_row(TR_KEY_metadata_have, tr_variant{ 1000 })), Torrent::fields<TR_KEY_metadata_have>());
    EXPECT_TRUE(tor.has_metadata());
}

// no peer has reported the size yet
TEST_F(AppTorrentTest, metadataSizeZeroIsUnknown)
{
    auto tor = Torrent{ prefs_, 1 };
    tor.update(make_metadata_row(0, 0));
    EXPECT_EQ(tor.metadata_percent_complete(), Percent{});
    EXPECT_FALSE(tor.has_metadata());
}

// 3.00 answers each key it doesn't know with 0
TEST_F(AppTorrentTest, zeroCountsFallBackToTheDoubles)
{
    auto row = make_metadata_row(0, 0);
    row.try_emplace(TR_KEY_checked_bytes, 0);
    row.try_emplace(TR_KEY_metadata_percent_complete, 1.0);
    row.try_emplace(TR_KEY_recheck_progress, 0.25);

    auto tor = Torrent{ prefs_, 1 };
    tor.update(row);
    EXPECT_TRUE(tor.has_metadata());
    EXPECT_EQ(tor.recheck_progress(), (Percent{ 1U, 4U }));
}

// daemons that predate `metadata_have` and `metadata_size`
TEST_F(AppTorrentTest, metadataPercentFallsBackToTheDouble)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(make_row(TR_KEY_metadata_percent_complete, tr_variant{ 0.5 })).any());
    EXPECT_EQ(tor.metadata_percent_complete(), (Percent{ 1U, 2U }));
    EXPECT_FALSE(tor.has_metadata());

    EXPECT_TRUE(tor.update(make_row(TR_KEY_metadata_percent_complete, tr_variant{ 1.0 })).any());
    EXPECT_TRUE(tor.has_metadata());
}

TEST_F(AppTorrentTest, showsSpeedsWhileTransferring)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_FALSE(tor.shows_speed_down());
    EXPECT_FALSE(tor.shows_speed_up());

    // a magnet's metadata peer isn't a transfer
    tor.update(make_row(TR_KEY_peers_sending_to_us, tr_variant{ 1 }));
    EXPECT_FALSE(tor.shows_speed_down());
    EXPECT_FALSE(tor.shows_speed_up());

    tor.update(make_metadata_row(1000, 1000));
    EXPECT_TRUE(tor.shows_speed_down());
    EXPECT_TRUE(tor.shows_speed_up());

    tor.update(make_row(TR_KEY_peers_sending_to_us, tr_variant{ 0 }));
    tor.update(make_row(TR_KEY_peers_getting_from_us, tr_variant{ 1 }));
    EXPECT_FALSE(tor.shows_speed_down());
    EXPECT_TRUE(tor.shows_speed_up());

    tor.update(make_row(TR_KEY_peers_getting_from_us, tr_variant{ 0 }));
    tor.update(make_row(TR_KEY_webseeds_sending_to_us, tr_variant{ 1 }));
    EXPECT_TRUE(tor.shows_speed_down());
    EXPECT_TRUE(tor.shows_speed_up());
}

TEST_F(AppTorrentTest, percentsFromByteCounts)
{
    auto row = make_metadata_row(1000, 1000);
    row.try_emplace(TR_KEY_size_when_done, 100);
    row.try_emplace(TR_KEY_left_until_done, 25);
    row.try_emplace(TR_KEY_have_valid, 60);
    row.try_emplace(TR_KEY_have_unchecked, 15);
    row.try_emplace(TR_KEY_total_size, 200);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());
    EXPECT_EQ(tor.percent_done(), (Percent{ 75U, 100U }));
    EXPECT_EQ(tor.percent_complete(), (Percent{ 75U, 200U }));
}

// every size is 0 until the metadata arrives, which would read as complete
TEST_F(AppTorrentTest, percentsNeedMetadata)
{
    auto row = make_metadata_row(0, 0);
    row.try_emplace(TR_KEY_size_when_done, 0);
    row.try_emplace(TR_KEY_left_until_done, 0);
    row.try_emplace(TR_KEY_total_size, 0);
    row.try_emplace(TR_KEY_checked_bytes, 0);

    auto tor = Torrent{ prefs_, 1 };
    tor.update(row);
    EXPECT_FALSE(tor.percent_done().is_complete());
    EXPECT_FALSE(tor.percent_complete().is_complete());
    EXPECT_FALSE(tor.recheck_progress().is_complete());
}

TEST_F(AppTorrentTest, recheckProgressFromCheckedBytes)
{
    auto row = make_metadata_row(1000, 1000);
    row.try_emplace(TR_KEY_total_size, 200);
    row.try_emplace(TR_KEY_checked_bytes, 50);
    row.try_emplace(TR_KEY_recheck_progress, 0.9);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());
    EXPECT_EQ(tor.recheck_progress(), (Percent{ 50U, 200U }));
}

// daemons that predate `checked_bytes`
TEST_F(AppTorrentTest, recheckProgressFallsBackToTheDouble)
{
    auto row = tr_variant::Map{ 2U };
    row.try_emplace(TR_KEY_metadata_percent_complete, 1.0);
    row.try_emplace(TR_KEY_recheck_progress, 0.25);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());
    EXPECT_EQ(tor.recheck_progress(), (Percent{ 1U, 4U }));
}

TEST_F(AppTorrentTest, peerProgressFromHaveTotal)
{
    auto row = make_metadata_row(1000, 1000);
    row.try_emplace(TR_KEY_total_size, 200);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());

    auto peer = tr::app::Peer{};
    peer.have_total = 50U;
    peer.progress = 0.9;
    EXPECT_EQ(tor.peer_progress(peer), (Percent{ 50U, 200U }));
}

// `have_total` and `total_size` are both 0 until the metadata arrives
TEST_F(AppTorrentTest, peerProgressBeforeMetadataUsesTheDouble)
{
    auto tor = Torrent{ prefs_, 1 };
    tor.update(make_metadata_row(0, 0));

    auto peer = tr::app::Peer{};
    peer.have_total = 0U;
    peer.progress = 1.0;
    EXPECT_TRUE(tor.peer_progress(peer).is_complete());
}

// daemons that predate `have_total`
TEST_F(AppTorrentTest, peerProgressFallsBackToTheDouble)
{
    auto row = tr_variant::Map{ 2U };
    row.try_emplace(TR_KEY_metadata_percent_complete, 1.0);
    row.try_emplace(TR_KEY_total_size, 200);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());

    auto peer = tr::app::Peer{};
    peer.progress = 0.25;
    EXPECT_EQ(tor.peer_progress(peer), (Percent{ 1U, 4U }));
}

TEST_F(AppTorrentTest, currentDirFallsBackToTheDownloadDir)
{
    auto tor = Torrent{ prefs_, 1 };
    auto const download_changed = tor.update(make_row(TR_KEY_download_dir, tr_variant{ "/downloads"sv }));
    EXPECT_EQ(download_changed, Torrent::fields<TR_KEY_download_dir>());
    EXPECT_EQ(tor.current_dir(), "/downloads"sv);

    auto const current_changed = tor.update(make_row(TR_KEY_current_dir, tr_variant{ "/incomplete"sv }));
    EXPECT_EQ(current_changed, Torrent::fields<TR_KEY_current_dir>());
    EXPECT_EQ(tor.current_dir(), "/incomplete"sv);
}

TEST_F(AppTorrentTest, uploadRatioDecodesTheWireStates)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_EQ(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ 0.5 })), Torrent::fields<TR_KEY_upload_ratio>());
    EXPECT_EQ(tor.upload_ratio(), (Ratio{ 1U, 2U }));

    // every change is reported; a view picks the grain it redraws at, e.g. `Ratio`'s hundredths
    EXPECT_EQ(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ 0.5049 })), Torrent::fields<TR_KEY_upload_ratio>());
    EXPECT_EQ(tor.upload_ratio(), (Ratio{ 1U, 2U }));

    // -1 is none and -2 is infinite
    EXPECT_EQ(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ -1.0 })), Torrent::fields<TR_KEY_upload_ratio>());
    EXPECT_TRUE(tor.upload_ratio().is_none());
    EXPECT_EQ(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ -2 })), Torrent::fields<TR_KEY_upload_ratio>());
    EXPECT_TRUE(tor.upload_ratio().is_infinite());
}

TEST_F(AppTorrentTest, filesAndFileStatsShareOneBit)
{
    auto tor = Torrent{ prefs_, 1 };

    // file_stats can arrive before files, e.g. from a stats poll
    auto changed = tor.update(make_row(TR_KEY_file_stats, make_list(make_file_stat(5, TR_PRI_NORMAL, true))));
    EXPECT_EQ(changed, (Torrent::fields<TR_KEY_files, TR_KEY_file_count>()));
    ASSERT_EQ(std::size(tor.files()), 1U);
    EXPECT_EQ(tor.files()[0].have, 5U);
    EXPECT_TRUE(std::empty(tor.files()[0].name));
    EXPECT_TRUE(std::empty(tor.named_files()));

    changed = tor.update(make_row(TR_KEY_files, make_list(make_file("a.txt"sv, 10))));
    EXPECT_EQ(changed, Torrent::fields<TR_KEY_files>());
    ASSERT_EQ(std::size(tor.files()), 1U);
    EXPECT_EQ(std::size(tor.named_files()), 1U);
    EXPECT_EQ(tor.files()[0].name, "a.txt");
    EXPECT_EQ(tor.files()[0].size, 10U);
    EXPECT_EQ(tor.files()[0].have, 5U);

    // an unchanged list is no change
    EXPECT_TRUE(tor.update(make_row(TR_KEY_files, make_list(make_file("a.txt"sv, 10)))).none());

    // a changed entry is
    changed = tor.update(make_row(TR_KEY_file_stats, make_list(make_file_stat(10, TR_PRI_NORMAL, true))));
    EXPECT_EQ(changed, Torrent::fields<TR_KEY_files>());
    EXPECT_EQ(tor.files()[0].have, 10U);

    // and so is a changed length, which renumbers the entries
    changed = tor.update(make_row(TR_KEY_files, make_list(make_file("a.txt"sv, 10), make_file("b.txt"sv, 20))));
    EXPECT_EQ(changed, (Torrent::fields<TR_KEY_files, TR_KEY_file_count>()));
    ASSERT_EQ(std::size(tor.files()), 2U);
    EXPECT_EQ(tor.files()[1].index, 1U);
}

TEST_F(AppTorrentTest, trackersAndTrackerStatsAreSeparateLists)
{
    auto tor = Torrent{ prefs_, 1 };

    auto changed = tor.update(make_row(TR_KEY_trackers, make_list(make_tracker("https://a.example.com/"sv, "a"sv, 0))));
    EXPECT_EQ(changed, Torrent::fields<TR_KEY_trackers>());
    EXPECT_EQ(tor.sitenames(), pooled({ "a" }));

    EXPECT_TRUE(tor.update(make_row(TR_KEY_trackers, make_list(make_tracker("https://a.example.com/"sv, "a"sv, 0)))).none());

    // the stats include the session's default trackers
    auto stats = make_tracker("https://a.example.com/"sv, "a"sv, 0);
    stats.try_emplace(TR_KEY_seeder_count, 7);
    stats.try_emplace(TR_KEY_announce_state, static_cast<int64_t>(TR_TRACKER_ACTIVE));
    changed = tor.update(
        make_row(TR_KEY_tracker_stats, make_list(std::move(stats), make_tracker("https://b.example.com/"sv, "b"sv, 1))));
    EXPECT_EQ(changed, Torrent::fields<TR_KEY_tracker_stats>());
    EXPECT_EQ(std::size(tor.trackers()), 1U);
    EXPECT_EQ(tor.sitenames(), pooled({ "a" }));
    ASSERT_EQ(std::size(tor.tracker_stats()), 2U);
    EXPECT_EQ(tor.tracker_stats()[0].seeder_count, 7);
    EXPECT_EQ(tor.tracker_stats()[0].announce_state, TR_TRACKER_ACTIVE);
}

TEST_F(AppTorrentTest, sitenamesAreSortedUniqueAndDerivedWhenMissing)
{
    auto tor = Torrent{ prefs_, 1 };

    // the third tracker has no sitename, as sessions older than 4.0 report
    auto const changed = tor.update(make_row(
        TR_KEY_trackers,
        make_list(
            make_tracker("https://zed.example.com/"sv, "zed"sv, 0),
            make_tracker("https://alpha.example.com/"sv, "alpha"sv, 1),
            make_tracker("https://announce.mid.org/"sv, ""sv, 1),
            make_tracker("https://mid.example.com/"sv, "mid"sv, 2))));
    EXPECT_EQ(changed, Torrent::fields<TR_KEY_trackers>());

    EXPECT_EQ(tor.sitenames(), pooled({ "alpha", "mid", "zed" }));
    EXPECT_TRUE(tor.includes_tracker("mid"sv));
    EXPECT_FALSE(tor.includes_tracker("example"sv));
}

TEST_F(AppTorrentTest, aTrackerWithoutAHostHasNoSitename)
{
    auto tor = Torrent{ prefs_, 1 };
    tor.update(make_row(
        TR_KEY_trackers,
        make_list(make_tracker("udp://:6969/announce"sv, ""sv, 0), make_tracker("https://a.example.com/"sv, "a"sv, 1))));
    EXPECT_EQ(tor.sitenames(), pooled({ "a" }));
}

TEST_F(AppTorrentTest, derivedSitenamesFollowTheirAnnounceUrls)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(make_row(
                               TR_KEY_trackers,
                               make_list(
                                   make_tracker("https://tracker.alpha.org/"sv, ""sv, 0),
                                   make_tracker("https://tracker.beta.org/"sv, ""sv, 1))))
                    .any());
    EXPECT_EQ(tor.sitenames(), pooled({ "alpha", "beta" }));

    // removing the first tracker loads the second into its entry
    EXPECT_TRUE(tor.update(make_row(TR_KEY_trackers, make_list(make_tracker("https://tracker.beta.org/"sv, ""sv, 1)))).any());
    EXPECT_EQ(tor.sitenames(), pooled({ "beta" }));
}

TEST_F(AppTorrentTest, torrentsOnOneTrackerShareOneSitename)
{
    static auto constexpr Announce = "https://tracker.example.com/announce"sv;

    auto const trackers = [](std::string_view const sitename) {
        return make_row(TR_KEY_trackers, make_list(make_tracker(Announce, sitename)));
    };

    auto tor_a = Torrent{ prefs_, 1 };
    auto tor_b = Torrent{ prefs_, 2 };
    auto tor_derived = Torrent{ prefs_, 3 };
    EXPECT_TRUE(tor_a.update(trackers("example"sv)).any());
    EXPECT_TRUE(tor_b.update(trackers("example"sv)).any());
    EXPECT_TRUE(tor_derived.update(trackers({})).any());

    ASSERT_EQ(std::size(tor_a.sitenames()), 1U);
    ASSERT_EQ(std::size(tor_b.sitenames()), 1U);
    ASSERT_EQ(std::size(tor_derived.sitenames()), 1U);

    // equal shared_strings have one pooled copy of the text
    EXPECT_EQ(tor_a.sitenames().front(), tor_b.sitenames().front());
    EXPECT_EQ(tor_a.sitenames().front(), tor_derived.sitenames().front());
    EXPECT_EQ(tor_a.sitenames().front().c_str(), tor_b.sitenames().front().c_str());
    EXPECT_EQ(tor_a.sitenames().front().c_str(), tor_derived.sitenames().front().c_str());
}

TEST_F(AppTorrentTest, torrentsShareTheirRepeatedStrings)
{
    auto const make_shared_row = [] {
        auto stat = make_tracker("https://tracker.example.com/announce"sv, "example"sv);
        stat.try_emplace(TR_KEY_host, "tracker.example.com:443"sv);
        stat.try_emplace(TR_KEY_last_announce_result, "Success"sv);
        stat.try_emplace(TR_KEY_last_scrape_result, "Tracker gave HTTP response code 404"sv);

        auto peer = make_peer("10.0.0.1"sv, 100);
        peer.try_emplace(TR_KEY_client_name, "Transmission 4.0.6"sv);

        auto row = tr_variant::Map{ 5U };
        row.try_emplace(TR_KEY_labels, make_list("red"sv));
        row.try_emplace(TR_KEY_peers, make_list(std::move(peer)));
        row.try_emplace(TR_KEY_primary_mime_type, "text/plain"sv);
        row.try_emplace(TR_KEY_tracker_list, "https://tracker.example.com/announce\n"sv);
        row.try_emplace(TR_KEY_tracker_stats, make_list(std::move(stat)));
        return row;
    };

    auto tor_a = Torrent{ prefs_, 1 };
    auto tor_b = Torrent{ prefs_, 2 };
    EXPECT_TRUE(tor_a.update(make_shared_row()).any());
    EXPECT_TRUE(tor_b.update(make_shared_row()).any());

    ASSERT_EQ(std::size(tor_a.labels()), 1U);
    ASSERT_EQ(std::size(tor_b.labels()), 1U);
    ASSERT_EQ(std::size(tor_a.peers()), 1U);
    ASSERT_EQ(std::size(tor_b.peers()), 1U);
    ASSERT_EQ(std::size(tor_a.tracker_stats()), 1U);
    ASSERT_EQ(std::size(tor_b.tracker_stats()), 1U);

    auto const expect_shared = [](tr::shared_string const& lhs, tr::shared_string const& rhs, std::string_view const text) {
        EXPECT_EQ(lhs, text);
        EXPECT_EQ(lhs.c_str(), rhs.c_str());
    };

    auto const& stat_a = tor_a.tracker_stats().front();
    auto const& stat_b = tor_b.tracker_stats().front();
    expect_shared(stat_a.host, stat_b.host, "tracker.example.com:443"sv);
    expect_shared(stat_a.last_announce_result, stat_b.last_announce_result, "Success"sv);
    expect_shared(stat_a.last_scrape_result, stat_b.last_scrape_result, "Tracker gave HTTP response code 404"sv);
    expect_shared(tor_a.labels().front(), tor_b.labels().front(), "red"sv);
    expect_shared(tor_a.peers().front().client_name, tor_b.peers().front().client_name, "Transmission 4.0.6"sv);
    expect_shared(tor_a.primary_mime_type(), tor_b.primary_mime_type(), "text/plain"sv);
    expect_shared(tor_a.tracker_list(), tor_b.tracker_list(), "https://tracker.example.com/announce\n"sv);
}

TEST_F(AppTorrentTest, knownPeersReportListChanges)
{
    auto peer = make_peer("10.0.0.1"sv, 0);
    peer.try_emplace(TR_KEY_is_connected, false);
    peer.try_emplace(TR_KEY_is_connectable, false);
    peer.try_emplace(TR_KEY_fruitless_count, 3);
    peer.try_emplace(TR_KEY_next_attempt_time, 1'700'000'100);
    peer.try_emplace(TR_KEY_from_first, "dht"sv);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_EQ(tor.update(make_row(TR_KEY_known_peers, make_list(std::move(peer)))), Torrent::fields<TR_KEY_known_peers>());
    ASSERT_EQ(std::size(tor.known_peers()), 1U);
    auto const& known = tor.known_peers().front();
    EXPECT_FALSE(known.is_connected);
    EXPECT_EQ(known.is_connectable, std::optional{ false });
    EXPECT_EQ(known.fruitless_count, 3U);
    EXPECT_EQ(known.next_attempt_time, time_t{ 1'700'000'100 });
    EXPECT_EQ(known.from_first, "dht"sv);
    EXPECT_TRUE(std::empty(tor.peers()));

    // another peer takes the slot, and the session does not know whether it is connectable
    auto next = make_peer("10.0.0.2"sv, 0);
    next.try_emplace(TR_KEY_is_connected, false);
    next.try_emplace(TR_KEY_is_connectable, nullptr);
    next.try_emplace(TR_KEY_is_seed, true);
    std::ignore = tor.update(make_row(TR_KEY_known_peers, make_list(std::move(next))));
    ASSERT_EQ(std::size(tor.known_peers()), 1U);
    EXPECT_FALSE(tor.known_peers().front().is_connectable.has_value());
    EXPECT_EQ(tor.known_peers().front().is_seed, std::optional{ true });
}

// sessions without `known_peers` send no `is_connected` either
TEST_F(AppTorrentTest, aPeerIsConnectedUnlessTheSessionSaysOtherwise)
{
    auto tor = Torrent{ prefs_, 1 };
    std::ignore = tor.update(make_row(TR_KEY_peers, make_list(make_peer("10.0.0.1"sv, 100))));
    ASSERT_EQ(std::size(tor.peers()), 1U);
    EXPECT_TRUE(tor.peers().front().is_connected);
    EXPECT_TRUE(std::empty(tor.known_peers()));
}

TEST_F(AppTorrentTest, peersAndWebseedsReportListChanges)
{
    auto tor = Torrent{ prefs_, 1 };

    EXPECT_EQ(tor.update(make_row(TR_KEY_peers, make_list(make_peer("10.0.0.1"sv, 100)))), Torrent::fields<TR_KEY_peers>());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_peers, make_list(make_peer("10.0.0.1"sv, 100)))).none());
    EXPECT_EQ(tor.update(make_row(TR_KEY_peers, make_list(make_peer("10.0.0.1"sv, 200)))), Torrent::fields<TR_KEY_peers>());
    EXPECT_EQ(tor.peers()[0].rate_to_client, Speed(200, Speed::Units::Byps));
    EXPECT_EQ(tor.update(make_row(TR_KEY_peers, tr_variant::Vector{})), Torrent::fields<TR_KEY_peers>());
    EXPECT_TRUE(std::empty(tor.peers()));

    EXPECT_EQ(
        tor.update(make_row(TR_KEY_webseeds_ex, make_list(make_webseed("https://w.example.com/"sv, false, 0)))),
        Torrent::fields<TR_KEY_webseeds_ex>());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_webseeds_ex, make_list(make_webseed("https://w.example.com/"sv, false, 0)))).none());
    EXPECT_EQ(
        tor.update(make_row(TR_KEY_webseeds_ex, make_list(make_webseed("https://w.example.com/"sv, true, 50)))),
        Torrent::fields<TR_KEY_webseeds_ex>());
    EXPECT_TRUE(tor.webseeds()[0].is_downloading);
    EXPECT_EQ(tor.webseeds()[0].download_speed, Speed(50, Speed::Units::Byps));
}

TEST_F(AppTorrentTest, sharedStringsArePooled)
{
    auto const before = tr::shared_string::pool_size();

    auto a = Torrent{ prefs_, 1 };
    auto b = Torrent{ prefs_, 2 };
    EXPECT_EQ(a.update(make_row(TR_KEY_download_dir, tr_variant{ "/same/dir"sv })), Torrent::fields<TR_KEY_download_dir>());
    EXPECT_EQ(b.update(make_row(TR_KEY_download_dir, tr_variant{ "/same/dir"sv })), Torrent::fields<TR_KEY_download_dir>());

    EXPECT_EQ(a.download_dir(), b.download_dir());
    EXPECT_EQ(tr::shared_string::pool_size(), before + 1U);
}

TEST_F(AppTorrentTest, effectiveSeedRatioFollowsModeAndPrefs)
{
    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(make_row(TR_KEY_seed_ratio_limit, tr_variant{ 1.5 })).any());

    // global mode defers to the session prefs
    prefs_.set(TR_KEY_seed_ratio_limited, false);
    EXPECT_EQ(tor.effective_seed_ratio(), std::nullopt);
    prefs_.set(TR_KEY_seed_ratio_limited, true);
    prefs_.set(TR_KEY_seed_ratio_limit, 2.0);
    EXPECT_EQ(tor.effective_seed_ratio(), 2.0);

    // single mode uses the torrent's own limit
    EXPECT_TRUE(tor.update(make_row(TR_KEY_seed_ratio_mode, tr_variant{ static_cast<int64_t>(TR_RATIOLIMIT_SINGLE) })).any());
    EXPECT_EQ(tor.effective_seed_ratio(), 1.5);

    // unlimited mode has none
    EXPECT_TRUE(
        tor.update(make_row(TR_KEY_seed_ratio_mode, tr_variant{ static_cast<int64_t>(TR_RATIOLIMIT_UNLIMITED) })).any());
    EXPECT_EQ(tor.effective_seed_ratio(), std::nullopt);
}

TEST_F(AppTorrentTest, seedRatioPercentDoneFollowsTheUploadRatio)
{
    auto row = make_metadata_row(1000, 1000);
    row.try_emplace(TR_KEY_left_until_done, 0);
    row.try_emplace(TR_KEY_upload_ratio, 0.5);
    row.try_emplace(TR_KEY_is_finished, false);
    row.try_emplace(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE));
    row.try_emplace(TR_KEY_seed_ratio_limit, 2.0);

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());

    // done, unfinished, and a quarter of the way to a 2.0 ratio
    EXPECT_EQ(tor.seed_ratio_percent_done(), (Percent{ 1U, 4U }));

    // the exact ratio, not its hundredths: 1.996 is short of 2.0
    EXPECT_TRUE(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ 1.996 })).any());
    EXPECT_FALSE(tor.seed_ratio_percent_done().is_complete());

    // uploading past the goal caps at the goal
    EXPECT_TRUE(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ 3.0 })).any());
    EXPECT_TRUE(tor.seed_ratio_percent_done().is_complete());

    // a ratio with no number has nothing left to reach
    EXPECT_TRUE(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ -1.0 })).any());
    EXPECT_TRUE(tor.seed_ratio_percent_done().is_complete());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_upload_ratio, tr_variant{ 0.5 })).any());

    // not done yet: the ratio doesn't apply
    EXPECT_TRUE(tor.update(make_row(TR_KEY_left_until_done, tr_variant{ 10 })).any());
    EXPECT_TRUE(tor.seed_ratio_percent_done().is_complete());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_left_until_done, tr_variant{ 0 })).any());

    // finished: the ratio's been met
    EXPECT_TRUE(tor.update(make_row(TR_KEY_is_finished, tr_variant{ true })).any());
    EXPECT_TRUE(tor.seed_ratio_percent_done().is_complete());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_is_finished, tr_variant{ false })).any());

    // no ratio applies
    EXPECT_TRUE(
        tor.update(make_row(TR_KEY_seed_ratio_mode, tr_variant{ static_cast<int64_t>(TR_RATIOLIMIT_UNLIMITED) })).any());
    EXPECT_TRUE(tor.seed_ratio_percent_done().is_complete());

    // the session's ratio applies in global mode
    EXPECT_TRUE(tor.update(make_row(TR_KEY_seed_ratio_mode, tr_variant{ static_cast<int64_t>(TR_RATIOLIMIT_GLOBAL) })).any());
    prefs_.set(TR_KEY_seed_ratio_limited, true);
    prefs_.set(TR_KEY_seed_ratio_limit, 1.0);
    EXPECT_EQ(tor.seed_ratio_percent_done(), (Percent{ 1U, 2U }));

    // a zero goal is always met
    prefs_.set(TR_KEY_seed_ratio_limit, 0.0);
    EXPECT_TRUE(tor.seed_ratio_percent_done().is_complete());
}

TEST_F(AppTorrentTest, activityPercentDoneFollowsTheActivity)
{
    auto row = make_metadata_row(1000, 1000);
    row.try_emplace(TR_KEY_left_until_done, 0);
    row.try_emplace(TR_KEY_size_when_done, 100);
    row.try_emplace(TR_KEY_upload_ratio, 0.5);
    row.try_emplace(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE));
    row.try_emplace(TR_KEY_seed_ratio_limit, 2.0);
    row.try_emplace(TR_KEY_status, static_cast<int64_t>(TR_STATUS_SEED));

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());

    // seeding toward a ratio shows the ratio's progress
    EXPECT_EQ(tor.activity_percent_done(), (Percent{ 1U, 4U }));

    // seeding without one shows the download's
    EXPECT_TRUE(
        tor.update(make_row(TR_KEY_seed_ratio_mode, tr_variant{ static_cast<int64_t>(TR_RATIOLIMIT_UNLIMITED) })).any());
    EXPECT_TRUE(tor.activity_percent_done().is_complete());

    // and so does downloading, whatever the ratio
    EXPECT_TRUE(tor.update(make_row(TR_KEY_seed_ratio_mode, tr_variant{ static_cast<int64_t>(TR_RATIOLIMIT_SINGLE) })).any());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_status, tr_variant{ static_cast<int64_t>(TR_STATUS_DOWNLOAD) })).any());
    EXPECT_TRUE(tor.update(make_row(TR_KEY_left_until_done, tr_variant{ 25 })).any());
    EXPECT_EQ(tor.activity_percent_done(), (Percent{ 75U, 100U }));
}

// a magnet's only progress until its metadata arrives
TEST_F(AppTorrentTest, activityPercentDoneOfAMagnetIsItsMetadata)
{
    auto row = make_metadata_row(250, 1000);
    row.try_emplace(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD));

    auto tor = Torrent{ prefs_, 1 };
    EXPECT_TRUE(tor.update(row).any());
    EXPECT_EQ(tor.activity_percent_done(), (Percent{ 1U, 4U }));
}

TEST_F(AppTorrentTest, fieldMasksCombine)
{
    constexpr auto Mask = Torrent::fields<TR_KEY_name, TR_KEY_status>();
    static_assert(Mask.count() == 2U);
    static_assert((Mask & Torrent::fields<TR_KEY_status>()).any());
    static_assert((Mask & Torrent::fields<TR_KEY_eta>()).none());
    static_assert((Mask | Torrent::fields<TR_KEY_eta>()).count() == 3U);

    // keys that feed one member name its one bit
    static_assert(Torrent::fields<TR_KEY_files>() == Torrent::fields<TR_KEY_file_stats>());
    static_assert(Torrent::fields<TR_KEY_files, TR_KEY_file_stats>().count() == 1U);

    static_assert((Torrent::active_peer_count_fields() & Torrent::fields<TR_KEY_webseeds_sending_to_us>()).any());
    static_assert((Torrent::shows_speed_fields() & Torrent::fields<TR_KEY_metadata_size>()).any());
    static_assert((Torrent::activity_percent_done_fields() & Torrent::fields<TR_KEY_seed_ratio_mode>()).any());
    static_assert((Torrent::activity_percent_done_fields() & Torrent::fields<TR_KEY_metadata_size>()).any());
    static_assert((Torrent::seed_ratio_percent_done_fields() & Torrent::fields<TR_KEY_metadata_size>()).any());
    static_assert((Torrent::percent_complete_fields() & Torrent::fields<TR_KEY_have_unchecked>()).any());
}
