// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <compare>
#include <cstddef> // size_t
#include <ctime> // time_t
#include <initializer_list>
#include <iterator> // std::size()
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility> // std::move(), std::pair
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_peer_from
#include <libtransmission/values.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/keyed-rows.h"
#include "libtransmission-app/peer-list.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent.h"

#include "torrent-get-helpers.h"

using namespace std::literals;
using tr::app::Peer;
using tr::app::peer_source;
using tr::app::peer_state;
using tr::app::peer_status_lines;
using tr::app::PeerAddressKey;
using tr::app::PeerColumn;
using tr::app::PeerFlagLetters;
using tr::app::PeerListItem;
using tr::app::PeerState;
using tr::app::PeerStatusLine;
using tr::app::PeerStatusLines;
using tr::app::Torrent;
using tr::Values::Percent;
using tr::Values::Speed;

namespace
{

auto constexpr Now = time_t{ 1'700'000'000 };

[[nodiscard]] Peer make_peer(std::string_view const address)
{
    auto peer = Peer{};
    peer.address = address;
    return peer;
}

[[nodiscard]] Peer make_known_peer(std::string_view const address = "10.0.0.1"sv)
{
    auto peer = make_peer(address);
    peer.is_connected = false;
    return peer;
}

[[nodiscard]] PeerListItem make_item(Peer peer, Percent const progress = {})
{
    return { 1, std::move(peer), progress };
}

// `lo` sorts before `hi` by `column`
void expect_before(PeerListItem const& lo, PeerListItem const& hi, PeerColumn const column)
{
    EXPECT_EQ(lo.compare(hi, column), std::weak_ordering::less);
    EXPECT_EQ(hi.compare(lo, column), std::weak_ordering::greater);
}

} // namespace

TEST(PeerFlagsTest, noTwoFlagsShareALetter)
{
    auto letters = std::set<char>{};
    for (auto const& [flag, letter] : PeerFlagLetters) {
        EXPECT_TRUE(letters.insert(letter).second) << letter;
    }
}

TEST(PeerFlagsTest, lettersAreInFlagOrder)
{
    for (size_t i = 0; i < std::size(PeerFlagLetters); ++i) {
        EXPECT_EQ(static_cast<size_t>(PeerFlagLetters[i].first), i);
    }
}

TEST(PeerStateTest, theFirstMatchingRuleWins)
{
    auto peer = make_peer("10.0.0.1"sv);
    peer.is_connecting = true;
    peer.is_banned = true;
    peer.is_blocklisted = true;
    peer.next_attempt_time = Now + 1;
    peer.is_inactive = true;

    EXPECT_EQ(PeerState::Connected, peer_state(peer, Now));
    peer.is_connected = false;
    EXPECT_EQ(PeerState::Connecting, peer_state(peer, Now));
    peer.is_connecting = false;
    EXPECT_EQ(PeerState::Banned, peer_state(peer, Now));
    peer.is_banned = false;
    EXPECT_EQ(PeerState::Blocked, peer_state(peer, Now));
    peer.is_blocklisted = false;
    EXPECT_EQ(PeerState::Backoff, peer_state(peer, Now));
    peer.next_attempt_time = Now;
    EXPECT_EQ(PeerState::Idle, peer_state(peer, Now));
    peer.is_inactive = false;
    EXPECT_EQ(PeerState::Waiting, peer_state(peer, Now));
}

TEST(PeerSourceTest, namesEachSource)
{
    static auto constexpr Sources = std::array{
        std::pair{ "incoming"sv, TR_PEER_FROM_INCOMING }, std::pair{ "lpd"sv, TR_PEER_FROM_LPD },
        std::pair{ "tracker"sv, TR_PEER_FROM_TRACKER },   std::pair{ "dht"sv, TR_PEER_FROM_DHT },
        std::pair{ "pex"sv, TR_PEER_FROM_PEX },           std::pair{ "resume"sv, TR_PEER_FROM_RESUME },
        std::pair{ "ltep"sv, TR_PEER_FROM_LTEP },         std::pair{ "holepunch"sv, TR_PEER_FROM_HOLEPUNCH },
    };
    static_assert(std::size(Sources) == TR_PEER_FROM_N_TYPES);

    for (auto const& [name, source] : Sources) {
        EXPECT_EQ(std::optional{ source }, peer_source(name)) << name;
    }
}

// older sessions send none, and newer ones may add some
TEST(PeerSourceTest, hasNoneForAnUnknownName)
{
    EXPECT_FALSE(peer_source(""sv));
    EXPECT_FALSE(peer_source("carrier-pigeon"sv));
}

namespace
{

class PeerStatusLinesTest : public ::testing::Test
{
protected:
    using Phrase = PeerStatusLine::Phrase;

