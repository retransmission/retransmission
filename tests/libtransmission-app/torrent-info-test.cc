// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <ctime>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-info.h"
#include "libtransmission-app/torrent-status.h"
#include "libtransmission-app/torrent.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

namespace
{

using namespace std::literals;
using tr::app::Torrent;
using tr::app::TorrentInfo;
using tr::app::TorrentStatus;
using Storage = TorrentInfo::Storage;
using Percent = TorrentInfo::Percent;
using Ratio = TorrentInfo::Ratio;

constexpr auto Now = time_t{ 1'700'000'000 };

[[nodiscard]] Storage bytes(uint64_t const n)
{
    return Storage{ n, Storage::Units::Bytes };
}

// an entry of a torrent's `files`
[[nodiscard]] tr_variant::Map make_file(int64_t const size, int64_t const have, bool const wanted = true)
{
    auto file = tr_variant::Map{ 4U };
    file.try_emplace(TR_KEY_name, "file"sv);
    file.try_emplace(TR_KEY_length, size);
    file.try_emplace(TR_KEY_bytes_completed, have);
    file.try_emplace(TR_KEY_wanted, wanted);
    return file;
}

class AppTorrentInfoTest : public TransmissionTest
{
protected:
    // A torrent with `id` and `keyvals`. It has metadata unless `keyvals` say otherwise.
    template<typename... KeyVals>
    [[nodiscard]] Torrent const* add(tr_torrent_id_t const id, KeyVals... keyvals)
    {
        auto& tor = owned_.emplace_back(std::make_unique<Torrent>(prefs_, id));
        tor->update(make_row(id, kv(TR_KEY_metadata_percent_complete, 1.0), std::move(keyvals)...));
        return tor.get();
    }

    [[nodiscard]] static TorrentInfo info_of(std::vector<Torrent const*> const& torrents)
    {
        auto const info = tr::app::torrent_info(torrents, Now);
        EXPECT_TRUE(info);
        return info.value_or(TorrentInfo{});
    }

    tr::app::Prefs prefs_;

private:
    std::vector<std::unique_ptr<Torrent>> owned_;
};

} // namespace

TEST_F(AppTorrentInfoTest, noTorrentsHaveNoInfo)
{
    EXPECT_FALSE(tr::app::torrent_info({}, Now));
}

TEST_F(AppTorrentInfoTest, agreeingTorrentsShareTheirValues)
{
    auto const add_seed = [this](tr_torrent_id_t const id) {
        return add(
            id,
            kv(TR_KEY_download_dir, "/downloads"sv),
            kv(TR_KEY_hash_string, "f0e1d2c3b4a5968778695a4b3c2d1e0f10203040"sv),
            kv(TR_KEY_is_private, true),
            kv(TR_KEY_added_date, int64_t{ Now - 100 }),
            kv(TR_KEY_comment, "a comment"sv),
            kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }));
    };
    auto const* const a = add_seed(1);
    auto const* const b = add_seed(2);

    auto const info = info_of({ a, b });
    EXPECT_EQ("/downloads"sv, info.location);
    EXPECT_EQ("f0e1d2c3b4a5968778695a4b3c2d1e0f10203040"sv, info.hash.value_or(tr_sha1_string{}).sv());
    EXPECT_EQ(true, info.is_private);
    EXPECT_EQ(Now - 100, info.added);
    EXPECT_EQ("a comment"sv, info.comment);
    EXPECT_EQ((TorrentStatus{ .phrase = TorrentStatus::Phrase::Seeding }), info.state);
}

TEST_F(AppTorrentInfoTest, disagreeingTorrentsAreMixed)
{
    auto const* const a = add(
        1,
        kv(TR_KEY_download_dir, "/a"sv),
        kv(TR_KEY_hash_string, "f0e1d2c3b4a5968778695a4b3c2d1e0f10203040"sv),
        kv(TR_KEY_is_private, true),
        kv(TR_KEY_added_date, int64_t{ Now - 100 }),
        kv(TR_KEY_comment, "a"sv),
        kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }));
    auto const* const b = add(
        2,
        kv(TR_KEY_download_dir, "/b"sv),
        kv(TR_KEY_hash_string, "0000000000000000000000000000000000000001"sv),
        kv(TR_KEY_is_private, false),
        kv(TR_KEY_added_date, int64_t{ Now - 200 }),
        kv(TR_KEY_comment, "b"sv),
        kv(TR_KEY_status, int64_t{ TR_STATUS_DOWNLOAD }));

    auto const info = info_of({ a, b });
    EXPECT_FALSE(info.location);
    EXPECT_FALSE(info.hash);
    EXPECT_FALSE(info.is_private);
    EXPECT_FALSE(info.added);
    EXPECT_FALSE(info.comment);
    EXPECT_FALSE(info.state);
}

