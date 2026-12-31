// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <libtransmission/crypto-utils.h>
#include <libtransmission/digest.h>

#include "session-test-fixtures.h"
#include "mock-rpc-session-test.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

// TransmissionTest's suite setup brings up networking (Winsock on Windows) before the mock server binds.
class AppSessionErrorReplyTest
    : public TransmissionTest
    , public SessionUnderTest<>
{
};

// `hash_string` values, for the tests that list torrents by info hash
auto constexpr AlphaHash = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"sv;
auto constexpr BravoHash = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"sv;

// An error reply may carry a partial `data.result`; applied as a complete list, it would empty the list.
TEST_F(AppSessionErrorReplyTest, leavesTheListAlone)
{
    static auto constexpr ErrorBody =
        R"({"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"bad fields","data":{"result":{"torrents":[]}}}})"sv;
    auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ ErrorBody } };
    rpc_.start(server.url());

    auto const row = make_row(1, kv(TR_KEY_name, "kept"sv));
    session_.torrents().update(make_args(make_list(row.clone())), TorrentList::Coverage::Partial);
    ASSERT_EQ(1U, session_.torrents().size());

    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the fetch's reply landed before this one
    loop_.drain();
    EXPECT_EQ(1U, session_.torrents().size());
}

// A network error can end with the daemon still running, its torrents numbered as before.
TEST_F(AppSessionErrorReplyTest, aReplyAfterANetworkErrorKeepsTheList)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]}})"sv;
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(garbled.url());

    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "listed"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    auto info = tr_variant::Map{ 1U };
    info.try_emplace(TR_KEY_version, "4.0"sv);
    session_.import_session_info(info);
    session_.test_port();
    ASSERT_TRUE(loop_.pump_until([this] { return session_.port_status(TR_AF_INET) == Session::PortStatus::Error; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());

    auto reconnects = Emissions{ session_.reconnected };
    auto renumberings = Emissions{ session_.renumbered };
    auto removals = Emissions{ session_.torrents().rows_removing };

    rpc_.start(server.url());
    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&reconnects] { return std::size(reconnects) == 1U; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the reconnect's own refresh landed before this one
    loop_.drain();

    EXPECT_TRUE(std::empty(renumberings));
    EXPECT_TRUE(std::empty(removals)) << "a view keeps its selection";
    ASSERT_EQ(1U, session_.torrents().size());
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ("listed"sv, tor->name());
    EXPECT_EQ("4.0"sv, session_.session_version());
    EXPECT_EQ(Session::PortStatus::Unknown, session_.port_status(TR_AF_INET));
}

// A daemon that restarted may have renumbered its torrents and changed its settings, and its replies
// show it whether or not a network error came between, e.g. after a restart between two polls.
TEST_F(AppSessionErrorReplyTest, aReplyThatRenumbersTheTorrentsClearsTheListAndTheSessionInfo)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}]}})"sv;
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(server.url());

    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "listed"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    auto const recent = std::vector<std::string>{ "/a" };
    auto info = tr_variant::Map{ 3U };
    info.try_emplace(TR_KEY_version, "4.0"sv);
    info.try_emplace(TR_KEY_session_id, "not-a-local-session"sv);
    info.try_emplace(TR_KEY_recent_download_paths, tr::serializer::to_variant(recent));
    session_.import_session_info(info);
    auto stats = tr_variant::Map{ 1U };
    stats.insert_or_assign(TR_KEY_current_stats, make_stats_map(300U, 100U, 1U));
    session_.import_session_stats(stats);

    auto reconnects = Emissions{ session_.reconnected };
    auto type_changes = Emissions{ session_.type_changed };
    auto listed_at_renumbering = std::vector<size_t>{};
    auto version_at_renumbering = std::string{};
    auto const tag = session_.renumbered.connect_scoped([&] {
        listed_at_renumbering.push_back(session_.torrents().size());
        version_at_renumbering = session_.session_version();
    });

    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&listed_at_renumbering] { return !std::empty(listed_at_renumbering); }));
    EXPECT_EQ(std::vector<size_t>{ 0U }, listed_at_renumbering);
    EXPECT_TRUE(std::empty(version_at_renumbering));
    EXPECT_TRUE(std::empty(reconnects));
    // a renumbering keeps the type, recent paths and stats, so the dialogs that follow them don't flicker
    EXPECT_TRUE(std::empty(type_changes));
    EXPECT_EQ(recent, session_.recent_download_paths());
    EXPECT_EQ(300U, session_.stats().uploadedBytes);

    // the refetch lists the torrent the session numbers 1 now
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().find(1) != nullptr; }));
    loop_.drain();
    EXPECT_EQ(std::vector<size_t>{ 0U }, listed_at_renumbering);
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_FALSE(tor->has_name());
}

