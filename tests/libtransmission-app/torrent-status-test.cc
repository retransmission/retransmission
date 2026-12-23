// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // int64_t, uint64_t
#include <optional>
#include <ostream>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_stat, tr_torrent_activity, tr_ratiolimit
#include <libtransmission/values.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-icon.h"
#include "libtransmission-app/torrent-status.h"
#include "libtransmission-app/torrent.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using namespace std::literals;
using tr::app::RemainingTime;
using tr::app::RowLook;
using tr::app::RowPart;
using tr::app::RowParts;
using tr::app::Torrent;
using tr::app::TorrentProgress;
using tr::app::TorrentStatus;
using tr::app::TransferIndicator;
using tr::Values::Percent;
using tr::Values::Ratio;
using tr::Values::Storage;
using Phrase = TorrentStatus::Phrase;
using ProgressPhrase = TorrentProgress::Phrase;
using Tone = RowLook::Tone;

namespace tr::app
{
// so failures print the values instead of their bytes
// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(TorrentStatus const& status, std::ostream* const os)
{
    *os << "{ phrase " << static_cast<int>(status.phrase) << ", active " << status.active_count << ", connected "
        << status.connected_count << ", percent " << status.percent.to_string() << ", ratio " << status.ratio.to_string()
        << ", message '" << status.message << "' }";
}

// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(RowPart const part, std::ostream* const os)
{
    *os << static_cast<int>(part);
}

// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(TorrentProgress const& progress, std::ostream* const os)
{
    *os << "{ phrase " << static_cast<int>(progress.phrase) << ", have " << progress.have.base_quantity() << ", size "
        << progress.size.base_quantity() << ", percent " << progress.percent.to_string() << ", uploaded "
        << progress.uploaded.base_quantity() << ", ratio " << progress.ratio.to_string() << ", seed ratio "
        << progress.seed_ratio.to_string() << " }";
}

// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(RowLook::Tone const tone, std::ostream* const os)
{
    *os << static_cast<int>(tone);
}

// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(RowLook const& look, std::ostream* const os)
{
    *os << "{ tone " << static_cast<int>(look.tone) << ", bar " << look.bar.to_string() << ", dimmed " << look.dimmed
        << ", error " << look.error << " }";
}
} // namespace tr::app

namespace
{

[[nodiscard]] Storage bytes(uint64_t const bytes)
{
    return Storage{ bytes, Storage::Units::Bytes };
}

[[nodiscard]] KeyVal status(tr_torrent_activity const activity)
{
    return kv(TR_KEY_status, int64_t{ activity });
}

[[nodiscard]] KeyVal seed_ratio_mode(tr_ratiolimit const mode)
{
    return kv(TR_KEY_seed_ratio_mode, int64_t{ mode });
}

[[nodiscard]] KeyVal error(tr_stat::Error const error)
{
    return kv(TR_KEY_error, static_cast<int64_t>(error));
}

// a torrent that has its metadata
[[nodiscard]] KeyVal has_metadata()
{
    return kv(TR_KEY_metadata_percent_complete, 1.0);
}

class AppTorrentStatusTest : public TransmissionTest
{
protected:
    template<typename... KeyVals>
    [[nodiscard]] Torrent make_torrent(KeyVals... keyvals) const
    {
        auto tor = Torrent{ prefs_, 1 };
        tor.update(make_row(1, std::move(keyvals)...));
        return tor;
    }

    tr::app::Prefs prefs_;
};

} // namespace

// --- torrent_status() and compact_torrent_status(): a torrent that isn't transferring

TEST_F(AppTorrentStatusTest, aStoppedTorrentIsPaused)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_STOPPED));

    auto const expected = TorrentStatus{ .phrase = Phrase::Paused };
    EXPECT_EQ(expected, tr::app::torrent_status(tor));
    EXPECT_EQ(expected, tr::app::compact_torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aStoppedTorrentThatMetItsLimitIsComplete)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_STOPPED), kv(TR_KEY_is_finished, true));

    auto const expected = TorrentStatus{ .phrase = Phrase::SeedingComplete };
    EXPECT_EQ(expected, tr::app::torrent_status(tor));
    EXPECT_EQ(expected, tr::app::compact_torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aQueuedTorrentSaysWhatItWaitsFor)
{
    for (
        auto const& [activity, phrase] : { std::pair{ TR_STATUS_CHECK_WAIT, Phrase::QueuedToVerify },
                                           std::pair{ TR_STATUS_DOWNLOAD_WAIT, Phrase::QueuedToDownload },
                                           std::pair{ TR_STATUS_SEED_WAIT, Phrase::QueuedToSeed } }) {
        auto const tor = make_torrent(has_metadata(), status(activity), kv(TR_KEY_is_stalled, true));

        auto const expected = TorrentStatus{ .phrase = phrase };
        EXPECT_EQ(expected, tr::app::torrent_status(tor));
        EXPECT_EQ(expected, tr::app::compact_torrent_status(tor));
    }
}

