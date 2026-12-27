// This file Copyright (C) 2026 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <event2/http.h>
#include <event2/util.h>

#include <fmt/format.h>

#include <gtest/gtest.h>

#ifdef WITH_UTP
#include <libutp/utp.h>
#endif

#include <libtransmission/transmission.h>

#define LIBTRANSMISSION_ANNOUNCER_MODULE
#include <libtransmission/announcer-common.h>
#include <libtransmission/announcer.h>
#include <libtransmission/log.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/quark.h>
#include <libtransmission/session.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-dht.h>
#include <libtransmission/tr-utp.h>
#include <libtransmission/variant.h>

#include "loopback-server.h"
#include "session-fixtures.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{

namespace
{
// Makes a server an HTTP tracker, and keeps the URIs of the announces it gets.
class AnnounceRecorder
{
public:
    explicit AnnounceRecorder(LoopbackServer& server)
    {
        server.setHandler([state = state_](evhttp_request* req) {
            if (auto uri = std::string{ evhttp_request_get_uri(req) }; uri.contains("/announce"sv)) {
                auto const lock = std::scoped_lock{ state->mutex };
                state->uris.emplace_back(std::move(uri));
            }
            LoopbackServer::reply(req, HTTP_OK, "OK", "d8:intervali1800e5:peers0:e"sv);
        });
    }

    [[nodiscard]] std::vector<std::string> uris() const
    {
        auto const lock = std::scoped_lock{ state_->mutex };
        return state_->uris;
    }

private:
    struct State {
        std::mutex mutex;
        std::vector<std::string> uris;
    };

    // shared with the server's thread
    std::shared_ptr<State> const state_ = std::make_shared<State>();
};
} // namespace

// A closing session has given up its port forwarding and its sockets.
TEST_F(SessionTest, bindInterfaceChangeDuringCloseIsIgnored)
{
    auto* const session = std::exchange(session_, nullptr);

    // hold the session thread, so that the change is queued behind the close
    auto gate = std::promise<void>{};
    session->run_in_session_thread([resume = gate.get_future().share()] { resume.wait(); });
    auto closer = std::thread{ [session] { tr_sessionClose(session, 1); } };
    std::this_thread::sleep_for(200ms); // let tr_sessionClose() queue its work
    tr_sessionSetBindInterface(session, TrBindInterfaceBlocked);
    gate.set_value();
    closer.join();
}

// Sockets use the setting stripped, so whitespace alone changes nothing,
// and restarting every torrent and socket over it would be wasted.
TEST_F(SessionTest, bindInterfaceWhitespaceIsNoChange)
{
    tr_sessionSetBindInterface(session_, TrBindInterfaceBlocked);
    EXPECT_TRUE(waitFor([this] { return tr_sessionGetBindInterface(session_) == TrBindInterfaceBlocked; }, 5s));

    auto const log = LogCapture{ TR_LOG_INFO };

    // the session logs the "blocked" policy each time the binding changes
    auto settings = tr_sessionGetSettings(session_);
    settings.insert_or_assign(TR_KEY_bind_interface, fmt::format(" {} ", TrBindInterfaceBlocked));
    tr_sessionSet(session_, settings);
    EXPECT_EQ(TrBindInterfaceBlocked, tr_sessionGetBindInterface(session_));
    for (auto const& msg : tr_logGetQueue()) {
        EXPECT_FALSE(msg.message.contains("binding is 'blocked'"sv)) << msg.message;
    }
}

// RPC and the seed limits stop a torrent on the next pulse. A rebind in between
// must not cancel that stop, nor let its "stopped" leave over the new binding.
TEST_F(SessionTest, rebindCompletesAPendingStop)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitForInSessionThread([tor] { return tor->activity() == TR_STATUS_SEED; }, 5000));

    blockingRunInSessionThread([this, tor] {
        tor->stop_soon();
        tr_sessionSetBindInterface(session_, TrBindInterfaceBlocked);
        EXPECT_FALSE(tor->is_running());
    });
}

