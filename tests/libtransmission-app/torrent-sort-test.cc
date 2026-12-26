// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <compare>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-sort.h"
#include "libtransmission-app/torrent.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using namespace std::literals;

using tr::app::SortMode;
using tr::app::Torrent;
using tr::app::TorrentSorter;
using tr::app::detail::compare_torrents;

namespace
{

class AppTorrentSortTest : public TransmissionTest
{
protected:
    template<typename... KeyVals>
    [[nodiscard]] Torrent make(tr_torrent_id_t const id, KeyVals... keyvals)
    {
        auto tor = Torrent{ prefs_, id };
        tor.update(make_row(id, std::move(keyvals)...));
        return tor;
    }

    // names compared as plain strings, which the tests' ASCII names collate as
    [[nodiscard]] static std::weak_ordering compare(TorrentSorter const& sorter, Torrent const& a, Torrent const& b)
    {
        return sorter.compare(a, b, [&a, &b] { return a.name() <=> b.name(); });
    }

    tr::app::Prefs prefs_;
};

auto constexpr LowHash = "0000000000000000000000000000000000000001"sv;
auto constexpr HighHash = "0000000000000000000000000000000000000002"sv;

} // namespace

TEST_F(AppTorrentSortTest, byNameIsLeftToTheCaller)
{
    auto const a = make(1, kv(TR_KEY_name, "alpha"sv));
    auto const b = make(2, kv(TR_KEY_name, "beta"sv));
    EXPECT_EQ(compare_torrents(a, b, SortMode::SortByName), std::partial_ordering::equivalent);
}

TEST_F(AppTorrentSortTest, byQueueOrdersLaterPositionsFirst)
{
    auto const a = make(1, kv(TR_KEY_queue_position, 1));
    auto const b = make(2, kv(TR_KEY_queue_position, 2));
    EXPECT_EQ(compare_torrents(a, b, SortMode::SortByQueue), std::partial_ordering::greater);
    EXPECT_EQ(compare_torrents(b, a, SortMode::SortByQueue), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(a, a, SortMode::SortByQueue), std::partial_ordering::equivalent);
}

TEST_F(AppTorrentSortTest, bySizeAgeAndIdAreAscending)
{
    auto const a = make(1, kv(TR_KEY_size_when_done, 100), kv(TR_KEY_added_date, 1000));
    auto const b = make(2, kv(TR_KEY_size_when_done, 200), kv(TR_KEY_added_date, 2000));
    EXPECT_EQ(compare_torrents(a, b, SortMode::SortBySize), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(a, b, SortMode::SortByAge), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(a, b, SortMode::SortById), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(b, a, SortMode::SortById), std::partial_ordering::greater);
}

TEST_F(AppTorrentSortTest, byActivityComparesSpeedsThenPeersThenState)
{
    // total speed first
    auto const fast = make(1, kv(TR_KEY_rate_download, 100), kv(TR_KEY_rate_upload, 0));
    auto const slow = make(2, kv(TR_KEY_rate_download, 50), kv(TR_KEY_rate_upload, 20));
    EXPECT_EQ(compare_torrents(fast, slow, SortMode::SortByActivity), std::partial_ordering::greater);

    // then the peers we upload to and the web seeds we download from
    auto const busy = make(3, kv(TR_KEY_peers_getting_from_us, 2));
    auto const idle = make(4, kv(TR_KEY_webseeds_sending_to_us, 1));
    EXPECT_EQ(compare_torrents(busy, idle, SortMode::SortByActivity), std::partial_ordering::greater);

    // then the state chain: a paused torrent sorts before a running one
    auto const paused = make(5, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_STOPPED)));
    auto const running = make(6, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD)));
    EXPECT_EQ(compare_torrents(paused, running, SortMode::SortByActivity), std::partial_ordering::less);
}

