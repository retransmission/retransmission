// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <ifaddrs.h>
#include <net/if.h> // IFF_LOOPBACK, IFF_POINTOPOINT, IFF_UP
#include <sys/socket.h>
#include <netinet/in.h> // IPPROTO_TCP
#include <netinet/tcp.h> // TCP_NODELAY
#endif

#include <event2/util.h>

#include <libtransmission/bandwidth.h>
#include <libtransmission/error.h>
#include <libtransmission/macros.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/peer-socket-tcp.h>
#include <libtransmission/session.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

class PeerSocketTcpTest : public SessionTest
{
protected:
    void SetUp() override
    {
        SessionTest::SetUp();

        endpoint_sock_ = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_TRUE(is_valid_socket(endpoint_sock_));
        ASSERT_EQ(0, evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(endpoint_sock_)));

        auto [addr, addrlen] = tr_socket_address::to_sockaddr(*tr_address::from_string("127.0.0.1"sv), {});
        ASSERT_EQ(0, bind(endpoint_sock_, reinterpret_cast<sockaddr const*>(&addr), addrlen));
        ASSERT_EQ(0, getsockname(endpoint_sock_, reinterpret_cast<sockaddr*>(&addr), &addrlen));
        auto const endpoint = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr));
        ASSERT_TRUE(endpoint);
        endpoint_ = *endpoint;
    }

    void TearDown() override
    {
        blockingRunInSessionThread([this] {
            peer_io_.reset();
            peer_socket_.reset();
        });
        if (is_valid_socket(remote_sock_)) {
            tr_net_close_socket(remote_sock_);
        }
        if (is_valid_socket(endpoint_sock_)) {
            tr_net_close_socket(endpoint_sock_);
        }

        SessionTest::TearDown();
    }

    [[nodiscard]] bool acceptPeer()
    {
        return waitFor(
            [this] {
                remote_sock_ = accept(endpoint_sock_, nullptr, nullptr);
                if (!is_valid_socket(remote_sock_)) {
                    return false;
                }
                EXPECT_EQ(0, evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(remote_sock_)));
                return true;
            },
            5000);
    }

    // writes all of payload through peer_socket_, retrying while the socket would block
    [[nodiscard]] bool writeAll(std::string_view const payload)
    {
        auto outbuf = tr_peer_socket::PeerBuffer{ payload };
        return waitForInSessionThread(
            [this, &outbuf] {
                auto error = tr_error{};
                auto const n_written = peer_socket_->try_write(std::span{ outbuf }, false, &error);
                outbuf.drain(n_written);
                EXPECT_TRUE(!error || error.is_transient()) << error;
                return n_written > 0 && outbuf.empty();
            },
            5000);
    }

    void sendFromRemote(std::string_view const msg) const
    {
        ASSERT_EQ(msg.size(), send(remote_sock_, msg.data(), TR_IF_WIN32(static_cast<int>(msg.size()), msg.size()), 0));
    }

    // Written by read callbacks. Members, not test locals, so they outlive peer_socket_.
    tr_peer_socket::PeerBuffer inbuf_;
    size_t n_read_callbacks_ = 0;

    tr_socket_t endpoint_sock_ = TR_BAD_SOCKET;
    tr_socket_t remote_sock_ = TR_BAD_SOCKET;
    tr_socket_address endpoint_;
    tr_bandwidth quota_;
    std::shared_ptr<tr_peerIo> peer_io_;
    std::shared_ptr<tr_peer_socket_tcp> peer_socket_;
    tr_error connect_error_;
    size_t error_count_ = 0;
};

} // namespace

