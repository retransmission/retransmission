// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstddef> // size_t
#include <cstdint> // int64_t, uint64_t
#include <ctime> // time_t
#include <initializer_list>
#include <iterator>
#include <map>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_session_stats
#include <libtransmission/values.h>

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/transfer-stats.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using tr::app::StatsMode;
using tr::app::StatusbarStats;
using tr::app::TransferStats;
using tr::app::TrayTip;
using tr::Values::Ratio;
using tr::Values::Speed;
using tr::Values::Storage;
using Phrase = StatusbarStats::Phrase;

namespace tr::app
{
// so failures print the stats instead of their bytes
// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(StatusbarStats const& stats, std::ostream* os)
{
    *os << "{ phrase " << static_cast<int>(stats.phrase) << ", ratio " << stats.ratio.to_string() << ", downloaded "
        << stats.downloaded.base_quantity() << ", uploaded " << stats.uploaded.base_quantity() << " }";
}
} // namespace tr::app

namespace
{

class AppTransferStatsTest : public TransmissionTest
{
protected:
    tr::app::Prefs prefs_;
};

[[nodiscard]] Speed bytes_per_second(uint64_t const bytes)
{
    return Speed{ bytes, Speed::Units::Byps };
}

[[nodiscard]] Storage bytes(uint64_t const bytes)
{
    return Storage{ bytes, Storage::Units::Bytes };
}

auto constexpr SessionStats = tr_session_stats{ .ratio = Ratio{ 1U, 2U }, .uploadedBytes = 10U, .downloadedBytes = 20U };
auto constexpr CumulativeStats = tr_session_stats{ .ratio = Ratio{ 3U, 1U }, .uploadedBytes = 300U, .downloadedBytes = 100U };

} // namespace

// --- transfer_stats()

TEST_F(AppTransferStatsTest, addsUpEveryTorrent)
{
    auto const args = make_args(make_list(
        make_row(
            1,
            kv(TR_KEY_metadata_percent_complete, 1.0),
            kv(TR_KEY_rate_download, int64_t{ 1'000 }),
            kv(TR_KEY_rate_upload, int64_t{ 10 }),
            kv(TR_KEY_peers_sending_to_us, int64_t{ 2 }),
            kv(TR_KEY_webseeds_sending_to_us, int64_t{ 1 })),
        make_row(
            2,
            kv(TR_KEY_metadata_percent_complete, 1.0),
            kv(TR_KEY_rate_download, int64_t{ 500 }),
            kv(TR_KEY_rate_upload, int64_t{ 20 }),
            kv(TR_KEY_peers_getting_from_us, int64_t{ 4 })),
        make_row(
            3,
            kv(TR_KEY_metadata_percent_complete, 1.0),
            kv(TR_KEY_peers_sending_to_us, int64_t{ 1 }),
            kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }))));
    auto list = tr::app::TorrentList{ prefs_ };
    list.update(args, tr::app::TorrentList::Coverage::Complete, time_t{ 1 });

    auto const stats = tr::app::transfer_stats(list);
    EXPECT_EQ(bytes_per_second(1'500U), stats.speed_down);
    EXPECT_EQ(bytes_per_second(30U), stats.speed_up);
    EXPECT_TRUE(stats.shows_speed_down);
    EXPECT_TRUE(stats.shows_speed_up);
}

TEST_F(AppTransferStatsTest, showsOnlyTheUploadSpeedWhileOnlyUploading)
{
    auto const args = make_args(
        make_list(make_row(1, kv(TR_KEY_metadata_percent_complete, 1.0), kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }))));
    auto list = tr::app::TorrentList{ prefs_ };
    list.update(args, tr::app::TorrentList::Coverage::Complete, time_t{ 1 });

    auto const stats = tr::app::transfer_stats(list);
    EXPECT_FALSE(stats.shows_speed_down);
    EXPECT_TRUE(stats.shows_speed_up);
}