    struct Tor {
        bool paused = false;
        bool done = false;
    };

    static void expect_lines(Peer const& peer, Tor const tor, std::initializer_list<PeerStatusLine> const expected)
    {
        EXPECT_EQ(PeerStatusLines(expected), peer_status_lines(peer, tor.paused, tor.done, Now));
    }
};

} // namespace

TEST_F(PeerStatusLinesTest, aConnectedPeerHasNone)
{
    expect_lines(make_peer("10.0.0.1"sv), {}, {});
}

TEST_F(PeerStatusLinesTest, connectingBannedAndBlockedHaveOneReason)
{
    auto peer = make_known_peer();
    peer.is_connecting = true;
    expect_lines(peer, {}, { { .phrase = Phrase::Handshaking } });

    peer = make_known_peer();
    peer.is_banned = true;
    expect_lines(peer, {}, { { .phrase = Phrase::CorruptData } });

    peer = make_known_peer();
    peer.is_blocklisted = true;
    expect_lines(peer, {}, { { .phrase = Phrase::OnBlocklist } });
}

TEST_F(PeerStatusLinesTest, aBackoffNamesItsCausesAndItsEnd)
{
    auto peer = make_known_peer();
    peer.next_attempt_time = Now + 120;
    expect_lines(peer, {}, { { .phrase = Phrase::RecentlyDisconnected }, { .phrase = Phrase::NextAttempt, .seconds = 120 } });

    peer.is_connectable = false;
    peer.fruitless_count = 2U;
    expect_lines(
        peer,
        {},
        { { .phrase = Phrase::Unreachable },
          { .phrase = Phrase::Fruitless, .count = 2 },
          { .phrase = Phrase::NextAttempt, .seconds = 120 } });

    // there is no next attempt while the torrent does not run
    expect_lines(
        peer,
        { .paused = true },
        { { .phrase = Phrase::Unreachable },
          { .phrase = Phrase::Fruitless, .count = 2 },
          { .phrase = Phrase::TorrentPaused } });
}

TEST_F(PeerStatusLinesTest, anIdlePeerSaysForHowLongIfItEverChanged)
{
    auto peer = make_known_peer();
    peer.is_inactive = true;
    expect_lines(peer, {}, { { .phrase = Phrase::DroppedFirst } });

    peer.connection_changed_time = Now - 3600;
    expect_lines(peer, {}, { { .phrase = Phrase::Inactive, .seconds = 3600 }, { .phrase = Phrase::DroppedFirst } });
}

TEST_F(PeerStatusLinesTest, aWaitingPeerSaysWhatItWaitsFor)
{
    auto peer = make_known_peer();
    expect_lines(peer, { .paused = true, .done = true }, { { .phrase = Phrase::TorrentPaused } });
    expect_lines(peer, { .done = true }, { { .phrase = Phrase::NeedsSlot } });

    peer.is_upload_only = true;
    expect_lines(peer, { .done = true }, { { .phrase = Phrase::NothingToExchange } });
    expect_lines(peer, {}, { { .phrase = Phrase::NeedsSlot } });

    // a seed downloads nothing either, also when the session sends no upload-only hint
    peer = make_known_peer();
    peer.is_seed = true;
    expect_lines(peer, { .done = true }, { { .phrase = Phrase::NothingToExchange } });
    expect_lines(peer, {}, { { .phrase = Phrase::NeedsSlot } });
}

// without metadata, `left_until_done` is 0
TEST_F(PeerStatusLinesTest, aMagnetLinkIsNotDone)
{
    auto prefs = tr::app::Prefs{};
    auto tor = tr::app::Torrent{ prefs, 1 };
    tor.update(make_row(1, kv(TR_KEY_status, int64_t{ TR_STATUS_DOWNLOAD })));
    ASSERT_FALSE(tor.has_metadata());

    auto peer = make_known_peer();
    peer.is_upload_only = true;
    auto const lines = tr::app::PeerListItem{ tor, peer, Now }.status_lines(Now);
    EXPECT_EQ((PeerStatusLines{ { .phrase = Phrase::NeedsSlot } }), lines);
}

// only a torrent that transfers connects to peers
TEST_F(PeerStatusLinesTest, aQueuedOrCheckingTorrentDoesNotRun)
{
    auto prefs = tr::app::Prefs{};
    auto tor = tr::app::Torrent{ prefs, 1 };
    auto const peer = make_known_peer();

    for (auto const status : { TR_STATUS_CHECK_WAIT, TR_STATUS_CHECK, TR_STATUS_DOWNLOAD_WAIT, TR_STATUS_SEED_WAIT }) {
        tor.update(make_row(1, kv(TR_KEY_status, int64_t{ status })));
        auto const lines = tr::app::PeerListItem{ tor, peer, Now }.status_lines(Now);
        EXPECT_EQ((PeerStatusLines{ { .phrase = Phrase::TorrentPaused } }), lines) << status;
    }
}

TEST(PeerAddressKeyTest, sortsIpv4ThenIpv6ThenText)
{
    static auto constexpr Sorted = std::array{
        "9.0.0.1"sv, "10.0.0.1"sv, "10.0.0.20"sv, "::1"sv, "2001:db8::1"sv, "2001:db8::a"sv, "a.example"sv, "B.example"sv,
    };

    for (size_t i = 1; i < std::size(Sorted); ++i) {
        EXPECT_LT(PeerAddressKey{ Sorted[i - 1] }, PeerAddressKey{ Sorted[i] }) << Sorted[i - 1] << " vs " << Sorted[i];
    }
}

TEST(PeerAddressKeyTest, textIgnoresAsciiCase)
{
    EXPECT_EQ(PeerAddressKey{ "Peer.Example"sv }, PeerAddressKey{ "peer.example"sv });
}

TEST(PeerColumnsTest, areInDisplayOrder)
{
    for (size_t i = 0; i < std::size(tr::app::PeerColumns); ++i) {
        EXPECT_EQ(static_cast<size_t>(tr::app::PeerColumns[i]), i);
    }
}

TEST(PeerColumnsTest, eachPreferenceAddsItsColumns)
{
    using tr::app::is_peer_column_shown;

    for (auto const column : tr::app::PeerColumns) {
        auto const needs_extra = column == PeerColumn::UploadRequests || column == PeerColumn::DownloadRequests ||
            column == PeerColumn::Source || column == PeerColumn::Fails;
        auto const needs_not_connected = column == PeerColumn::State || column == PeerColumn::Fails;

        for (auto const extra : { false, true }) {
            for (auto const not_connected : { false, true }) {
                EXPECT_EQ(
                    (extra || !needs_extra) && (not_connected || !needs_not_connected),
                    is_peer_column_shown(column, extra, not_connected))
                    << static_cast<int>(column) << ' ' << extra << ' ' << not_connected;
            }
        }
    }
}

TEST(PeerListItemTest, keyIsTorrentAddressAndPort)
{
    auto peer = make_peer("10.0.0.1"sv);
    peer.port = 51413U;
    auto const item = PeerListItem{ 7, std::move(peer), Percent{} };
    EXPECT_EQ(item.key(), (tr::app::PeerKey{ .torrent_id = 7, .address = "10.0.0.1", .port = 51413U }));
}

TEST(PeerListItemTest, aZeroCellIsBlank)
{
    auto const blank = make_item(make_peer("10.0.0.1"sv)).cells();
    EXPECT_FALSE(blank.upload_speed);
    EXPECT_FALSE(blank.upload_requests);
    EXPECT_FALSE(blank.download_speed);
    EXPECT_FALSE(blank.download_requests);
    EXPECT_FALSE(blank.progress);
    EXPECT_FALSE(blank.fails);

    auto peer = make_peer("10.0.0.1"sv);
    peer.rate_to_peer = Speed{ 1U, Speed::Units::KByps };
    peer.active_reqs_to_client = 2U;
    peer.rate_to_client = Speed{ 3U, Speed::Units::KByps };
    peer.active_reqs_to_peer = 4U;
    peer.fruitless_count = 5U;
    auto const cells = make_item(std::move(peer), Percent{ 1U, 2U }).cells();
    EXPECT_EQ(Speed(1U, Speed::Units::KByps), cells.upload_speed);
    EXPECT_EQ(2U, cells.upload_requests);
    EXPECT_EQ(Speed(3U, Speed::Units::KByps), cells.download_speed);
    EXPECT_EQ(4U, cells.download_requests);
    EXPECT_EQ((Percent{ 1U, 2U }), cells.progress);
    EXPECT_EQ(5U, cells.fails);
}

TEST(PeerListItemTest, comparesEachColumn)
{
    // `lo` has the later address, so only the column can put it first
    auto lo = make_peer("10.0.0.1"sv);
    auto hi = make_peer("9.0.0.1"sv);
    expect_before(make_item(hi), make_item(lo), PeerColumn::Address);

    lo.rate_to_peer = Speed{ 1U, Speed::Units::Byps };
    hi.rate_to_peer = Speed{ 2U, Speed::Units::Byps };
    expect_before(make_item(lo), make_item(hi), PeerColumn::UploadSpeed);

    lo.rate_to_client = Speed{ 1U, Speed::Units::Byps };
    hi.rate_to_client = Speed{ 2U, Speed::Units::Byps };
    expect_before(make_item(lo), make_item(hi), PeerColumn::DownloadSpeed);

    lo.active_reqs_to_client = 1U;
    hi.active_reqs_to_client = 2U;
    expect_before(make_item(lo), make_item(hi), PeerColumn::UploadRequests);

    lo.active_reqs_to_peer = 1U;
    hi.active_reqs_to_peer = 2U;
    expect_before(make_item(lo), make_item(hi), PeerColumn::DownloadRequests);

    lo.flags = "D";
    hi.flags = "U";
    expect_before(make_item(lo), make_item(hi), PeerColumn::Flags);

    lo.client_name = "Alpha";
    hi.client_name = "Beta";
    expect_before(make_item(lo), make_item(hi), PeerColumn::Client);

    expect_before(make_item(lo, Percent{ 1U, 4U }), make_item(hi, Percent{ 3U, 4U }), PeerColumn::Progress);

    lo.from_first = "dht";
    hi.from_first = "pex";
    expect_before(make_item(lo), make_item(hi), PeerColumn::Source);

    // by `tr_peer_from`, not by the RPC names, which put "resume" first
    lo.from_first = "tracker";
    hi.from_first = "resume";
    expect_before(make_item(lo), make_item(hi), PeerColumn::Source);

    lo.fruitless_count = 1U;
    hi.fruitless_count = 2U;
    expect_before(make_item(lo), make_item(hi), PeerColumn::Fails);

    expect_before(
        PeerListItem{ 1, lo, Percent{}, PeerState::Waiting },
        PeerListItem{ 1, hi, Percent{}, PeerState::Backoff },
        PeerColumn::State);

    // encrypted first
    lo.is_encrypted = true;
    hi.is_encrypted = false;
    expect_before(make_item(lo), make_item(hi), PeerColumn::Encrypted);
}

TEST(PeerListItemTest, clientNamesIgnoreCase)
{
    auto lo = make_peer("10.0.0.2"sv);
    auto hi = make_peer("10.0.0.1"sv);
    lo.client_name = "libtorrent";
    hi.client_name = "Transmission";
    expect_before(make_item(lo), make_item(hi), PeerColumn::Client);
}

TEST(PeerListItemTest, tiesGoByAddressPortAndTorrent)
{
    // equal by every column but the address
    expect_before(make_item(make_peer("9.0.0.1"sv)), make_item(make_peer("10.0.0.1"sv)), PeerColumn::DownloadSpeed);

    auto lo = make_peer("10.0.0.1"sv);
    auto hi = lo;
    lo.port = 1U;
    hi.port = 2U;
    expect_before(make_item(lo), make_item(hi), PeerColumn::DownloadSpeed);

    expect_before(PeerListItem{ 1, lo, Percent{} }, PeerListItem{ 2, lo, Percent{} }, PeerColumn::DownloadSpeed);
    EXPECT_EQ(make_item(lo).compare(make_item(lo), PeerColumn::DownloadSpeed), std::weak_ordering::equivalent);
}

// so a client can leave an unchanged row alone
TEST(PeerListItemTest, equalsOnlyAnItemThatShowsTheSame)
{
    auto peer = make_known_peer();
    auto const item = make_item(peer);
    EXPECT_EQ(item, make_item(peer));

    peer.fruitless_count = 1U;
    EXPECT_NE(item, make_item(peer));
}

namespace
{

class PeerRowsTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto connected = tr_variant::Map{ 2U };
        connected.try_emplace(TR_KEY_address, "10.0.0.1"sv);
        connected.try_emplace(TR_KEY_is_connected, true);