TEST_F(PeerSocketTcpTest, pendingConnectionPreservesBuffersAndReportsFailure)
{
    auto const asynchronous = blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        if (!peer_socket_) {
            return false;
        }

        EXPECT_FALSE(peer_socket_->is_connected());
        peer_socket_->set_error_cb([this](tr_error const& error) {
            EXPECT_FALSE(peer_socket_->is_connected());
            peer_socket_.reset();
            connect_error_ = error;
            ++error_count_;
        });

        auto outbuf = tr_peer_socket::PeerBuffer{ "outgoing"sv };
        auto inbuf = tr_peer_socket::PeerBuffer{ "buffered input"sv };
        auto error = tr_error{};
        EXPECT_EQ(0U, peer_socket_->try_write(std::span{ outbuf }, false, &error));
        EXPECT_EQ(EWOULDBLOCK, error.code());
        EXPECT_TRUE(error.is_transient());
        EXPECT_EQ("outgoing"sv, outbuf.to_string_view());

        error = {};
        EXPECT_EQ(0U, peer_socket_->try_read(inbuf, 100, &error));
        EXPECT_EQ(EWOULDBLOCK, error.code());
        EXPECT_TRUE(error.is_transient());
        EXPECT_EQ("buffered input"sv, inbuf.to_string_view());

        EXPECT_EQ(0U, peer_socket_->try_write(std::span{ outbuf }, false, nullptr));
        EXPECT_EQ(0U, peer_socket_->try_read(inbuf, 100, nullptr));
        EXPECT_EQ("outgoing"sv, outbuf.to_string_view());
        EXPECT_EQ("buffered input"sv, inbuf.to_string_view());

        peer_socket_->set_read_enabled(true);
        peer_socket_->set_write_enabled(true);
        peer_socket_->set_read_enabled(false);
        peer_socket_->set_write_enabled(false);

        tr_net_close_socket(std::exchange(endpoint_sock_, TR_BAD_SOCKET));
        return true;
    });

    if (!asynchronous) {
        GTEST_SKIP() << "connect() rejected the non-listening port synchronously";
    }

    ASSERT_TRUE(waitForInSessionThread([this] { return error_count_ != 0; }, 15000));
    blockingRunInSessionThread([this] {
        EXPECT_EQ(1U, error_count_);
        EXPECT_EQ(ECONNREFUSED, connect_error_.code());
        EXPECT_EQ(tr_net_strerror(ECONNREFUSED), connect_error_.message());
        EXPECT_FALSE(peer_socket_);
    });
}

TEST_F(PeerSocketTcpTest, completesWithoutPayloadPollingAndAcceptedSocketIsReadyImmediately)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_socket_->set_read_enabled(false);
        peer_socket_->set_write_enabled(false);
    });
    ASSERT_TRUE(acceptPeer());
    ASSERT_TRUE(waitForInSessionThread([this] { return peer_socket_->is_connected(); }, 5000));

    static auto constexpr Outgoing = "outgoing"sv;
    static auto constexpr Incoming = "incoming"sv;
    ASSERT_TRUE(writeAll(Outgoing));

    auto peek = std::array<char, Outgoing.size()>{};
    ASSERT_TRUE(waitFor(
        [this, &peek] {
            return std::cmp_equal(
                recv(remote_sock_, peek.data(), TR_IF_WIN32(static_cast<int>(peek.size()), peek.size()), MSG_PEEK),
                peek.size());
        },
        5000));

    blockingRunInSessionThread([this] {
        auto const accepted = tr_peer_socket_tcp::create(*session_, endpoint_, std::exchange(remote_sock_, TR_BAD_SOCKET));
        EXPECT_TRUE(accepted->is_connected());
        auto inbuf = tr_peer_socket::PeerBuffer{};
        auto error = tr_error{};
        EXPECT_EQ(Outgoing.size(), accepted->try_read(inbuf, Outgoing.size(), &error));
        EXPECT_FALSE(error) << error;
        EXPECT_EQ(Outgoing, inbuf.to_string_view());

        EXPECT_EQ(Incoming.size(), accepted->try_write(std::as_bytes(std::span{ Incoming }), false, &error));
        EXPECT_FALSE(error) << error;
    });

    auto inbuf = tr_peer_socket::PeerBuffer{};
    ASSERT_TRUE(waitForInSessionThread(
        [this, &inbuf] {
            auto error = tr_error{};
            auto const n_read = peer_socket_->try_read(inbuf, Incoming.size() - inbuf.size(), &error);
            EXPECT_TRUE(!error || error.is_transient()) << error;
            return n_read > 0 && inbuf.size() == Incoming.size();
        },
        5000));
    EXPECT_EQ(Incoming, inbuf.to_string_view());
}