// A rebind can come while the start of a torrent still looks for its files.
TEST_F(SessionTest, rebindKeepsTheFileSearchOfAPendingStart)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    for (tr_file_index_t i = 0U, n = tor->file_count(); i < n; ++i) {
        ASSERT_TRUE(tr_sys_path_remove(tr_torrentFindFile(tor, i)));
    }

    blockingRunInSessionThread([this, tor] {
        tr_torrentStartNow(tor);
        tr_sessionSetBindInterface(session_, TrBindInterfaceBlocked);
    });

    EXPECT_TRUE(
        waitFor([this, tor] { return blockingRunInSessionThread([tor] { return tor->error().is_local_error(); }); }, 5s));
    EXPECT_FALSE(blockingRunInSessionThread([tor] { return tor->is_running(); }));
}

// Every socket of the session fails for it, so only the session may warn.
TEST_F(SessionTest, missingInterfaceIsWarnedOnce)
{
#ifndef __APPLE__
    GTEST_SKIP() << "only macOS binds sockets to an interface by name";
#else
    static auto constexpr Missing = "tr-no-such-interface"sv;

    auto const log = LogCapture{ TR_LOG_WARN };

    tr_sessionSetBindInterface(session_, Missing);
    // the change ran once the session thread answers
    EXPECT_EQ(Missing, blockingRunInSessionThread([this] { return tr_sessionGetBindInterface(session_); }));

    EXPECT_EQ(1, std::ranges::count_if(tr_logGetQueue(), [](auto const& msg) {
                  return msg.level == TR_LOG_WARN && msg.message.find(Missing) != std::string::npos;
              }));
#endif
}

// A name that refuses every socket gets no DHT, and no complaint that the sockets failed.
TEST_F(SessionTest, refusingInterfaceStartsNoUdpService)
{
    tr_sessionSetDHTEnabled(session_, true);
    EXPECT_TRUE(waitFor([this] { return hasDht(); }, 5s));

    auto const log = LogCapture{ TR_LOG_ERROR };
    tr_sessionSetBindInterface(session_, "tr-no-such-if"sv);
    EXPECT_FALSE(hasDht());
    EXPECT_EQ(0, std::ranges::count_if(tr_logGetQueue(), [](auto const& msg) {
                  return msg.message.find("UDP sockets") != std::string::npos;
              }));
}

#ifdef __APPLE__
// gif0 has no address, so IPv4 LPD can't name one to send from.
TEST_F(SessionTest, lpdNamesItsFailureWithoutAnIpv4Address)
{
    if (tr_interface_binding::resolve("gif0").refuses_sockets()) {
        GTEST_SKIP() << "no gif0";
    }

    auto const log = LogCapture{ TR_LOG_WARN };
    tr_sessionSetLPDEnabled(session_, false);
    tr_sessionSetBindInterface(session_, "gif0"sv);
    blockingRunInSessionThread([] {});
    tr_logClearQueue();

    tr_sessionSetLPDEnabled(session_, true);
    blockingRunInSessionThread([] {});
    EXPECT_EQ(1, std::ranges::count_if(tr_logGetQueue(), [](auto const& msg) {
                  return msg.message.starts_with("Couldn't initialize IPv4 LPD") &&
                      msg.message.find(fmt::format("({})", EADDRNOTAVAIL)) != std::string::npos;
              }));
}
#endif

// A new UDP core binds the port the old one held, which macOS refuses while both are open.
TEST_F(SessionTest, udpCoreSurvivesABindInterfaceChange)
{
#ifndef __APPLE__
    GTEST_SKIP() << "only macOS binds sockets to an interface by name";
#else
    auto constexpr Loopback = "lo0"sv;

    if (!is_valid_socket(udpSocket4())) {
        GTEST_SKIP() << "the session has no IPv4 UDP socket to begin with";
    }

    tr_sessionSetBindInterface(session_, Loopback);
    EXPECT_TRUE(waitFor([this, Loopback] { return tr_sessionGetBindInterface(session_) == Loopback; }, 5s));

    EXPECT_TRUE(is_valid_socket(udpSocket4()));
#endif
}