TEST_F(AppTorrentInfoTest, addedDatesAtOrBeforeTheEpochAreUnknown)
{
    auto const* const a = add(1, kv(TR_KEY_added_date, int64_t{ -5 }));
    auto const* const b = add(2, kv(TR_KEY_added_date, int64_t{ 0 }));

    EXPECT_EQ(time_t{}, info_of({ a }).added);
    EXPECT_EQ(time_t{}, info_of({ a, b }).added) << "unknown dates agree";
}

TEST_F(AppTorrentInfoTest, runningTimeIsTheTimeSinceTheSharedStart)
{
    using RunningTime = TorrentInfo::RunningTime;

    auto const* const a = add(1, kv(TR_KEY_status, int64_t{ TR_STATUS_DOWNLOAD }), kv(TR_KEY_start_date, int64_t{ Now - 60 }));
    auto const* const b = add(2, kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }), kv(TR_KEY_start_date, int64_t{ Now - 60 }));
    auto const* const c = add(3, kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }), kv(TR_KEY_start_date, int64_t{ Now - 90 }));
    auto const* const future = add(4, kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }), kv(TR_KEY_start_date, int64_t{ Now + 30 }));
    auto const* const later_future = add(
        5,
        kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }),
        kv(TR_KEY_start_date, int64_t{ Now + 60 }));

    EXPECT_EQ((RunningTime{ .phrase = RunningTime::Phrase::Duration, .seconds = 60 }), info_of({ a, b }).running_time);
    EXPECT_EQ((RunningTime{ .phrase = RunningTime::Phrase::Duration, .seconds = 0 }), info_of({ future }).running_time);
    EXPECT_FALSE(info_of({ a, c }).running_time) << "the start dates differ";
    EXPECT_FALSE(info_of({ future, later_future }).running_time) << "different future start dates disagree";
}

TEST_F(AppTorrentInfoTest, runningTimeIsTheStateWhenNothingRuns)
{
    using RunningTime = TorrentInfo::RunningTime;
    auto constexpr ShowsState = RunningTime{ .phrase = RunningTime::Phrase::State };

    auto const* const paused = add(
        1,
        kv(TR_KEY_status, int64_t{ TR_STATUS_STOPPED }),
        kv(TR_KEY_start_date, int64_t{ Now - 60 }));
    auto const* const paused_earlier = add(
        2,
        kv(TR_KEY_status, int64_t{ TR_STATUS_STOPPED }),
        kv(TR_KEY_start_date, int64_t{ Now - 90 }));
    auto const* const queued = add(
        3,
        kv(TR_KEY_status, int64_t{ TR_STATUS_DOWNLOAD_WAIT }),
        kv(TR_KEY_start_date, int64_t{ 0 }));
    // resumed into a full queue, or verifying, with the start date of an earlier run
    auto const* const requeued = add(
        4,
        kv(TR_KEY_status, int64_t{ TR_STATUS_DOWNLOAD_WAIT }),
        kv(TR_KEY_start_date, int64_t{ Now - 60 }));
    auto const* const verifying = add(
        5,
        kv(TR_KEY_status, int64_t{ TR_STATUS_CHECK }),
        kv(TR_KEY_start_date, int64_t{ Now - 90 }));

    EXPECT_EQ(ShowsState, info_of({ paused, paused_earlier }).running_time) << "every torrent is paused";
    EXPECT_EQ(ShowsState, info_of({ queued }).running_time) << "none has started";
    EXPECT_EQ(ShowsState, info_of({ requeued, verifying }).running_time) << "none is running";
}

TEST_F(AppTorrentInfoTest, runningTimeOfPausedAndRunningTorrentsIsMixedInAnyOrder)
{
    // started together, then one paused
    auto const* const paused = add(
        1,
        kv(TR_KEY_status, int64_t{ TR_STATUS_STOPPED }),
        kv(TR_KEY_start_date, int64_t{ Now - 60 }));
    auto const* const running = add(
        2,
        kv(TR_KEY_status, int64_t{ TR_STATUS_SEED }),
        kv(TR_KEY_start_date, int64_t{ Now - 60 }));

    EXPECT_FALSE(info_of({ paused, running }).running_time);
    EXPECT_FALSE(info_of({ running, paused }).running_time);
}