// The end of the output goes out at once, or a reply can end one round trip late. With more output
// queued, a segment that is not full may wait for it: under an upload limit that saves many packets.
TEST_F(PeerSocketTcpTest, lastSegmentWaitsOnlyIfMoreIsQueued)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
    });
    ASSERT_TRUE(acceptPeer());

    blockingRunInSessionThread([this] {
        auto const sock = std::exchange(remote_sock_, TR_BAD_SOCKET);
        auto const accepted = tr_peer_socket_tcp::create(*session_, endpoint_, sock);
        auto const is_nodelay = [sock] {
            auto val = int{};
            auto len = socklen_t{ sizeof(val) };
            EXPECT_EQ(0, getsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&val), &len));
            return val != 0;
        };

        static auto constexpr Payload = "payload"sv;
        for (auto const more_queued : { true, false, true, false }) {
            auto error = tr_error{};
            EXPECT_EQ(Payload.size(), accepted->try_write(std::as_bytes(std::span{ Payload }), more_queued, &error));
            EXPECT_FALSE(error) << error;
            EXPECT_EQ(!more_queued, is_nodelay());
        }
    });
}

TEST_F(PeerSocketTcpTest, reportsTransportStatsOnceConnected)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_socket_->set_read_enabled(false);
        peer_socket_->set_write_enabled(false);
        if (!peer_socket_->is_connected()) {
            EXPECT_FALSE(peer_socket_->transport_stats().max_payload_per_packet);
        }
    });
    ASSERT_TRUE(acceptPeer());
    ASSERT_TRUE(waitForInSessionThread([this] { return peer_socket_->is_connected(); }, 5000));

    // data the peer acknowledges, so the kernel has a round trip to measure
    static auto constexpr Outgoing = "outgoing"sv;
    ASSERT_TRUE(writeAll(Outgoing));

#if defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__)
    auto reports_stats = false;
    blockingRunInSessionThread([&] { reports_stats = peer_socket_->transport_stats().max_payload_per_packet.has_value(); });
    if (!reports_stats) {
        GTEST_SKIP() << "the kernel reports no TCP info";
    }
    ASSERT_TRUE(waitForInSessionThread([this] { return peer_socket_->transport_stats().rtt_usec.has_value(); }, 5000));
    blockingRunInSessionThread([this] {
        auto const stats = peer_socket_->transport_stats();
        EXPECT_LT(0U, stats.rtt_usec.value_or(0U));
        EXPECT_TRUE(stats.rtt_var_usec);
        EXPECT_LT(0U, stats.max_payload_per_packet.value_or(0U));
#ifdef __linux__
        EXPECT_LT(stats.max_payload_per_packet.value_or(0U), stats.path_mtu.value_or(0U));
#else
        EXPECT_FALSE(stats.path_mtu);
#endif
        EXPECT_LT(0U, stats.congestion_window.value_or(0U));
        EXPECT_EQ(0U, stats.retransmit_count.value_or(1U));
        // µTP only
        EXPECT_FALSE(stats.queue_delay_ours_usec);
        EXPECT_FALSE(stats.peer_window);
    });
#else
    blockingRunInSessionThread([this] { EXPECT_FALSE(peer_socket_->transport_stats().rtt_usec); });
#endif
}

TEST_F(PeerSocketTcpTest, readWaitsForLowWatermark)
{
#if !defined(__linux__) && !defined(__FreeBSD__) && !defined(__APPLE__)
    GTEST_SKIP() << "SO_RCVLOWAT is only known to hold back read events on Linux, FreeBSD and macOS";
#endif
    if (!tr_peer_socket_tcp::kernel_handles_read_low_watermark()) {
        GTEST_SKIP() << "This kernel stalls the sender while SO_RCVLOWAT is unmet, so the mark stays at 1";
    }
    ASSERT_EQ(0, listen(endpoint_sock_, 1));

    auto inbuf = tr_peer_socket::PeerBuffer{};
    auto n_callbacks = size_t{};
    blockingRunInSessionThread([this, &inbuf, &n_callbacks] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_socket_->set_read_cb([this, &inbuf, &n_callbacks] {
            ++n_callbacks;
            auto error = tr_error{};
            std::ignore = peer_socket_->try_read(inbuf, 100, &error);
        });
        peer_socket_->set_read_low_watermark(8U);
        peer_socket_->set_read_enabled(true);
    });
    ASSERT_TRUE(acceptPeer());

    auto const send_to_socket = [this](std::string_view const msg) {
        ASSERT_EQ(msg.size(), send(remote_sock_, msg.data(), TR_IF_WIN32(static_cast<int>(msg.size()), msg.size()), 0));
    };

    // Half of what the socket waits for doesn't wake it.
    send_to_socket("1234"sv);
    EXPECT_FALSE(waitForInSessionThread([&n_callbacks] { return n_callbacks != 0U; }, 200));

    // The rest does, and the read gets all of it.
    send_to_socket("5678"sv);
    ASSERT_TRUE(waitForInSessionThread([&inbuf] { return inbuf.to_string_view() == "12345678"sv; }, 5000));

    // Back at 1, any byte wakes it.
    blockingRunInSessionThread([this] {
        peer_socket_->set_read_low_watermark(1U);
        peer_socket_->set_read_enabled(true);
    });
    send_to_socket("9"sv);
    ASSERT_TRUE(waitForInSessionThread([&inbuf] { return inbuf.to_string_view() == "123456789"sv; }, 5000));
}