TEST_F(AppTorrentStatusTest, aVerifyingTorrentTellsHowMuchIsTested)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_CHECK), kv(TR_KEY_recheck_progress, 0.25));

    auto const expected = TorrentStatus{ .phrase = Phrase::VerifyingProgress, .percent = Percent::from_double(0.25) };
    EXPECT_EQ(expected, tr::app::torrent_status(tor));
    EXPECT_EQ(expected, tr::app::compact_torrent_status(tor));
}

// --- torrent_status(): a transferring torrent

TEST_F(AppTorrentStatusTest, aMagnetCountsTheConnectedPeersForItsMetadata)
{
    auto const tor = make_torrent(
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_metadata_percent_complete, 0.4),
        kv(TR_KEY_peers_connected, int64_t{ 3 }),
        kv(TR_KEY_peers_sending_to_us, int64_t{ 1 }));

    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::DownloadingMetadata, .active_count = 3U, .percent = Percent::from_double(0.4) }),
        tr::app::torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aDownloadCountsItsPeers)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_peers_connected, int64_t{ 5 }),
        kv(TR_KEY_peers_sending_to_us, int64_t{ 2 }));

    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::DownloadingFromPeers, .active_count = 2U, .connected_count = 5U }),
        tr::app::torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aDownloadWithNoPeersCountsZeroConnected)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_DOWNLOAD));

    EXPECT_EQ((TorrentStatus{ .phrase = Phrase::DownloadingFromPeers }), tr::app::torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aDownloadFromWebseedsAloneCountsOnlyThem)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_peers_connected, int64_t{ 4 }),
        kv(TR_KEY_webseeds_sending_to_us, int64_t{ 2 }));

    EXPECT_EQ((TorrentStatus{ .phrase = Phrase::DownloadingFromWebseeds, .active_count = 2U }), tr::app::torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aDownloadFromPeersAndWebseedsCountsBoth)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_peers_connected, int64_t{ 5 }),
        kv(TR_KEY_peers_sending_to_us, int64_t{ 2 }),
        kv(TR_KEY_webseeds_sending_to_us, int64_t{ 1 }));

    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::DownloadingFromPeersAndWebseeds, .active_count = 3U, .connected_count = 6U }),
        tr::app::torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aSeedCountsThePeersItUploadsTo)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_SEED),
        kv(TR_KEY_peers_connected, int64_t{ 4 }),
        kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }));

    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::SeedingToPeers, .active_count = 1U, .connected_count = 4U }),
        tr::app::torrent_status(tor));
}

TEST_F(AppTorrentStatusTest, aPhraseWithAConnectedCountPicksItsPluralByIt)
{
    for (
        auto const phrase : { Phrase::DownloadingFromPeers, Phrase::DownloadingFromPeersAndWebseeds, Phrase::SeedingToPeers }) {
        EXPECT_EQ(5U, (TorrentStatus{ .phrase = phrase, .active_count = 1U, .connected_count = 5U }).plural_count());
    }

    for (auto const phrase : { Phrase::DownloadingMetadata, Phrase::DownloadingFromWebseeds }) {
        EXPECT_EQ(1U, (TorrentStatus{ .phrase = phrase, .active_count = 1U }).plural_count());
    }
}

// --- torrent_status(): errors

TEST_F(AppTorrentStatusTest, anErrorTakesThePlaceOfTheActivity)
{
    for (
        auto const& [code, phrase] : { std::pair{ tr_stat::Error::TrackerWarning, Phrase::TrackerWarning },
                                       std::pair{ tr_stat::Error::TrackerError, Phrase::TrackerError },
                                       std::pair{ tr_stat::Error::LocalError, Phrase::LocalError } }) {
        auto const tor = make_torrent(
            has_metadata(),
            status(TR_STATUS_SEED),
            error(code),
            kv(TR_KEY_error_string, "it broke"sv),
            kv(TR_KEY_peers_connected, int64_t{ 2 }),
            kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }));

        auto const expected = TorrentStatus{ .phrase = phrase, .message = "it broke"sv };
        EXPECT_EQ(expected, tr::app::torrent_status(tor));
        EXPECT_EQ(expected, tr::app::error_status(tor));
    }
}