        auto known = connected.clone();
        auto backoff = tr_variant::Map{ 3U };
        backoff.try_emplace(TR_KEY_address, "10.0.0.2"sv);
        backoff.try_emplace(TR_KEY_is_connected, false);
        backoff.try_emplace(TR_KEY_next_attempt_time, int64_t{ Now + 60 });

        tor_.update(make_row(
            1,
            kv(TR_KEY_peers, make_list(std::move(connected))),
            kv(TR_KEY_known_peers, make_list(std::move(known), std::move(backoff)))));
    }

    // the addresses that the rows show after a refresh, sorted
    [[nodiscard]] std::vector<std::string> refresh(bool const not_connected, time_t const now = Now)
    {
        auto const torrents = std::array<Torrent const*, 1U>{ &tor_ };
        tr::app::refresh_peer_rows(
            rows_,
            torrents,
            not_connected,
            now,
            [this](PeerListItem item) {
                auto address = item.peer().address;
                shown_.insert_or_assign(address, std::move(item));
                return address;
            },
            [this](std::string const& address, PeerListItem item) { shown_.insert_or_assign(address, std::move(item)); },
            [this](std::string const& address) { shown_.erase(address); });

        auto addresses = std::vector<std::string>{};
        for (auto const& [address, item] : shown_) {
            addresses.push_back(address);
        }
        return addresses;
    }