#ifndef _WIN32
TEST_F(PeerSocketTcpTest, readIgnoresLowWatermarkOnNetworkCard)
{
    // An IPv4 address of this host on an interface that is neither loopback nor point-to-point.
    auto card_address = std::optional<tr_address>{};
    struct ifaddrs* ifa = nullptr;
    ASSERT_EQ(0, getifaddrs(&ifa));
    for (auto const* cur = ifa; cur != nullptr && !card_address; cur = cur->ifa_next) {
        if (cur->ifa_addr != nullptr && cur->ifa_addr->sa_family == AF_INET && (cur->ifa_flags & IFF_UP) != 0U &&
            (cur->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) == 0U) {
            card_address = tr_socket_address::from_sockaddr(cur->ifa_addr)->address();
        }
    }
    freeifaddrs(ifa);
    if (!card_address) {
        GTEST_SKIP() << "no IPv4 address on a network card";
    }

    tr_net_close_socket(std::exchange(endpoint_sock_, socket(AF_INET, SOCK_STREAM, 0)));
    ASSERT_TRUE(is_valid_socket(endpoint_sock_));
    auto [addr, addrlen] = tr_socket_address::to_sockaddr(*card_address, {});
    ASSERT_EQ(0, bind(endpoint_sock_, reinterpret_cast<sockaddr const*>(&addr), addrlen));
    ASSERT_EQ(0, getsockname(endpoint_sock_, reinterpret_cast<sockaddr*>(&addr), &addrlen));
    endpoint_ = *tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr));
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    ASSERT_EQ(0, evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(endpoint_sock_)));

    auto inbuf = tr_peer_socket::PeerBuffer{};
    blockingRunInSessionThread([this, &inbuf] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_socket_->set_read_cb([this, &inbuf] {
            auto error = tr_error{};
            std::ignore = peer_socket_->try_read(inbuf, 100, &error);
        });
        peer_socket_->set_read_low_watermark(8U);
        peer_socket_->set_read_enabled(true);
    });
    ASSERT_TRUE(acceptPeer());

    // Half of the asked-for mark still wakes the reader.
    static auto constexpr Half = "1234"sv;
    ASSERT_EQ(Half.size(), send(remote_sock_, Half.data(), Half.size(), 0));
    EXPECT_TRUE(waitForInSessionThread([&inbuf] { return inbuf.to_string_view() == Half; }, 5000));
}
#endif

TEST_F(PeerSocketTcpTest, readPollingStaysOnUntilDisabled)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));

    // The read callback only reads; reads stay enabled until set_read_enabled(false).
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_socket_->set_read_cb([this] {
            ++n_read_callbacks_;
            auto error = tr_error{};
            std::ignore = peer_socket_->try_read(inbuf_, 100, &error);
        });
        peer_socket_->set_read_enabled(true);
    });
    ASSERT_TRUE(acceptPeer());

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("first"sv));
    ASSERT_TRUE(waitForInSessionThread([this] { return inbuf_.to_string_view() == "first"sv; }, 5000));

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("second"sv));
    ASSERT_TRUE(waitForInSessionThread([this] { return inbuf_.to_string_view() == "firstsecond"sv; }, 5000));

    auto n_callbacks_when_disabled = size_t{};
    blockingRunInSessionThread([this, &n_callbacks_when_disabled] {
        EXPECT_TRUE(peer_socket_->is_read_enabled());
        peer_socket_->set_read_enabled(false);
        n_callbacks_when_disabled = n_read_callbacks_;
    });

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("third"sv));
    EXPECT_FALSE(waitForInSessionThread(
        [this, n_callbacks_when_disabled] { return n_read_callbacks_ != n_callbacks_when_disabled; },
        200));
    blockingRunInSessionThread([this] { EXPECT_EQ("firstsecond"sv, inbuf_.to_string_view()); });

    // "third" was waiting in the socket all along: re-enabling delivers it.
    blockingRunInSessionThread([this] { peer_socket_->set_read_enabled(true); });
    EXPECT_TRUE(waitForInSessionThread([this] { return inbuf_.to_string_view() == "firstsecondthird"sv; }, 5000));
}