// e.g. the first reply from a daemon that restarted
TEST_F(AppSessionErrorReplyTest, aRenumberingReplyMayEndANetworkError)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"name":"bravo","hash_string":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}]}})"sv;
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(garbled.url());

    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());

    auto reconnects = Emissions{ session_.reconnected };
    auto renumberings = Emissions{ session_.renumbered };

    rpc_.start(server.url());
    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&reconnects] { return std::size(reconnects) == 1U; }));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().find(1) != nullptr; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    loop_.drain();

    EXPECT_EQ(1U, std::size(renumberings));
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ("bravo"sv, tor->name());
}

// A reply that ends a network error is applied like any other, as is the re-fetch it leads to.
TEST_F(AppSessionErrorReplyTest, aReconnectingSetKeepsItsFollowUpRefetch)
{
    static auto constexpr DetailBody =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"name":"listed","hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","peer_limit":42}]}})"sv;
    static auto constexpr EmptyBody = R"({"jsonrpc":"2.0","id":1,"result":{}})"sv;
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([srv = server.get()](evhttp_request* const req) {
        auto const body = srv->lastRequest().body;
        // only `DetailPoll` asks for `peer_limit`; `MainAll` gets an empty result so it cannot mask a dropped refetch
        auto const reply = body.contains("\"peer_limit\"") && body.contains("\"torrent_get\"") ? DetailBody : EmptyBody;
        tr::test::LoopbackServer::reply(req, 200, "OK", reply);
    });
    rpc_.start(garbled.url());

    session_.torrents().update(
        make_args(
            make_list(make_row(1, kv(TR_KEY_name, "listed"sv), kv(TR_KEY_hash_string, AlphaHash), kv(TR_KEY_peer_limit, 7)))),
        TorrentList::Coverage::Partial);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());

    auto done_tags = std::vector<Session::Tag>{};
    auto const conn = session_.torrent_set_done.connect_scoped(
        [&done_tags](Session::Tag const tag, Session::SetResult const& /*result*/) { done_tags.push_back(tag); });

    rpc_.start(server->url("/transmission/rpc"));
    auto const tag = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 42);
    ASSERT_NE(Session::Tag{}, tag);
    ASSERT_TRUE(loop_.pump_until([&done_tags] { return !std::empty(done_tags); }));
    loop_.drain();
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ(42U, tor->peer_limit());
}

// A fetch sent before a renumbering cleared the list is dropped when its reply arrives.
TEST_F(AppSessionErrorReplyTest, aFetchFromBeforeAClearIsDropped)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"name":"stale","hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]}})"sv;
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);

    session_.refresh_active_torrents();
    session_.torrents().clear();

    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    loop_.drain();
    EXPECT_EQ(0U, session_.torrents().size());
}