TEST_F(AppTorrentSortTest, byStateComparesPauseThenActivityThenQueueThenError)
{
    auto const paused = make(1, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_STOPPED)));
    auto const seeding = make(2, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_SEED)));
    auto const downloading = make(3, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD)), kv(TR_KEY_queue_position, 1));
    EXPECT_EQ(compare_torrents(paused, seeding, SortMode::SortByState), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(downloading, seeding, SortMode::SortByState), std::partial_ordering::less);

    // same activity: later queue positions first, then torrents with an error
    auto const queued_later = make(
        4,
        kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD)),
        kv(TR_KEY_queue_position, 2),
        kv(TR_KEY_error, static_cast<int64_t>(tr_stat::Error::LocalError)));
    EXPECT_EQ(compare_torrents(downloading, queued_later, SortMode::SortByState), std::partial_ordering::greater);

    auto const same_queue_with_error = make(
        5,
        kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD)),
        kv(TR_KEY_queue_position, 1),
        kv(TR_KEY_error, static_cast<int64_t>(tr_stat::Error::LocalError)));
    EXPECT_EQ(compare_torrents(downloading, same_queue_with_error, SortMode::SortByState), std::partial_ordering::less);
}

TEST_F(AppTorrentSortTest, byProgressComparesMetadataThenCompletionThenSeedProgress)
{
    // a magnet still fetching its metadata sorts first
    auto const magnet = make(1, kv(TR_KEY_metadata_percent_complete, 0.5));
    auto const complete = make(
        2,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 50));
    EXPECT_EQ(compare_torrents(magnet, complete, SortMode::SortByProgress), std::partial_ordering::less);

    // then how much of the torrent is here
    auto const half = make(3, kv(TR_KEY_metadata_percent_complete, 1.0), kv(TR_KEY_total_size, 100), kv(TR_KEY_have_valid, 50));
    auto const whole = make(
        4,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 100));
    EXPECT_EQ(compare_torrents(half, whole, SortMode::SortByProgress), std::partial_ordering::less);

    // then progress toward the seed ratio: 1.0 of 2.0 is behind 0.9 of 1.0
    auto const seed_a = make(
        5,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 100),
        kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE)),
        kv(TR_KEY_seed_ratio_limit, 2.0),
        kv(TR_KEY_upload_ratio, 1.0));
    auto const seed_b = make(
        6,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 100),
        kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE)),
        kv(TR_KEY_seed_ratio_limit, 1.0),
        kv(TR_KEY_upload_ratio, 0.9));
    EXPECT_EQ(compare_torrents(seed_a, seed_b, SortMode::SortByProgress), std::partial_ordering::less);

    // a torrent with no ratio to reach sorts after one still working toward its own
    auto const unlimited = make(
        7,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 100),
        kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_UNLIMITED)),
        kv(TR_KEY_upload_ratio, 5.0));
    EXPECT_EQ(compare_torrents(unlimited, seed_b, SortMode::SortByProgress), std::partial_ordering::greater);

    // and before one that reached it, or whose ratio to reach is 0
    auto const seeded = make(
        8,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 100),
        kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE)),
        kv(TR_KEY_seed_ratio_limit, 1.0),
        kv(TR_KEY_upload_ratio, 2.0));
    auto const zero_limit = make(
        9,
        kv(TR_KEY_metadata_percent_complete, 1.0),
        kv(TR_KEY_total_size, 100),
        kv(TR_KEY_have_valid, 100),
        kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE)),
        kv(TR_KEY_seed_ratio_limit, 0.0),
        kv(TR_KEY_upload_ratio, -1.0));
    EXPECT_EQ(compare_torrents(unlimited, seeded, SortMode::SortByProgress), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(seeded, zero_limit, SortMode::SortByProgress), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(unlimited, zero_limit, SortMode::SortByProgress), std::partial_ordering::less);
}

TEST_F(AppTorrentSortTest, byRatioOrdersNoneBelowNumbersBelowInfinite)
{
    auto const none = make(1, kv(TR_KEY_upload_ratio, -1.0));
    auto const low = make(2, kv(TR_KEY_upload_ratio, 0.5));
    auto const high = make(3, kv(TR_KEY_upload_ratio, 2.0));
    auto const infinite = make(4, kv(TR_KEY_upload_ratio, -2.0));

    EXPECT_EQ(compare_torrents(none, low, SortMode::SortByRatio), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(low, high, SortMode::SortByRatio), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(high, infinite, SortMode::SortByRatio), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(infinite, none, SortMode::SortByRatio), std::partial_ordering::greater);
}