TEST_F(PeerSocketTcpTest, readPollingStopsWithoutReadCallback)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_socket_->set_read_enabled(true);
    });
    ASSERT_TRUE(acceptPeer());

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("unread"sv));
    EXPECT_TRUE(waitForInSessionThread([this] { return !peer_socket_->is_read_enabled(); }, 5000));
}

TEST_F(PeerSocketTcpTest, readPollingStopsWithoutPeerIo)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_io_ = tr_peerIo::new_incoming(session_, &quota_, peer_socket_);
        ASSERT_TRUE(peer_io_);
        peer_io_->set_enabled(tr_direction::Down, true);
        peer_io_.reset();
        EXPECT_TRUE(peer_socket_->is_read_enabled());
    });
    ASSERT_TRUE(acceptPeer());

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("unread"sv));
    EXPECT_TRUE(waitForInSessionThread([this] { return !peer_socket_->is_read_enabled(); }, 5000));
}

TEST_F(PeerSocketTcpTest, readPollingStopsOnSocketPeerIoReplaced)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 2));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_io_ = tr_peerIo::new_incoming(session_, &quota_, peer_socket_);
        ASSERT_TRUE(peer_io_);
        peer_io_->set_enabled(tr_direction::Down, true);
        peer_io_->set_socket(tr_peer_socket_tcp::create(*session_, endpoint_, false));
        EXPECT_TRUE(peer_socket_->is_read_enabled());
    });
    ASSERT_TRUE(acceptPeer());
    auto const first_remote = remote_sock_;
    ASSERT_TRUE(acceptPeer());

    // The accept order is not known, so send to both remotes.
    auto const second_remote = remote_sock_;
    ASSERT_NO_FATAL_FAILURE(sendFromRemote("unread"sv));
    remote_sock_ = first_remote;
    tr_net_close_socket(second_remote);
    ASSERT_NO_FATAL_FAILURE(sendFromRemote("unread"sv));
    EXPECT_TRUE(waitForInSessionThread([this] { return !peer_socket_->is_read_enabled(); }, 5000));
}

TEST_F(PeerSocketTcpTest, peerIoDestroysSocketItReplaces)
{
    using Self = std::remove_pointer_t<decltype(this)>;
    auto replaced = std::weak_ptr<tr_peer_socket>{};

    ASSERT_EQ(0, listen(endpoint_sock_, 2));
    blockingRunInSessionThread([this, &replaced] {
        auto socket = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(socket);
        replaced = socket;
        peer_io_ = tr_peerIo::new_incoming(session_, &quota_, std::move(socket));
        ASSERT_TRUE(peer_io_);
        // Replace the socket from inside a read, as a handshake redial does.
        peer_io_->set_callbacks(
            [](tr_peerIo* io, void* vself, size_t* /*piece*/) {
                auto const* const self = static_cast<Self*>(vself);
                io->set_socket(tr_peer_socket_tcp::create(*self->session_, self->endpoint_, false));
                return ReadState::Break;
            },
            nullptr,
            nullptr,
            this);
        peer_io_->set_enabled(tr_direction::Down, true);
    });
    ASSERT_TRUE(acceptPeer());

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("unread"sv));
    EXPECT_TRUE(waitForInSessionThread([&replaced] { return replaced.expired(); }, 5000));
}

TEST_F(PeerSocketTcpTest, peerIoStopsReadingWithoutDownloadQuota)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        quota_.set_limited(tr_direction::Down, true);
        quota_.set_desired_speed(tr_direction::Down, {});
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_io_ = tr_peerIo::new_incoming(session_, &quota_, peer_socket_);
        ASSERT_TRUE(peer_io_);
        peer_io_->bandwidth().honor_parent_limits(tr_direction::Down, true); // as for a peer that we ask for blocks
        EXPECT_FALSE(peer_io_->has_bandwidth_left(tr_direction::Down));
        peer_io_->set_enabled(tr_direction::Down, true);
    });
    ASSERT_TRUE(acceptPeer());

    ASSERT_NO_FATAL_FAILURE(sendFromRemote("unread"sv));
    EXPECT_TRUE(waitForInSessionThread([this] { return !peer_socket_->is_read_enabled(); }, 5000));
    blockingRunInSessionThread([this] { EXPECT_EQ(0U, peer_io_->read_buffer_size()); });
}