TEST_F(AppTorrentStatusTest, anErrorOfAKindThisBuildDoesNotNameIsALocalError)
{
    // e.g. from a newer session
    auto const unnamed = static_cast<int64_t>(tr_stat::Error::LocalError) + 1;
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_SEED),
        kv(TR_KEY_error, unnamed),
        kv(TR_KEY_error_string, "it broke"sv));

    auto const expected = TorrentStatus{ .phrase = Phrase::LocalError, .message = "it broke"sv };
    EXPECT_EQ(expected, tr::app::torrent_status(tor));
    EXPECT_EQ(expected, tr::app::error_status(tor));
    EXPECT_TRUE(tr::app::row_look(tor).error);
}

TEST_F(AppTorrentStatusTest, anErrorMessageLosesItsSurroundingWhitespace)
{
    auto const tor = make_torrent(error(tr_stat::Error::TrackerError), kv(TR_KEY_error_string, " Invalid passkey\n"sv));

    auto const expected = TorrentStatus{ .phrase = Phrase::TrackerError, .message = "Invalid passkey"sv };
    EXPECT_EQ(expected, tr::app::error_status(tor));
}

TEST_F(AppTorrentStatusTest, aTorrentWithoutAnErrorHasNoErrorStatus)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_SEED));
    EXPECT_EQ(std::nullopt, tr::app::error_status(tor));
}

TEST_F(AppTorrentStatusTest, theCompactStatusLeavesOutErrors)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_STOPPED),
        error(tr_stat::Error::TrackerError),
        kv(TR_KEY_error_string, "unregistered torrent"sv));

    EXPECT_EQ((TorrentStatus{ .phrase = Phrase::Paused }), tr::app::compact_torrent_status(tor));
}

// --- compact_torrent_status(): a transferring torrent

TEST_F(AppTorrentStatusTest, aCompactTransferShowsItsRatio)
{
    auto const download = make_torrent(
        has_metadata(),
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_upload_ratio, 0.5),
        kv(TR_KEY_peers_sending_to_us, int64_t{ 1 }));
    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::Ratio, .ratio = Ratio::from_double(0.5) }),
        tr::app::compact_torrent_status(download));

    auto const seed = make_torrent(
        has_metadata(),
        status(TR_STATUS_SEED),
        kv(TR_KEY_upload_ratio, 2.0),
        kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }));
    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::Ratio, .ratio = Ratio::from_double(2.0) }),
        tr::app::compact_torrent_status(seed));

    // no peers
    auto const idle = make_torrent(has_metadata(), status(TR_STATUS_SEED), kv(TR_KEY_upload_ratio, 1.0));
    EXPECT_EQ(
        (TorrentStatus{ .phrase = Phrase::Ratio, .ratio = Ratio::from_double(1.0) }),
        tr::app::compact_torrent_status(idle));
}

// --- transfer_indicator()

TEST_F(AppTorrentStatusTest, aDownloadShowsBothSpeeds)
{
    for (auto const key : { TR_KEY_peers_sending_to_us, TR_KEY_webseeds_sending_to_us }) {
        auto const tor = make_torrent(has_metadata(), status(TR_STATUS_DOWNLOAD), kv(key, int64_t{ 1 }));
        EXPECT_EQ(TransferIndicator::Speeds, tr::app::transfer_indicator(tor));
    }
}

TEST_F(AppTorrentStatusTest, aSeedShowsItsUploadSpeed)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_SEED), kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }));
    EXPECT_EQ(TransferIndicator::SpeedUp, tr::app::transfer_indicator(tor));
}

TEST_F(AppTorrentStatusTest, aTorrentWithNoPeersShowsNoSpeeds)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_SEED));
    EXPECT_EQ(TransferIndicator::None, tr::app::transfer_indicator(tor));

    // nor does a magnet still fetching its metadata
    auto const magnet = make_torrent(status(TR_STATUS_DOWNLOAD), kv(TR_KEY_peers_sending_to_us, int64_t{ 1 }));
    EXPECT_EQ(TransferIndicator::None, tr::app::transfer_indicator(magnet));
}