TEST_F(AppTorrentInfoTest, remainingTimeIsTheSharedEta)
{
    using RemainingTime = TorrentInfo::RemainingTime;

    auto const* const a = add(1, kv(TR_KEY_eta, int64_t{ 300 }));
    auto const* const b = add(2, kv(TR_KEY_eta, int64_t{ 300 }));
    auto const* const unknown = add(3, kv(TR_KEY_eta, int64_t{ TR_ETA_UNKNOWN }));

    EXPECT_EQ((RemainingTime{ .phrase = RemainingTime::Phrase::Duration, .seconds = 300 }), info_of({ a, b }).remaining_time);
    EXPECT_EQ((RemainingTime{ .phrase = RemainingTime::Phrase::Unknown }), info_of({ unknown }).remaining_time);
    EXPECT_FALSE(info_of({ a, unknown }).remaining_time);
}

TEST_F(AppTorrentInfoTest, remainingTimesWithoutADurationAgree)
{
    using RemainingTime = TorrentInfo::RemainingTime;

    auto const* const not_available = add(1, kv(TR_KEY_eta, int64_t{ TR_ETA_NOT_AVAIL }));
    auto const* const unknown = add(2, kv(TR_KEY_eta, int64_t{ TR_ETA_UNKNOWN }));

    EXPECT_EQ((RemainingTime{ .phrase = RemainingTime::Phrase::Unknown }), info_of({ not_available, unknown }).remaining_time);
}

TEST_F(AppTorrentInfoTest, lastActivityIsTheLatestTorrents)
{
    using LastActivity = TorrentInfo::LastActivity;

    auto const* const never = add(1, kv(TR_KEY_activity_date, int64_t{ 0 }));
    auto const* const just_now = add(2, kv(TR_KEY_activity_date, int64_t{ Now - LastActivity::NowSeconds + 1 }));
    auto const* const earlier = add(3, kv(TR_KEY_activity_date, int64_t{ Now - 600 }));

    EXPECT_EQ((LastActivity{ .phrase = LastActivity::Phrase::Never }), info_of({ never }).last_activity);
    EXPECT_EQ((LastActivity{ .phrase = LastActivity::Phrase::Now }), info_of({ never, just_now, earlier }).last_activity);
    EXPECT_EQ((LastActivity{ .phrase = LastActivity::Phrase::Ago, .seconds = 600 }), info_of({ never, earlier }).last_activity);
}

TEST_F(AppTorrentInfoTest, errorsCompareByKindAndMessage)
{
    using Error = TorrentInfo::Error;

    auto const* const ok = add(1);
    auto const* const warning = add(
        2,
        kv(TR_KEY_error, static_cast<int64_t>(tr_stat::Error::TrackerWarning)),
        kv(TR_KEY_error_string, "timed out"sv));
    auto const* const local = add(
        3,
        kv(TR_KEY_error, static_cast<int64_t>(tr_stat::Error::LocalError)),
        kv(TR_KEY_error_string, "timed out"sv));

    EXPECT_EQ(Error{}, info_of({ ok }).error);
    EXPECT_EQ(
        (Error{ .status = TorrentStatus{ .phrase = TorrentStatus::Phrase::TrackerWarning, .message = "timed out"sv } }),
        info_of({ warning }).error);
    EXPECT_FALSE(info_of({ warning, local }).error) << "same message, different kinds";
}

TEST_F(AppTorrentInfoTest, haveCountsWhatIsWanted)
{
    using Have = TorrentInfo::Have;

    // 2 bytes of a 6-byte wanted file, and 8 of a 10-byte unwanted one,
    // which the session's `have_valid` and `size_when_done` count
    auto const* const tor = add(
        1,
        kv(TR_KEY_files, make_list(make_file(6, 2), make_file(10, 8, false))),
        kv(TR_KEY_have_valid, int64_t{ 10 }),
        kv(TR_KEY_size_when_done, int64_t{ 14 }),
        kv(TR_KEY_desired_available, int64_t{ 1 }));

    auto const have = info_of({ tor }).have;
    ASSERT_TRUE(have);
    EXPECT_EQ(Have::Phrase::Partial, have->phrase);
    EXPECT_EQ(bytes(2), have->have);
    EXPECT_EQ(bytes(6), have->wanted);
    EXPECT_EQ((Percent{ 2, 6 }), have->done);
    EXPECT_EQ((Percent{ 3, 6 }), have->available);
}