TEST_F(PeerSocketTcpTest, peerIoStopsReadingAtEof)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    blockingRunInSessionThread([this] {
        peer_socket_ = tr_peer_socket_tcp::create(*session_, endpoint_, false);
        ASSERT_TRUE(peer_socket_);
        peer_io_ = tr_peerIo::new_incoming(session_, &quota_, peer_socket_);
        ASSERT_TRUE(peer_io_);
        peer_io_->set_callbacks(
            nullptr,
            nullptr,
            [](tr_peerIo*, tr_error const& error, void* context) { *static_cast<tr_error*>(context) = error; },
            &connect_error_);
        peer_io_->set_enabled(tr_direction::Down, true);
    });
    ASSERT_TRUE(acceptPeer());

    tr_net_close_socket(std::exchange(remote_sock_, TR_BAD_SOCKET));
    EXPECT_TRUE(waitForInSessionThread([this] { return !peer_socket_->is_read_enabled(); }, 5000));
    blockingRunInSessionThread([this] { EXPECT_TRUE(connect_error_); });
}

TEST_F(PeerSocketTcpTest, completesWithExhaustedUploadQuota)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    static auto constexpr Outgoing = "outgoing"sv;
    static auto constexpr Incoming = "incoming"sv;
    blockingRunInSessionThread([this] {
        quota_.set_limited(tr_direction::Up, true);
        quota_.set_desired_speed(tr_direction::Up, {});
        peer_io_ = tr_peerIo::new_outgoing(session_, &quota_, endpoint_, {}, false, false);
        ASSERT_TRUE(peer_io_);
        peer_io_->set_callbacks(
            nullptr,
            nullptr,
            [](tr_peerIo*, tr_error const& error, void* context) { *static_cast<tr_error*>(context) = error; },
            &connect_error_);
        peer_io_->write_bytes(Outgoing.data(), Outgoing.size(), false);
        EXPECT_EQ(0U, peer_io_->flush(tr_direction::Up, Outgoing.size()));
        EXPECT_FALSE(peer_io_->has_bandwidth_left(tr_direction::Up));
        peer_io_->set_enabled(tr_direction::Down, true);
    });
    ASSERT_TRUE(acceptPeer());
    ASSERT_NO_FATAL_FAILURE(sendFromRemote(Incoming));
    ASSERT_TRUE(
        waitForInSessionThread([this] { return connect_error_ || peer_io_->read_buffer_size() == Incoming.size(); }, 5000));
    blockingRunInSessionThread([this] {
        EXPECT_FALSE(connect_error_) << connect_error_;
        EXPECT_TRUE(peer_io_->read_buffer_starts_with(Incoming));
        EXPECT_FALSE(peer_io_->has_bandwidth_left(tr_direction::Up));
    });
}

TEST_F(PeerSocketTcpTest, retriesBufferedWritesAfterConnecting)
{
    ASSERT_EQ(0, listen(endpoint_sock_, 1));
    static auto constexpr Outgoing = "outgoing"sv;
    blockingRunInSessionThread([this] {
        peer_io_ = tr_peerIo::new_outgoing(session_, &quota_, endpoint_, {}, false, false);
        ASSERT_TRUE(peer_io_);
        peer_io_->write_bytes(Outgoing.data(), Outgoing.size(), false);
        peer_io_->flush(tr_direction::Up, Outgoing.size());
    });
    ASSERT_TRUE(acceptPeer());

    auto peek = std::array<char, Outgoing.size()>{};
    ASSERT_TRUE(waitFor(
        [this, &peek] {
            return std::cmp_equal(
                recv(remote_sock_, peek.data(), TR_IF_WIN32(static_cast<int>(peek.size()), peek.size()), MSG_PEEK),
                peek.size());
        },
        5000));
    EXPECT_EQ(Outgoing, (std::string_view{ peek.data(), peek.size() }));
}

} // namespace tr::test