// e.g. a folder of .torrent files dropped on the window
TEST_F(AppSessionErrorReplyTest, aBurstOfAddsIsFetchedInOneGo)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true,
                                       /*require_auth=*/false,
                                       R"({"jsonrpc":"2.0","id":1,"result":{"torrent_added":{"id":3}}})" };
    rpc_.start(server.url());
    for (int i = 0; i < 3; ++i) {
        session_.add_torrent(AddData{ MagnetLink });
    }

    auto const n_requests = [&server](std::string_view const method) {
        return std::ranges::count_if(server.request_bodies(), [method](auto const& body) {
            return parse_request(body).method == method;
        });
    };
    ASSERT_TRUE(loop_.pump_until([&n_requests] { return n_requests("torrent_get"sv) != 0; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // so a second fetch would have been sent
    EXPECT_LE(3, n_requests("torrent_add"sv)); // the first try may get a 409
    EXPECT_EQ(1, n_requests("torrent_get"sv));
}

// On a slow link, a poll's long reply may arrive after the short one to a later removal.
TEST_F(AppSessionErrorReplyTest, aPollFromBeforeARemovalDoesNotReviveTheTorrent)
{
    static auto constexpr PollBody =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]}})"sv;
    static auto constexpr EmptyBody = R"({"jsonrpc":"2.0","id":1,"result":{}})"sv;
    auto poll = std::atomic<evhttp_request*>{ nullptr };
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([srv = server.get(), &poll](evhttp_request* const req) {
        auto const body = srv->lastRequest().body;
        if (body.contains("recently")) { // `recently_active`, in either style of name
            poll = req; // answered along with a request for the stats
            return;
        }
        if (auto* const held = body.contains("stats") ? poll.exchange(nullptr) : nullptr; held != nullptr) {
            tr::test::LoopbackServer::reply(held, 200, "OK", PollBody);
        }
        tr::test::LoopbackServer::reply(req, 200, "OK", EmptyBody);
    });
    rpc_.start(server->url("/transmission/rpc"));
    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);

    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&poll] { return poll != nullptr; }));
    session_.remove_torrents({ session_.torrents().find(1)->hash() }, false);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().empty(); }));

    auto n_replies = 0;
    auto const conn = rpc_.network_response.connect_scoped([&n_replies](bool const /*answered*/) { ++n_replies; });
    session_.refresh_session_stats();
    ASSERT_TRUE(loop_.pump_until([&n_replies] { return n_replies == 2; }));
    EXPECT_EQ(0U, session_.torrents().size());
}

// e.g. a tracker added to many torrents, each with a list of its own
TEST_F(AppSessionErrorReplyTest, aBurstOfEditsIsReFetchedInOneGo)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);

    auto done = Emissions<Session::Tag, Session::SetResult const&>{ session_.torrent_set_done };
    auto tags = std::vector<Session::Tag>{};
    for (auto const id : { 1, 2, 3 }) {
        tags.push_back(session_.set_torrents({ id }, TR_KEY_peer_limit, 7));
    }
    ASSERT_TRUE(loop_.pump_until([&done] { return std::size(done) == 3U; }));
    loop_.drain();

    auto n_gets = 0;
    for (auto const& body : server.request_bodies()) {
        if (auto const request = parse_request(body); request.method == "torrent_get"sv) {
            ++n_gets;
            EXPECT_EQ((std::vector<tr_torrent_id_t>{ 1, 2, 3 }), request.ids);
        }
    }
    EXPECT_EQ(1, n_gets);
}

// A reply that never comes holds up only the edits that share its re-fetch.
TEST_F(AppSessionErrorReplyTest, aStalledEditHoldsUpNoEditOfAnotherKind)
{
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([srv = server.get()](evhttp_request* const req) {
        auto body = srv->lastRequest().body;
        std::ranges::replace(body, '-', '_'); // the client may use either style of name
        if (!body.contains("torrent_set") || !body.contains("peer_limit")) {
            tr::test::LoopbackServer::reply(req, 200, "OK", R"({"jsonrpc":"2.0","id":1,"result":{}})");
        }
    });
    rpc_.start(server->url("/transmission/rpc"));

    auto done = std::vector<Session::Tag>{};
    auto const conn = session_.torrent_set_done.connect_scoped(
        [&done](Session::Tag const tag, Session::SetResult const& /*result*/) { done.push_back(tag); });
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    auto const tag = session_.set_torrents({ 1 }, TR_KEY_tracker_list, "a"s, TorrentKeySet::DetailPollTrackers);
    ASSERT_TRUE(loop_.pump_until([&done] { return !std::empty(done); }));
    EXPECT_EQ(std::vector{ tag }, done);
}