// "blocked" refuses every fetch made after the swap, so a tracker hears
// "stopped" only if it went out on the binding the torrent started on.
// More tiers than one announcer upkeep sends prove none of them wait for it.
TEST_F(SessionTest, interfaceChangeSendsStoppedOnTheOldBinding)
{
    static auto constexpr NumTiers = 21U;

    auto tracker = LoopbackServer::create();
    if (!tracker) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    // The number of tiers that sent `event`, by announce path. A tier can be heard
    // twice: newer curl sends its IPv6 announce to an IPv4 literal over IPv4.
    auto const announces = AnnounceRecorder{ *tracker };
    auto const n_tiers = [&announces](std::string_view const event) {
        auto paths = std::set<std::string>{};
        for (auto const& uri : announces.uris()) {
            if (uri.contains(event)) {
                paths.insert(uri.substr(0, uri.find('?')));
            }
        }
        return std::size(paths);
    };

    auto trackers = std::string{};
    for (size_t i = 0U; i < NumTiers; ++i) {
        trackers += tracker->url(fmt::format("/{:d}/announce", i));
        trackers += "\n\n";
    }

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(tr_torrentSetTrackerList(tor, trackers));
    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitFor([&n_tiers] { return n_tiers("event=started"sv) == NumTiers; }, 10s)) << n_tiers("event=started"sv);

    // A tier still awaiting its "started" reply holds its "stopped" until the
    // reply arrives, which would be after the swap.
    auto const all_announced = [tor] {
        for (size_t i = 0U, n = tr_announcerTrackerCount(tor); i < n; ++i) {
            if (auto const view = tr_announcerTracker(tor, i);
                view.announceState == TR_TRACKER_ACTIVE || !view.lastAnnounceSucceeded) {
                return false;
            }
        }
        return true;
    };
    ASSERT_TRUE(waitFor([this, &all_announced] { return blockingRunInSessionThread(all_announced); }, 10s));

    tr_sessionSetBindInterface(session_, "blocked"sv);
    EXPECT_TRUE(waitFor([&n_tiers] { return n_tiers("event=stopped"sv) == NumTiers; }, 10s)) << n_tiers("event=stopped"sv);
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->is_running(); }));
}

// Its socket is on the binding that the change gives up.
TEST_F(SessionTest, interfaceChangeEndsRunningFetches)
{
    auto server = LoopbackServer::create();
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    // never replies
    auto const received = std::make_shared<std::atomic<bool>>(false);
    server->setHandler([received](evhttp_request* /*req*/) { *received = true; });

    auto const done = std::make_shared<std::atomic<bool>>(false);
    session_->fetch({ server->url("/"), [done](tr_web::FetchResponse const& /*response*/) { *done = true; }, nullptr });
    ASSERT_TRUE(waitFor([received] { return received->load(); }, 10s));

    tr_sessionSetBindInterface(session_, TrBindInterfaceBlocked);
    EXPECT_TRUE(waitFor([done] { return done->load(); }, 5s));
}

// An HTTP announce goes out over IPv4 and IPv6. The half that failed before the
// change must not hide that the change ended the other.
TEST_F(SessionTest, interfaceChangeCancelsAHalfFailedAnnounce)
{
    auto server = LoopbackServer::create(); // IPv4 only, and never replies
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    auto const received = std::make_shared<std::atomic<bool>>(false);
    server->setHandler([received](evhttp_request* /*req*/) { *received = true; });

    auto request = tr_announce_request{};
    request.event = TR_ANNOUNCE_EVENT_STARTED;
    request.announce_url = server->url("/announce");
    auto answer = std::make_shared<std::promise<tr_announce_response>>();
    auto future = answer->get_future();
    blockingRunInSessionThread([this, &request, answer] {
        tr_tracker_http_announce(session_, request, [answer](tr_announce_response const& response) {
            answer->set_value(response);
        });
    });
    ASSERT_TRUE(waitFor([received] { return received->load(); }, 10s));
    std::this_thread::sleep_for(200ms); // let the IPv6 half fail

    tr_sessionSetBindInterface(session_, TrBindInterfaceBlocked);
    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    EXPECT_TRUE(future.get().cancelled);
}