TEST_F(AppTransferStatsTest, showsSpeedsWhileDownloadingFromAWebseed)
{
    auto const args = make_args(
        make_list(make_row(1, kv(TR_KEY_metadata_percent_complete, 1.0), kv(TR_KEY_webseeds_sending_to_us, int64_t{ 1 }))));
    auto list = tr::app::TorrentList{ prefs_ };
    list.update(args, tr::app::TorrentList::Coverage::Complete, time_t{ 1 });

    auto const stats = tr::app::transfer_stats(list);
    EXPECT_TRUE(stats.shows_speed_down);
    EXPECT_TRUE(stats.shows_speed_up);
}

// e.g. a magnet fetching its metadata
TEST_F(AppTransferStatsTest, showsNoSpeedForATorrentWithoutMetadata)
{
    auto const args = make_args(
        make_list(make_row(1, kv(TR_KEY_peers_sending_to_us, int64_t{ 2 }), kv(TR_KEY_peers_getting_from_us, int64_t{ 1 }))));
    auto list = tr::app::TorrentList{ prefs_ };
    list.update(args, tr::app::TorrentList::Coverage::Complete, time_t{ 1 });

    auto const stats = tr::app::transfer_stats(list);
    EXPECT_FALSE(stats.shows_speed_down);
    EXPECT_FALSE(stats.shows_speed_up);
}

TEST_F(AppTransferStatsTest, anEmptyListTransfersNothing)
{
    auto const list = tr::app::TorrentList{ prefs_ };

    auto const stats = tr::app::transfer_stats(list);
    EXPECT_TRUE(stats.speed_down.is_zero());
    EXPECT_TRUE(stats.speed_up.is_zero());
    EXPECT_FALSE(stats.shows_speed_down);
    EXPECT_FALSE(stats.shows_speed_up);
}

// --- tray_tip()

TEST(AppTrayTipTest, followsTheStatusbarsSpeeds)
{
    auto stats = TransferStats{};
    EXPECT_EQ(TrayTip::Idle, tr::app::tray_tip(stats, false));

    stats.shows_speed_up = true;
    EXPECT_EQ(TrayTip::SpeedUp, tr::app::tray_tip(stats, false));

    stats.shows_speed_down = true;
    EXPECT_EQ(TrayTip::Speeds, tr::app::tray_tip(stats, false));
}

TEST(AppTrayTipTest, aNetworkErrorHidesTheSpeeds)
{
    auto stats = TransferStats{};
    stats.shows_speed_down = true;
    stats.shows_speed_up = true;
    EXPECT_EQ(TrayTip::NetworkError, tr::app::tray_tip(stats, true));
}

// --- speed_down_text(), speed_up_text(), speeds_text()

TEST(AppSpeedTextTest, followsTheSpeedWithItsArrow)
{
    EXPECT_EQ("5.20 MB/s ▾", tr::app::speed_down_text(Speed{ 5.2, Speed::Units::MByps }));
    EXPECT_EQ("1.10 MB/s ▴", tr::app::speed_up_text(Speed{ 1.1, Speed::Units::MByps }));
    EXPECT_EQ("0 B/s ▾", tr::app::speed_down_text(Speed{}));
}

TEST(AppSpeedTextTest, speedsTextPutsDownloadFirst)
{
    EXPECT_EQ(
        "5.20 MB/s ▾   1.10 MB/s ▴",
        tr::app::speeds_text(Speed{ 5.2, Speed::Units::MByps }, Speed{ 1.1, Speed::Units::MByps }));
}

// --- speed_label_width_samples()

TEST(AppSpeedLabelWidthSamplesTest, isTheWidestTextOfEachUnitAndArrow)
{
    EXPECT_EQ(
        (std::vector<std::string>{ "999 B/s ▾",
                                   "999 B/s ▴",
                                   "999.9 kB/s ▾",
                                   "999.9 kB/s ▴",
                                   "999.9 MB/s ▾",
                                   "999.9 MB/s ▴",
                                   "999.9 GB/s ▾",
                                   "999.9 GB/s ▴",
                                   "999.9 TB/s ▾",
                                   "999.9 TB/s ▴" }),
        tr::app::speed_label_width_samples());
}