// e.g. a local daemon that has quit, so sleep would interrupt nothing
TEST_F(AppSessionErrorReplyTest, aNetworkErrorLetsTheMachineSleep)
{
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    rpc_.start(garbled.url());
    session_.set_session_type(Session::Type::Local);
    auto stats = tr_variant::Map{ 1U };
    stats.insert_or_assign(TR_KEY_busy, true);
    session_.import_session_stats(stats);
    EXPECT_TRUE(session_.should_inhibit_sleep());

    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    EXPECT_FALSE(session_.should_inhibit_sleep());
}

// A pre-renumbering `set_torrents()` still fires `torrent_set_done` without re-fetching its stale ids.
TEST_F(AppSessionErrorReplyTest, aSetFromBeforeAClearSkipsItsRefetch)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);

    auto done_tags = std::vector<Session::Tag>{};
    auto const conn = session_.torrent_set_done.connect_scoped(
        [&done_tags](Session::Tag const tag, Session::SetResult const& /*result*/) { done_tags.push_back(tag); });

    auto const tag = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    ASSERT_NE(Session::Tag{}, tag);
    session_.torrents().clear();

    ASSERT_TRUE(loop_.pump_until([&done_tags] { return !std::empty(done_tags); }));
    loop_.drain();
    EXPECT_EQ((std::vector{ tag }), done_tags);

    for (auto const& body : server.request_bodies()) {
        EXPECT_NE("torrent_get"sv, parse_request(body).method);
    }
}

class AppSessionRemoveTest : public MockRpcSessionTest
{
protected:
    void SetUp() override
    {
        connect();
    }

    void list(tr_torrent_id_t const alpha_id, tr_torrent_id_t const bravo_id)
    {
        session_.torrents().update(
            make_args(make_list(
                make_row(alpha_id, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, AlphaHash)),
                make_row(bravo_id, kv(TR_KEY_name, "bravo"sv), kv(TR_KEY_hash_string, BravoHash)))),
            TorrentList::Coverage::Complete);
    }

    // waits until a `torrent_remove` is answered, then returns every `torrent_remove` sent since the previous call
    [[nodiscard]] std::vector<Request> answered_removes()
    {
        auto const removes = [this] {
            auto requests = std::vector<Request>{};
            auto const bodies = server_.request_bodies();
            for (auto iter = std::begin(bodies) + static_cast<std::ptrdiff_t>(seen_); iter != std::end(bodies); ++iter) {
                if (auto request = parse_request(*iter); request.method == "torrent_remove"sv) {
                    requests.push_back(std::move(request));
                }
            }
            return requests;
        };
        EXPECT_TRUE(loop_.pump_until([&removes] { return !std::empty(removes()); }));
        std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the remove's reply landed before this one
        loop_.drain();
        auto result = removes();
        seen_ = std::size(server_.request_bodies());
        return result;
    }
};

// A prompt takes the hashes before the user answers, and a daemon that restarts meanwhile
// may give a torrent's id to another.
TEST_F(AppSessionRemoveTest, removeNamesItsTorrentsByHash)
{
    list(1, 2);

    session_.remove_torrents({ tr_sha1_from_string(AlphaHash).value_or(tr_sha1_digest_t{}) }, true);

    // the restart renumbers the list before the session answers
    session_.torrents().clear();
    list(2, 1);

    auto const requests = answered_removes();
    ASSERT_EQ(1U, std::size(requests));
    auto const& request = requests.front();
    EXPECT_EQ(std::optional{ true }, request.params.value_if<bool>(TR_KEY_delete_local_data));
    EXPECT_EQ(
        std::optional{ std::vector{ std::string{ AlphaHash } } },
        tr::serializer::to_value<std::vector<std::string>>(request.params, TR_KEY_ids));

    // the renumbering cleared the list since, so the next poll decides
    EXPECT_NE(nullptr, session_.torrents().find(2));
}