// whole pieces can reach into unwanted files
TEST_F(AppTorrentInfoTest, availabilityStopsAtTheWantedSize)
{
    auto const* const tor = add(
        1,
        kv(TR_KEY_files, make_list(make_file(6, 2), make_file(10, 0, false))),
        kv(TR_KEY_desired_available, int64_t{ 8 }));

    auto const have = info_of({ tor }).have;
    ASSERT_TRUE(have);
    EXPECT_EQ((Percent{ 6, 6 }), have->available);
}

TEST_F(AppTorrentInfoTest, havePhraseFollowsTheWantedFilesAndUnverified)
{
    using Phrase = TorrentInfo::Have::Phrase;

    auto const* const done = add(1, kv(TR_KEY_files, make_list(make_file(6, 6), make_file(10, 3, false))));
    auto const* const partial = add(2, kv(TR_KEY_files, make_list(make_file(6, 0))));
    auto const* const unverified = add(
        3,
        kv(TR_KEY_files, make_list(make_file(6, 2))),
        kv(TR_KEY_have_unchecked, int64_t{ 2 }));

    for (
        auto const& [tor, phrase] : { std::pair{ done, Phrase::Done },
                                      std::pair{ partial, Phrase::Partial },
                                      std::pair{ unverified, Phrase::Unverified } }) {
        auto const have = info_of({ tor }).have;
        ASSERT_TRUE(have);
        EXPECT_EQ(phrase, have->phrase);
    }

    auto const have = info_of({ unverified }).have;
    ASSERT_TRUE(have);
    EXPECT_EQ(bytes(2), have->unverified);
}

TEST_F(AppTorrentInfoTest, haveWaitsForEveryFileList)
{
    auto const* const listed = add(1, kv(TR_KEY_files, make_list(make_file(6, 6))));
    auto const* const unlisted = add(2);

    // `file_stats` only: sized, but unnamed
    auto stat = tr_variant::Map{ 2U };
    stat.try_emplace(TR_KEY_bytes_completed, int64_t{ 6 });
    stat.try_emplace(TR_KEY_wanted, true);
    auto const* const unnamed = add(3, kv(TR_KEY_file_stats, make_list(std::move(stat))));

    EXPECT_TRUE(info_of({ listed }).have);
    EXPECT_FALSE(info_of({ unlisted }).have);
    EXPECT_FALSE(info_of({ unnamed }).have);
    EXPECT_FALSE(info_of({ listed, unlisted }).have);
}

TEST_F(AppTorrentInfoTest, sizeSumsTheTorrentsAndSharesTheirPieceSize)
{
    using Size = TorrentInfo::Size;

    auto const* const a = add(
        1,
        kv(TR_KEY_total_size, int64_t{ 1000 }),
        kv(TR_KEY_file_count, int64_t{ 2 }),
        kv(TR_KEY_piece_count, int64_t{ 4 }),
        kv(TR_KEY_piece_size, int64_t{ 256 }));
    auto const* const b = add(
        2,
        kv(TR_KEY_total_size, int64_t{ 500 }),
        kv(TR_KEY_file_count, int64_t{ 1 }),
        kv(TR_KEY_piece_count, int64_t{ 2 }),
        kv(TR_KEY_piece_size, int64_t{ 256 }));
    auto const* const c = add(
        3,
        kv(TR_KEY_total_size, int64_t{ 100 }),
        kv(TR_KEY_file_count, int64_t{ 1 }),
        kv(TR_KEY_piece_count, int64_t{ 1 }),
        kv(TR_KEY_piece_size, int64_t{ 128 }));

    auto const* const unfetched = add(4, kv(TR_KEY_total_size, int64_t{ 200 }), kv(TR_KEY_file_count, int64_t{ 1 }));
    auto const* const empty_sizes = add(5);

    EXPECT_EQ((Size{ .total = bytes(1500), .file_count = 3U, .piece_count = 6U, .piece_size = 256U }), info_of({ a, b }).size);
    EXPECT_EQ((Size{ .total = bytes(1600), .file_count = 4U, .piece_count = 7U }), info_of({ a, b, c }).size);
    EXPECT_EQ((Size{ .total = bytes(200), .file_count = 1U }), info_of({ unfetched }).size) << "zero piece_size is unknown";
    EXPECT_FALSE(info_of({ empty_sizes }).size) << "unpopulated sizes are unknown";
}