TEST_F(AppTorrentSortTest, byEtaPutsTorrentsWithoutOneFirst)
{
    auto const not_available = make(1, kv(TR_KEY_eta, static_cast<int64_t>(TR_ETA_NOT_AVAIL)));
    auto const soon = make(2, kv(TR_KEY_eta, 100));
    auto const later = make(3, kv(TR_KEY_eta, 200));

    EXPECT_EQ(compare_torrents(not_available, soon, SortMode::SortByEta), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(soon, later, SortMode::SortByEta), std::partial_ordering::less);
    EXPECT_EQ(compare_torrents(later, not_available, SortMode::SortByEta), std::partial_ordering::greater);
    EXPECT_EQ(compare_torrents(not_available, not_available, SortMode::SortByEta), std::partial_ordering::equivalent);

    // every ETA without a duration sorts the same
    auto const unknown = make(4, kv(TR_KEY_eta, static_cast<int64_t>(TR_ETA_UNKNOWN)));
    EXPECT_EQ(compare_torrents(not_available, unknown, SortMode::SortByEta), std::partial_ordering::equivalent);
}

TEST_F(AppTorrentSortTest, sortModeFieldsNameWhatTheComparatorReads)
{
    using tr::app::TorrentFieldSet;
    using tr::app::detail::sort_mode_fields;

    EXPECT_FALSE(sort_mode_fields(SortMode::SortByName).any());
    EXPECT_FALSE(sort_mode_fields(SortMode::SortById).any());
    EXPECT_EQ(Torrent::fields<TR_KEY_added_date>(), sort_mode_fields(SortMode::SortByAge));
    EXPECT_EQ(Torrent::fields<TR_KEY_eta>(), sort_mode_fields(SortMode::SortByEta));
    EXPECT_EQ(Torrent::fields<TR_KEY_queue_position>(), sort_mode_fields(SortMode::SortByQueue));
    EXPECT_EQ(Torrent::fields<TR_KEY_upload_ratio>(), sort_mode_fields(SortMode::SortByRatio));
    EXPECT_EQ(Torrent::fields<TR_KEY_size_when_done>(), sort_mode_fields(SortMode::SortBySize));

    // a mode that falls through to the next one's keys reads that mode's fields too
    auto const reads = [](SortMode const mode, TorrentFieldSet const& fields) {
        return (sort_mode_fields(mode) & fields) == fields;
    };
    EXPECT_TRUE(reads(
        SortMode::SortByProgress,
        sort_mode_fields(SortMode::SortByRatio) |
            Torrent::fields<TR_KEY_have_valid, TR_KEY_metadata_percent_complete, TR_KEY_seed_ratio_limit>()));
    EXPECT_TRUE(reads(
        SortMode::SortByState,
        sort_mode_fields(SortMode::SortByProgress) | Torrent::fields<TR_KEY_error, TR_KEY_status>()));
    EXPECT_TRUE(reads(
        SortMode::SortByActivity,
        sort_mode_fields(SortMode::SortByState) | Torrent::fields<TR_KEY_rate_download, TR_KEY_webseeds_sending_to_us>()));
}

// ---

TEST_F(AppTorrentSortTest, sorterListsTheModesGreatestKeysFirst)
{
    prefs_.set(TR_KEY_sort_mode, SortMode::SortBySize);
    auto const sorter = TorrentSorter{ prefs_ };

    auto const big = make(1, kv(TR_KEY_size_when_done, 200), kv(TR_KEY_name, "zulu"sv));
    auto const little = make(2, kv(TR_KEY_size_when_done, 100), kv(TR_KEY_name, "alpha"sv));
    EXPECT_EQ(compare(sorter, big, little), std::weak_ordering::less);
    EXPECT_EQ(compare(sorter, little, big), std::weak_ordering::greater);
}

TEST_F(AppTorrentSortTest, sorterBreaksTiesByNameThenByHash)
{
    auto const sorter = TorrentSorter{ prefs_ }; // by name, the default

    auto const alpha = make(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, HighHash));
    auto const beta = make(2, kv(TR_KEY_name, "beta"sv), kv(TR_KEY_hash_string, LowHash));
    EXPECT_EQ(compare(sorter, alpha, beta), std::weak_ordering::less);

    auto const low = make(3, kv(TR_KEY_name, "same"sv), kv(TR_KEY_hash_string, LowHash));
    auto const high = make(4, kv(TR_KEY_name, "same"sv), kv(TR_KEY_hash_string, HighHash));
    EXPECT_EQ(compare(sorter, low, high), std::weak_ordering::less);
    EXPECT_EQ(compare(sorter, low, low), std::weak_ordering::equivalent);
}