// e.g. another client adds it again before the session answers
TEST_F(AppSessionRemoveTest, aRemoveLeavesTheTorrentAddedAgainMeanwhile)
{
    list(1, 2);

    session_.remove_torrents({ tr_sha1_from_string(AlphaHash).value_or(tr_sha1_digest_t{}) }, false);
    session_.torrents().update(
        make_args(make_list(make_row(3, kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    ASSERT_EQ(nullptr, session_.torrents().find(1));

    ASSERT_EQ(1U, std::size(answered_removes()));
    EXPECT_NE(nullptr, session_.torrents().find(3));
    EXPECT_NE(nullptr, session_.torrents().find(2));
}

// e.g. a session that predates the method
TEST_F(AppSessionErrorReplyTest, aFailedStatsResetFiresTheSignal)
{
    static auto constexpr ErrorBody = R"({"jsonrpc":"2.0","id":1,"error":{"code":-32601,"message":"Method not found"}})"sv;
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ ErrorBody } };
    rpc_.start(server.url());

    auto failures = Emissions{ session_.session_stats_reset_failed };
    auto updates = Emissions{ session_.stats_updated };

    session_.reset_session_stats();
    ASSERT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_EQ("Method not found"sv, failures.front().message);
    loop_.drain();
    EXPECT_TRUE(std::empty(updates));
}

// e.g. Preferences sends several as it closes
TEST_F(AppSessionErrorReplyTest, aBurstOfRefusedEditsMakesOneReport)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true,
                                       /*require_auth=*/false,
                                       R"({"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"no"}})" };
    rpc_.start(server.url());
    auto set_failures = Emissions{ session_.session_set_failed };
    auto edit_failures = Emissions{ session_.torrent_edit_failed };

    for (auto const n_bursts : { 1U, 2U }) {
        prefs_.set(TR_KEY_download_dir, fmt::format("relative/{:d}", n_bursts));
        prefs_.set(TR_KEY_peer_limit_global, 100U + n_bursts);
        std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
        std::ignore = session_.set_torrents({ 1 }, TR_KEY_labels, std::vector{ "a"s });
        ASSERT_TRUE(
            loop_.pump_until([&] { return std::size(set_failures) == n_bursts && std::size(edit_failures) == n_bursts; }));
        loop_.drain();
        EXPECT_EQ(n_bursts, std::size(set_failures));
        EXPECT_EQ(n_bursts, std::size(edit_failures));
    }
    EXPECT_EQ("no"sv, set_failures.front().message);
    EXPECT_EQ("no"sv, edit_failures.front().message);

    // the caller reports it
    auto done = Emissions<Session::Tag, Session::SetResult const&>{ session_.torrent_set_done };
    std::ignore = session_.set_torrents(
        { 1 },
        TR_KEY_tracker_list,
        "http://example.com/announce"s,
        TorrentKeySet::DetailPollTrackers,
        Session::RefusalReport::Caller);
    ASSERT_TRUE(loop_.pump_until([&done] { return !std::empty(done); }));
    EXPECT_EQ(2U, std::size(edit_failures));
}

// The connection's own indicator says that the daemon is unreachable.
TEST_F(AppSessionErrorReplyTest, anEditThatNeverArrivesMakesNoReport)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not a reply" };
    rpc_.start(server.url());
    auto set_failures = Emissions{ session_.session_set_failed };
    auto edit_failures = Emissions{ session_.torrent_edit_failed };
    auto done = Emissions<Session::Tag, Session::SetResult const&>{ session_.torrent_set_done };

    prefs_.set(TR_KEY_peer_limit_global, 101U);
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    ASSERT_TRUE(loop_.pump_until([&done] { return !std::empty(done); }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the pref's reply landed before this one
    EXPECT_TRUE(session_.has_network_error());
    EXPECT_TRUE(std::empty(set_failures));
    EXPECT_TRUE(std::empty(edit_failures));
}

} // namespace