TEST_F(AppTorrentStatusTest, aStalledTransferSaysSoInPlaceOfItsSpeeds)
{
    for (auto const activity : { TR_STATUS_DOWNLOAD, TR_STATUS_SEED }) {
        auto const tor = make_torrent(has_metadata(), status(activity), kv(TR_KEY_is_stalled, true));
        EXPECT_EQ(TransferIndicator::Stalled, tr::app::transfer_indicator(tor));
    }

    // a stalled magnet still fetching its metadata
    auto const magnet = make_torrent(status(TR_STATUS_DOWNLOAD), kv(TR_KEY_is_stalled, true));
    EXPECT_EQ(TransferIndicator::Stalled, tr::app::transfer_indicator(magnet));
}

TEST_F(AppTorrentStatusTest, speedsWinOverStalled)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_is_stalled, true),
        kv(TR_KEY_peers_sending_to_us, int64_t{ 1 }));

    EXPECT_EQ(TransferIndicator::Speeds, tr::app::transfer_indicator(tor));
}

TEST_F(AppTorrentStatusTest, aTorrentThatIsNotTransferringShowsNothing)
{
    for (
        auto const activity :
        { TR_STATUS_STOPPED, TR_STATUS_CHECK_WAIT, TR_STATUS_CHECK, TR_STATUS_DOWNLOAD_WAIT, TR_STATUS_SEED_WAIT }) {
        auto const tor = make_torrent(
            has_metadata(),
            status(activity),
            kv(TR_KEY_is_stalled, true),
            kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }));
        EXPECT_EQ(TransferIndicator::None, tr::app::transfer_indicator(tor));
    }
}

// --- torrent_progress()

TEST_F(AppTorrentStatusTest, aMagnetsProgressIsItsMetadata)
{
    for (auto const activity : { TR_STATUS_DOWNLOAD, TR_STATUS_STOPPED }) {
        auto const tor = make_torrent(status(activity), kv(TR_KEY_metadata_percent_complete, 0.4));

        EXPECT_EQ(
            (TorrentProgress{ .phrase = ProgressPhrase::Metadata, .percent = Percent::from_double(0.4) }),
            tr::app::torrent_progress(tor));
    }
}

TEST_F(AppTorrentStatusTest, aDownloadsProgressCountsTheWantedBytes)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_DOWNLOAD),
        kv(TR_KEY_have_valid, int64_t{ 40 }),
        kv(TR_KEY_have_unchecked, int64_t{ 20 }),
        kv(TR_KEY_size_when_done, int64_t{ 200 }),
        kv(TR_KEY_left_until_done, int64_t{ 150 }),
        kv(TR_KEY_total_size, int64_t{ 300 }));

    EXPECT_EQ(
        (TorrentProgress{ .phrase = ProgressPhrase::Downloading,
                          .have = bytes(60U),
                          .size = bytes(200U),
                          .percent = Percent{ 50U, 200U } }),
        tr::app::torrent_progress(tor));
}

TEST_F(AppTorrentStatusTest, aPartialSeedsProgressCountsEveryByte)
{
    auto const make_partial_seed = [this](tr_ratiolimit const mode) {
        return make_torrent(
            has_metadata(),
            status(TR_STATUS_SEED),
            seed_ratio_mode(mode),
            kv(TR_KEY_seed_ratio_limit, 2.0),
            kv(TR_KEY_have_valid, int64_t{ 100 }),
            kv(TR_KEY_size_when_done, int64_t{ 100 }),
            kv(TR_KEY_left_until_done, int64_t{ 0 }),
            kv(TR_KEY_total_size, int64_t{ 300 }),
            kv(TR_KEY_uploaded_ever, int64_t{ 30 }),
            kv(TR_KEY_upload_ratio, 0.3));
    };

    auto expected = TorrentProgress{
        .phrase = ProgressPhrase::PartialSeed,
        .have = bytes(100U),
        .size = bytes(300U),
        .percent = Percent{ 100U, 300U },
        .uploaded = bytes(30U),
        .ratio = Ratio::from_double(0.3),
    };
    EXPECT_EQ(expected, tr::app::torrent_progress(make_partial_seed(TR_RATIOLIMIT_UNLIMITED)));

    expected.phrase = ProgressPhrase::PartialSeedWithGoal;
    expected.seed_ratio = Ratio::from_double(2.0);
    EXPECT_EQ(expected, tr::app::torrent_progress(make_partial_seed(TR_RATIOLIMIT_SINGLE)));
}