TEST_F(AppTorrentInfoTest, torrentsWithoutMetadataHaveNoSizes)
{
    auto const* const magnet = add(1, kv(TR_KEY_metadata_percent_complete, 0.5));
    auto const* const tor = add(
        2,
        kv(TR_KEY_total_size, int64_t{ 1000 }),
        kv(TR_KEY_file_count, int64_t{ 1 }),
        kv(TR_KEY_piece_count, int64_t{ 4 }),
        kv(TR_KEY_piece_size, int64_t{ 256 }),
        kv(TR_KEY_files, make_list(make_file(1000, 1000))));

    auto const magnet_info = info_of({ magnet });
    EXPECT_FALSE(magnet_info.size);
    EXPECT_FALSE(magnet_info.have);

    auto const both = info_of({ magnet, tor });
    EXPECT_EQ((TorrentInfo::Size{ .total = bytes(1000), .file_count = 1U, .piece_count = 4U, .piece_size = 256U }), both.size)
        << "only torrents with metadata count";
    ASSERT_TRUE(both.have);
    EXPECT_EQ(TorrentInfo::Have::Phrase::Done, both.have->phrase);
}

TEST_F(AppTorrentInfoTest, transfersAreSummed)
{
    auto const* const a = add(
        1,
        kv(TR_KEY_downloaded_ever, int64_t{ 100 }),
        kv(TR_KEY_corrupt_ever, int64_t{ 5 }),
        kv(TR_KEY_uploaded_ever, int64_t{ 50 }),
        kv(TR_KEY_size_when_done, int64_t{ 100 }));
    auto const* const b = add(
        2,
        kv(TR_KEY_downloaded_ever, int64_t{ 100 }),
        kv(TR_KEY_uploaded_ever, int64_t{ 250 }),
        kv(TR_KEY_size_when_done, int64_t{ 100 }));

    auto const info = info_of({ a, b });
    EXPECT_EQ(bytes(200), info.downloaded);
    EXPECT_EQ(bytes(5), info.discarded);
    EXPECT_EQ(bytes(300), info.uploaded);
    EXPECT_EQ((Ratio{ 300, 200 }), info.ratio);
}

TEST_F(AppTorrentInfoTest, originPhraseFollowsTheTrimmedCreatorAndTheDate)
{
    using Origin = TorrentInfo::Origin;
    using Phrase = Origin::Phrase;

    auto const* const both = add(1, kv(TR_KEY_creator, " mktorrent 1.1 "sv), kv(TR_KEY_date_created, int64_t{ Now }));
    auto const* const blank_creator = add(2, kv(TR_KEY_creator, "  "sv), kv(TR_KEY_date_created, int64_t{ Now }));
    auto const* const creator_only = add(3, kv(TR_KEY_creator, "mktorrent 1.1"sv));
    auto const* const neither = add(4);
    auto const* const negative_date = add(5, kv(TR_KEY_date_created, int64_t{ -5 }));

    EXPECT_EQ((Origin{ .phrase = Phrase::CreatedByOn, .creator = "mktorrent 1.1"sv, .date = Now }), info_of({ both }).origin);
    EXPECT_EQ((Origin{ .phrase = Phrase::CreatedOn, .date = Now }), info_of({ blank_creator }).origin);
    EXPECT_EQ((Origin{ .phrase = Phrase::CreatedBy, .creator = "mktorrent 1.1"sv }), info_of({ creator_only }).origin);
    EXPECT_EQ((Origin{ .phrase = Phrase::Unknown }), info_of({ neither }).origin);
    EXPECT_EQ((Origin{ .phrase = Phrase::Unknown }), info_of({ negative_date }).origin);
    EXPECT_EQ((Origin{ .phrase = Phrase::Unknown }), info_of({ neither, negative_date }).origin) << "unknown dates agree";
    EXPECT_EQ(info_of({ both }).origin, info_of({ both, both }).origin);
    EXPECT_FALSE(info_of({ both, creator_only }).origin) << "the dates differ";
}