TEST(AppSpeedLabelWidthSamplesTest, noSpeedTextIsWiderThanItsSample)
{
    // what follows a speed's number, e.g. "kB/s ▾"
    auto const suffix = [](std::string const& text) {
        return text.substr(text.find(' ') + 1U);
    };

    auto sample_sizes = std::map<std::string, size_t>{};
    for (auto const& text : tr::app::speed_label_width_samples()) {
        sample_sizes.try_emplace(suffix(text), std::size(text));
    }

    auto quantities = std::vector<uint64_t>{};

    // every mantissa from 1 to 9,999 at every power of ten
    for (auto scale = uint64_t{ 1U }; scale <= 100'000'000'000U; scale *= 10U) {
        for (auto mantissa = uint64_t{ 1U }; mantissa <= 9'999U; ++mantissa) {
            quantities.push_back(mantissa * scale);
        }
    }

    // every thousandth of a unit around the roundings near 100 and 1,000 of that unit
    for (auto unit = uint64_t{ 1'000U }; unit <= 1'000'000'000'000U; unit *= 1'000U) {
        for (auto const& [first, last] : { std::pair{ 99'900U, 100'100U }, std::pair{ 999'000U, 1'001'000U } }) {
            for (auto thousandths = uint64_t{ first }; thousandths <= last; ++thousandths) {
                quantities.push_back(thousandths * (unit / 1'000U));
            }
        }
    }

    // the samples cover speeds up to 999.9 TB/s
    std::erase_if(quantities, [](uint64_t const bytes_per_second) { return bytes_per_second > 999'900'000'000'000U; });

    for (auto const bytes_per_second : quantities) {
        auto const speed = Speed{ bytes_per_second, Speed::Units::Byps };
        for (auto const& text : { tr::app::speed_down_text(speed), tr::app::speed_up_text(speed) }) {
            auto const iter = sample_sizes.find(suffix(text));
            ASSERT_NE(std::end(sample_sizes), iter) << text;
            ASSERT_LE(std::size(text), iter->second) << text;
        }
    }
}

// --- statusbar_stats()

TEST(AppStatusbarStatsTest, totalModesReadTheCumulativeStats)
{
    EXPECT_EQ(
        (StatusbarStats{ .phrase = Phrase::Ratio,
                         .ratio = Ratio{ 3U, 1U },
                         .downloaded = bytes(100U),
                         .uploaded = bytes(300U) }),
        tr::app::statusbar_stats(StatsMode::TotalRatio, SessionStats, CumulativeStats));
    EXPECT_EQ(
        (StatusbarStats{ .phrase = Phrase::Transfer,
                         .ratio = Ratio{ 3U, 1U },
                         .downloaded = bytes(100U),
                         .uploaded = bytes(300U) }),
        tr::app::statusbar_stats(StatsMode::TotalTransfer, SessionStats, CumulativeStats));
}

TEST(AppStatusbarStatsTest, sessionModesReadTheSessionStats)
{
    EXPECT_EQ(
        (StatusbarStats{ .phrase = Phrase::Ratio, .ratio = Ratio{ 1U, 2U }, .downloaded = bytes(20U), .uploaded = bytes(10U) }),
        tr::app::statusbar_stats(StatsMode::SessionRatio, SessionStats, CumulativeStats));
    EXPECT_EQ(
        (StatusbarStats{ .phrase = Phrase::Transfer,
                         .ratio = Ratio{ 1U, 2U },
                         .downloaded = bytes(20U),
                         .uploaded = bytes(10U) }),
        tr::app::statusbar_stats(StatsMode::SessionTransfer, SessionStats, CumulativeStats));
}

TEST(AppStatusbarStatsTest, anUnknownModeShowsTheDefault)
{
    EXPECT_EQ(
        tr::app::statusbar_stats(tr::app::DefaultStatsMode, SessionStats, CumulativeStats),
        tr::app::statusbar_stats(static_cast<StatsMode>(200), SessionStats, CumulativeStats));
}