TEST_F(AppTorrentStatusTest, aSeedsProgressIsItsSize)
{
    auto const make_seed = [this](tr_ratiolimit const mode) {
        return make_torrent(
            has_metadata(),
            status(TR_STATUS_SEED),
            seed_ratio_mode(mode),
            kv(TR_KEY_have_valid, int64_t{ 300 }),
            kv(TR_KEY_size_when_done, int64_t{ 300 }),
            kv(TR_KEY_left_until_done, int64_t{ 0 }),
            kv(TR_KEY_total_size, int64_t{ 300 }),
            kv(TR_KEY_uploaded_ever, int64_t{ 450 }),
            kv(TR_KEY_upload_ratio, 1.5));
    };

    auto expected = TorrentProgress{
        .phrase = ProgressPhrase::Seed,
        .size = bytes(300U),
        .uploaded = bytes(450U),
        .ratio = Ratio::from_double(1.5),
    };
    EXPECT_EQ(expected, tr::app::torrent_progress(make_seed(TR_RATIOLIMIT_UNLIMITED)));

    // the session's goal
    prefs_.set(TR_KEY_seed_ratio_limited, true);
    prefs_.set(TR_KEY_seed_ratio_limit, 3.0);
    expected.phrase = ProgressPhrase::SeedWithGoal;
    expected.seed_ratio = Ratio::from_double(3.0);
    EXPECT_EQ(expected, tr::app::torrent_progress(make_seed(TR_RATIOLIMIT_GLOBAL)));

    // before `total_size` arrives from a `MainInfo` fetch, a seed still knows how much it has
    auto const before_info = make_torrent(
        has_metadata(),
        status(TR_STATUS_SEED),
        seed_ratio_mode(TR_RATIOLIMIT_UNLIMITED),
        kv(TR_KEY_have_valid, int64_t{ 300 }),
        kv(TR_KEY_left_until_done, int64_t{ 0 }),
        kv(TR_KEY_uploaded_ever, int64_t{ 450 }),
        kv(TR_KEY_upload_ratio, 1.5));
    expected.phrase = ProgressPhrase::Seed;
    expected.seed_ratio = {};
    EXPECT_EQ(expected, tr::app::torrent_progress(before_info));
}

// --- shows_time_left()

TEST_F(AppTorrentStatusTest, theTimeLeftShowsWhileDownloadingOrSeedingTowardAGoal)
{
    EXPECT_TRUE(tr::app::shows_time_left(make_torrent(has_metadata(), status(TR_STATUS_DOWNLOAD))));
    EXPECT_TRUE(tr::app::shows_time_left(make_torrent(status(TR_STATUS_DOWNLOAD)))); // a magnet

    EXPECT_FALSE(
        tr::app::shows_time_left(
            make_torrent(has_metadata(), status(TR_STATUS_SEED), seed_ratio_mode(TR_RATIOLIMIT_UNLIMITED))));
    EXPECT_TRUE(
        tr::app::shows_time_left(make_torrent(
            has_metadata(),
            status(TR_STATUS_SEED),
            seed_ratio_mode(TR_RATIOLIMIT_SINGLE),
            kv(TR_KEY_seed_ratio_limit, 2.0))));

    // the session's ratio applies in global mode
    auto const global = make_torrent(has_metadata(), status(TR_STATUS_SEED), seed_ratio_mode(TR_RATIOLIMIT_GLOBAL));
    prefs_.set(TR_KEY_seed_ratio_limited, false);
    EXPECT_FALSE(tr::app::shows_time_left(global));
    prefs_.set(TR_KEY_seed_ratio_limited, true);
    EXPECT_TRUE(tr::app::shows_time_left(global));

    for (
        auto const activity :
        { TR_STATUS_STOPPED, TR_STATUS_CHECK_WAIT, TR_STATUS_CHECK, TR_STATUS_DOWNLOAD_WAIT, TR_STATUS_SEED_WAIT }) {
        EXPECT_FALSE(
            tr::app::shows_time_left(make_torrent(
                has_metadata(),
                status(activity),
                seed_ratio_mode(TR_RATIOLIMIT_SINGLE),
                kv(TR_KEY_seed_ratio_limit, 2.0))));
    }
}

// --- remaining_time()