    tr::app::Prefs prefs_;
    Torrent tor_{ prefs_, 1 };
    tr::app::KeyedRows<tr::app::PeerKey, std::string> rows_;
    std::map<std::string, PeerListItem> shown_;
};

} // namespace

TEST_F(PeerRowsTest, theNotConnectedPeersShowOnRequest)
{
    EXPECT_EQ((std::vector{ "10.0.0.1"s }), refresh(false));
    EXPECT_EQ((std::vector{ "10.0.0.1"s, "10.0.0.2"s }), refresh(true));
    EXPECT_EQ(2U, std::size(shown_));
    EXPECT_EQ((std::vector{ "10.0.0.1"s }), refresh(false));
}

TEST_F(PeerRowsTest, aRowsStateFollowsTheClock)
{
    std::ignore = refresh(true);
    EXPECT_EQ(PeerState::Backoff, shown_.at("10.0.0.2").state());
    std::ignore = refresh(true, Now + 60);
    EXPECT_EQ(PeerState::Waiting, shown_.at("10.0.0.2").state());
}

// e.g. it connected to us, while we still wait to dial the port it listens on
TEST_F(PeerRowsTest, aConnectedPeerAndAKnownOneCanShareAnAddress)
{
    auto known = tr_variant::Map{ 2U };
    known.try_emplace(TR_KEY_address, "10.0.0.1"sv);
    known.try_emplace(TR_KEY_is_connected, false);
    tor_.update(make_row(1, kv(TR_KEY_known_peers, make_list(std::move(known)))));

    auto n_added = 0;
    auto const torrents = std::array<Torrent const*, 1U>{ &tor_ };
    auto rows = tr::app::KeyedRows<tr::app::PeerKey, int>{};
    tr::app::refresh_peer_rows(
        rows,
        torrents,
        true,
        Now,
        [&n_added](PeerListItem const& /*item*/) { return ++n_added; },
        [](int /*row*/, PeerListItem const& /*item*/) { FAIL(); },
        [](int /*row*/) { FAIL(); });
    EXPECT_EQ(2, n_added);
}