// The flushed "stopped" reports the session's traffic, so the "started" on the
// new binding begins a new count.
TEST_F(SessionTest, interfaceChangeRestartsTrafficCounts)
{
#ifndef __APPLE__
    GTEST_SKIP() << "only macOS binds sockets to an interface by name";
#else
    static auto constexpr Uploaded = uint32_t{ 12345U };

    auto tracker = LoopbackServer::create();
    if (!tracker) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    auto const announces = AnnounceRecorder{ *tracker };
    // the first "stopped", and the first "started" after it
    auto const restart_announces = [&announces] -> std::optional<std::pair<std::string, std::string>> {
        auto const uris = announces.uris();
        auto const stopped = std::ranges::find_if(uris, [](auto const& uri) { return uri.contains("event=stopped"sv); });
        auto const started = std::find_if(stopped, std::end(uris), [](auto const& uri) {
            return uri.contains("event=started"sv);
        });
        if (started == std::end(uris)) {
            return {};
        }
        return std::pair{ *stopped, *started };
    };

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_TRUE(tr_torrentSetTrackerList(tor, tracker->url("/announce")));
    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitFor([&announces] { return !std::empty(announces.uris()); }, 10s));
    blockingRunInSessionThread([tor] { tr_announcerAddBytes(tor, TR_ANN_UP, Uploaded); });

    // it would announce to other tests' sessions
    tr_sessionSetLPDEnabled(session_, false);
    tr_sessionSetBindInterface(session_, "lo0"sv);
    ASSERT_TRUE(waitFor([&restart_announces] { return restart_announces().has_value(); }, 10s));

    auto const [stopped, started] = *restart_announces();
    EXPECT_TRUE(stopped.contains(fmt::format("uploaded={:d}&", Uploaded))) << stopped;
    EXPECT_TRUE(started.contains("uploaded=0&"sv)) << started;
#endif
}

// A "blocked" binding refuses the DHT's sockets, but not the resolver its bootstrap uses.
TEST_F(SessionTest, hasNoDhtWhileBlocked)
{
    tr_sessionSetBindInterface(session_, "blocked"sv);
    blockingRunInSessionThread([] {}); // the next setter reads the settings on this thread
    tr_sessionSetDHTEnabled(session_, true);
    EXPECT_FALSE(hasDht());

    tr_sessionSetBindInterface(session_, ""sv);
    EXPECT_TRUE(waitFor([this] { return hasDht(); }, 5s));

    tr_sessionSetDHTEnabled(session_, false);
}