TEST_F(AppTorrentStatusTest, theRemainingTimeIsTheEta)
{
    for (auto const seconds : { int64_t{ 0 }, int64_t{ 300 } }) {
        EXPECT_EQ(
            (RemainingTime{ .phrase = RemainingTime::Phrase::Duration, .seconds = seconds }),
            tr::app::remaining_time(make_torrent(kv(TR_KEY_eta, seconds))));
    }
}

TEST_F(AppTorrentStatusTest, anEtaWithoutADurationIsAnUnknownRemainingTime)
{
    for (auto const eta : { int64_t{ TR_ETA_NOT_AVAIL }, int64_t{ TR_ETA_UNKNOWN }, int64_t{ -3 } }) {
        EXPECT_EQ(
            (RemainingTime{ .phrase = RemainingTime::Phrase::Unknown }),
            tr::app::remaining_time(make_torrent(kv(TR_KEY_eta, eta))));
    }
}

// --- progress_line(), status_line() and compact_line()

TEST_F(AppTorrentStatusTest, aDownloadsLinesShowEveryPart)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_DOWNLOAD), kv(TR_KEY_peers_sending_to_us, int64_t{ 1 }));

    EXPECT_EQ((RowParts{ RowPart::Progress, RowPart::TimeLeft }), tr::app::progress_line(tor));
    EXPECT_EQ((RowParts{ RowPart::Status, RowPart::Transfer }), tr::app::status_line(tor));
    EXPECT_EQ((RowParts{ RowPart::Transfer, RowPart::CompactStatus, RowPart::TimeLeft }), tr::app::compact_line(tor));
}

TEST_F(AppTorrentStatusTest, aSeedWithoutAGoalTellsNoTimeLeft)
{
    auto const tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_SEED),
        seed_ratio_mode(TR_RATIOLIMIT_UNLIMITED),
        kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }));

    EXPECT_EQ(RowParts{ RowPart::Progress }, tr::app::progress_line(tor));
    EXPECT_EQ((RowParts{ RowPart::Status, RowPart::Transfer }), tr::app::status_line(tor));
    EXPECT_EQ((RowParts{ RowPart::Transfer, RowPart::CompactStatus }), tr::app::compact_line(tor));
}

TEST_F(AppTorrentStatusTest, aPausedTorrentsLinesShowItsStatusAndProgress)
{
    auto const tor = make_torrent(has_metadata(), status(TR_STATUS_STOPPED));

    EXPECT_EQ(RowParts{ RowPart::Progress }, tr::app::progress_line(tor));
    EXPECT_EQ(RowParts{ RowPart::Status }, tr::app::status_line(tor));
    EXPECT_EQ(RowParts{ RowPart::CompactStatus }, tr::app::compact_line(tor));
}

// --- row_look()

TEST_F(AppTorrentStatusTest, aRowsToneFollowsTheActivity)
{
    for (
        auto const& [activity, tone] : { std::pair{ TR_STATUS_STOPPED, Tone::Idle },
                                         std::pair{ TR_STATUS_CHECK_WAIT, Tone::Idle },
                                         std::pair{ TR_STATUS_CHECK, Tone::Idle },
                                         std::pair{ TR_STATUS_DOWNLOAD_WAIT, Tone::Idle },
                                         std::pair{ TR_STATUS_DOWNLOAD, Tone::Downloading },
                                         std::pair{ TR_STATUS_SEED_WAIT, Tone::Idle },
                                         std::pair{ TR_STATUS_SEED, Tone::Seeding } }) {
        auto const look = tr::app::row_look(make_torrent(has_metadata(), status(activity)));
        EXPECT_EQ(tone, look.tone);
        EXPECT_EQ(activity == TR_STATUS_STOPPED, look.dimmed);
    }

    auto tor = make_torrent(has_metadata(), status(TR_STATUS_STOPPED));
    auto const changed = tor.update(make_row(1, status(TR_STATUS_SEED)));
    EXPECT_TRUE((changed & tr::app::RowToneFields).any());
    EXPECT_TRUE((changed & tr::app::RowDimmedFields).any());
}