TEST_F(AppTorrentSortTest, sorterComparesNamesOnlyOnATie)
{
    prefs_.set(TR_KEY_sort_mode, SortMode::SortBySize);
    auto const sorter = TorrentSorter{ prefs_ };

    auto const big = make(1, kv(TR_KEY_size_when_done, 200));
    auto const little = make(2, kv(TR_KEY_size_when_done, 100));
    auto calls = 0;
    auto const compare_names = [&calls] {
        ++calls;
        return std::weak_ordering::equivalent;
    };
    EXPECT_EQ(sorter.compare(big, little, compare_names), std::weak_ordering::less);
    EXPECT_EQ(0, calls);
    EXPECT_EQ(sorter.compare(big, big, compare_names), std::weak_ordering::equivalent);
    EXPECT_EQ(1, calls);
}

TEST_F(AppTorrentSortTest, sorterReversesTheWholeOrder)
{
    prefs_.set(TR_KEY_sort_mode, SortMode::SortBySize);
    prefs_.set(TR_KEY_sort_reversed, true);
    auto const sorter = TorrentSorter{ prefs_ };

    auto const big = make(1, kv(TR_KEY_size_when_done, 200), kv(TR_KEY_name, "alpha"sv));
    auto const little = make(2, kv(TR_KEY_size_when_done, 100), kv(TR_KEY_name, "alpha"sv));
    auto const beta = make(3, kv(TR_KEY_size_when_done, 100), kv(TR_KEY_name, "beta"sv));
    auto const beta_high = make(4, kv(TR_KEY_size_when_done, 100), kv(TR_KEY_name, "beta"sv), kv(TR_KEY_hash_string, HighHash));
    EXPECT_EQ(compare(sorter, little, big), std::weak_ordering::less);
    EXPECT_EQ(compare(sorter, beta, little), std::weak_ordering::less);
    EXPECT_EQ(compare(sorter, beta_high, beta), std::weak_ordering::less);
}

TEST_F(AppTorrentSortTest, sorterFollowsThePrefsAndSaysWhatChanged)
{
    auto sorter = TorrentSorter{ prefs_ };
    auto changes = std::vector<TorrentSorter::Change>{};
    auto const tag = sorter.changed.connect_scoped(
        [&changes](TorrentSorter::Change const change) { changes.push_back(change); });

    auto const big = make(1, kv(TR_KEY_size_when_done, 200), kv(TR_KEY_name, "beta"sv));
    auto const little = make(2, kv(TR_KEY_size_when_done, 100), kv(TR_KEY_name, "alpha"sv));
    EXPECT_EQ(compare(sorter, big, little), std::weak_ordering::greater);

    prefs_.set(TR_KEY_sort_mode, SortMode::SortBySize);
    EXPECT_EQ(compare(sorter, big, little), std::weak_ordering::less);
    prefs_.set(TR_KEY_sort_reversed, true);
    EXPECT_EQ(compare(sorter, big, little), std::weak_ordering::greater);
    prefs_.set(TR_KEY_sort_reversed, true); // unchanged
    prefs_.set(TR_KEY_show_mode, tr::app::ShowMode::ShowPaused); // not the sorter's

    EXPECT_EQ((std::vector{ TorrentSorter::Change::Different, TorrentSorter::Change::Inverted }), changes);
}

TEST_F(AppTorrentSortTest, sorterFieldsAreTheModesPlusTheTieBreaks)
{
    auto const sorter = TorrentSorter{ prefs_ };
    auto constexpr TieBreaks = Torrent::fields<TR_KEY_hash_string, TR_KEY_name>();
    EXPECT_EQ(TieBreaks, sorter.fields());

    prefs_.set(TR_KEY_sort_mode, SortMode::SortByActivity);
    EXPECT_EQ(tr::app::detail::sort_mode_fields(SortMode::SortByActivity) | TieBreaks, sorter.fields());
}