// A dial the binding refuses must not count against the peer,
// so a known peer is dialed as soon as the binding works again.
TEST_F(SessionTest, dialsKnownPeersRightAfterBlocked)
{
    // a peer that accepts connections but never answers a handshake
    struct Listener {
        Listener()
            : sock{ socket(AF_INET, SOCK_STREAM, 0) }
        {
        }

        Listener(Listener const&) = delete;
        Listener(Listener&&) = delete;
        Listener& operator=(Listener const&) = delete;
        Listener& operator=(Listener&&) = delete;

        ~Listener()
        {
            for (auto const s : { sock, peer }) {
                if (is_valid_socket(s)) {
                    tr_net_close_socket(s);
                }
            }
        }

        // true if a dial was waiting to be accepted
        [[nodiscard]] bool wasDialed()
        {
            auto const accepted = accept(sock, nullptr, nullptr);
            if (!is_valid_socket(accepted)) {
                return false;
            }
            if (is_valid_socket(peer)) {
                tr_net_close_socket(peer);
            }
            peer = accepted;
            return evutil_make_socket_nonblocking(peer) == 0;
        }

        // true if the session closed the connection that wasDialed() accepted
        [[nodiscard]] bool wasDropped() const
        {
            auto buf = std::array<char, 1024>{};
            auto n = recv(peer, std::data(buf), std::size(buf), 0);
            while (n > 0) { // skip its handshake
                n = recv(peer, std::data(buf), std::size(buf), 0);
            }
            return n == 0;
        }

        tr_socket_t const sock;
        tr_socket_t peer = TR_BAD_SOCKET;
    };

    auto listener = Listener{};
    auto sin = sockaddr_in{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto sinlen = socklen_t{ sizeof(sin) };
    if (!is_valid_socket(listener.sock) || bind(listener.sock, reinterpret_cast<sockaddr*>(&sin), sinlen) != 0 ||
        listen(listener.sock, 8) != 0 || getsockname(listener.sock, reinterpret_cast<sockaddr*>(&sin), &sinlen) != 0) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    ASSERT_EQ(0, evutil_make_socket_nonblocking(listener.sock));
    auto const peer = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr*>(&sin));
    ASSERT_TRUE(peer);

    // the listener answers TCP dials only
    tr_sessionSetUTPEnabled(session_, false);
    blockingRunInSessionThread([] {}); // the next setter reads the settings on this thread
    // a rebind announces over LPD at once, which other tests' sessions would hear
    tr_sessionSetLPDEnabled(session_, false);
    tr_sessionSetBindInterface(session_, "blocked"sv);
    blockingRunInSessionThread([] {}); // the settings above apply before zeroTorrentInit() reads them

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    tr_torrentStartNow(tor);
    // only a local source may name a loopback peer
    EXPECT_EQ(1U, blockingRunInSessionThread([tor, &peer] {
                  auto const pex = tr_pex{ *peer };
                  return tr_peerMgrAddPex(tor, TR_PEER_FROM_LPD, std::span{ &pex, 1U });
              }));

    // let several reconnect pulses go by with the peer as a candidate
    ASSERT_TRUE(blockingRunInSessionThread([tor] { return tor->is_running(); }));
    EXPECT_FALSE(waitFor([&listener] { return listener.wasDialed(); }, 3s));

    tr_sessionSetBindInterface(session_, ""sv);
    ASSERT_TRUE(waitFor([&listener] { return listener.wasDialed(); }, 5s));

    // the torrent runs on, but not over a connection of the old binding
    EXPECT_FALSE(listener.wasDropped());
    tr_sessionSetBindInterface(session_, "blocked"sv);
    EXPECT_TRUE(waitFor([&listener] { return listener.wasDropped(); }, 1s));
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->is_running(); }));
}

#if defined(__APPLE__) && defined(WITH_UTP)
// The socket is held to the interface, whatever route the table has for the peer. A Mac
// has a gif0, unused, with an MTU under Ethernet's.
TEST_F(SessionTest, utpProbesUpToTheBoundInterfaceMtu)
{
    if (!tr_net_dont_fragment_option(AF_INET) || tr_interface_binding::resolve("gif0").refuses_sockets()) {
        GTEST_SKIP() << "needs don't-fragment probes and a gif0";
    }

    tr_sessionSetBindInterface(session_, "gif0");

    auto const [ss, sslen] = tr_socket_address::to_sockaddr(*tr_address::from_string("203.0.113.1"sv), tr_port::from_host(9));
    auto const* const to = reinterpret_cast<sockaddr const*>(&ss);
    auto const ceiling = blockingRunInSessionThread([this, to, sslen] {
        auto* const sock = utp_create_socket(session_->utp_context);
        utp_connect(sock, to, sslen);
        auto const ret = utp_get_stats(sock)->mtu_ceiling;
        utp_close(sock);
        return ret;
    });
    EXPECT_EQ(1280U - 28U, ceiling); // less the IPv4 and UDP headers
}
#endif

} // namespace tr::test