TEST_F(AppTorrentStatusTest, aSeedsBarFillsTowardItsGoal)
{
    auto tor = make_torrent(
        has_metadata(),
        status(TR_STATUS_SEED),
        seed_ratio_mode(TR_RATIOLIMIT_SINGLE),
        kv(TR_KEY_seed_ratio_limit, 2.0),
        kv(TR_KEY_size_when_done, int64_t{ 300 }),
        kv(TR_KEY_left_until_done, int64_t{ 0 }),
        kv(TR_KEY_upload_ratio, 0.5));

    EXPECT_TRUE(tor.percent_done().is_complete());
    EXPECT_EQ((RowLook{ .tone = Tone::Seeding, .bar = Percent{ 1U, 4U } }), tr::app::row_look(tor));

    auto const changed = tor.update(make_row(1, kv(TR_KEY_upload_ratio, 1.0)));
    EXPECT_EQ((Percent{ 1U, 2U }), tr::app::row_look(tor).bar);
    EXPECT_TRUE((changed & tr::app::RowBarFields).any());
}

TEST_F(AppTorrentStatusTest, aRowShowsItsError)
{
    auto tor = make_torrent(has_metadata(), status(TR_STATUS_DOWNLOAD));
    EXPECT_FALSE(tr::app::row_look(tor).error);

    auto const changed = tor.update(make_row(1, error(tr_stat::Error::LocalError)));
    EXPECT_TRUE(tr::app::row_look(tor).error);
    EXPECT_TRUE((changed & tr::app::RowErrorFields).any());
}

// --- activity_status()

TEST_F(AppTorrentStatusTest, theActivityPhraseNamesEachActivity)
{
    for (
        auto const& [activity, phrase] : { std::pair{ TR_STATUS_STOPPED, Phrase::Paused },
                                           std::pair{ TR_STATUS_CHECK_WAIT, Phrase::QueuedToVerify },
                                           std::pair{ TR_STATUS_CHECK, Phrase::Verifying },
                                           std::pair{ TR_STATUS_DOWNLOAD_WAIT, Phrase::QueuedToDownload },
                                           std::pair{ TR_STATUS_DOWNLOAD, Phrase::Downloading },
                                           std::pair{ TR_STATUS_SEED_WAIT, Phrase::QueuedToSeed },
                                           std::pair{ TR_STATUS_SEED, Phrase::Seeding } }) {
        auto const tor = make_torrent(has_metadata(), status(activity));
        auto const torrents = std::vector<Torrent const*>{ &tor };
        EXPECT_EQ(TorrentStatus{ .phrase = phrase }, tr::app::activity_status(torrents));
    }
}

TEST_F(AppTorrentStatusTest, stoppedTorrentsAreCompleteOnlyIfEveryOneIsFinished)
{
    auto const finished = make_torrent(status(TR_STATUS_STOPPED), kv(TR_KEY_is_finished, true));
    auto const paused = make_torrent(status(TR_STATUS_STOPPED));

    EXPECT_EQ(
        TorrentStatus{ .phrase = Phrase::SeedingComplete },
        tr::app::activity_status(std::vector<Torrent const*>{ &finished, &finished }));
    EXPECT_EQ(
        TorrentStatus{ .phrase = Phrase::Paused },
        tr::app::activity_status(std::vector<Torrent const*>{ &finished, &paused }));
}

TEST_F(AppTorrentStatusTest, torrentsDoingDifferentThingsHaveNoActivityPhrase)
{
    auto const downloading = make_torrent(status(TR_STATUS_DOWNLOAD));
    auto const seeding = make_torrent(status(TR_STATUS_SEED));

    EXPECT_EQ(std::nullopt, tr::app::activity_status(std::vector<Torrent const*>{ &downloading, &seeding }));
    EXPECT_EQ(std::nullopt, tr::app::activity_status(std::vector<Torrent const*>{}));
}

TEST_F(AppTorrentStatusTest, rowFieldsCoverEveryPartOfARowButNoDetailsTab)
{
    using tr::app::TorrentRowFields;

    auto const covers = [](tr::app::TorrentFieldSet const& fields) {
        return (TorrentRowFields & fields) == fields;
    };
    EXPECT_TRUE(covers(tr::app::CompactLineFields));
    EXPECT_TRUE(covers(tr::app::ProgressLineFields));
    EXPECT_TRUE(covers(tr::app::StatusLineFields));
    EXPECT_TRUE(covers(tr::app::TorrentIconFields));
    EXPECT_TRUE(covers(Torrent::activity_percent_done_fields()));

    // a details dialog's poll leaves the rows alone
    EXPECT_FALSE(
        (TorrentRowFields &
         Torrent::fields<TR_KEY_activity_date, TR_KEY_file_stats, TR_KEY_peers, TR_KEY_tracker_stats, TR_KEY_webseeds_ex>())
            .any());
}
