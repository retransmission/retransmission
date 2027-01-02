// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#ifdef WITH_UTP

#include <algorithm>
#include <array>
#include <cerrno> // ENOBUFS
#include <cstddef> // size_t, std::byte
#include <cstdint> // SIZE_MAX, uint32_t
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libutp/utp.h>

#include <libtransmission/error.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-socket-utp.h>
#include <libtransmission/peer-socket.h>
#include <libtransmission/tr-utp.h>

#include "fake-timer.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

// Two libutp contexts joined by an in-memory network: the sender is a bare libutp socket,
// the receiver a tr_peer_socket_utp. Nothing runs unless the test calls it, and libutp's
// clock moves only when the test advances it.
class PeerSocketUtpTest : public ::testing::Test
{
protected:
    struct Endpoint {
        utp_context* ctx = nullptr;
        tr_socket_address address;
        Endpoint* peer = nullptr;
        PeerSocketUtpTest* test = nullptr;
        std::deque<std::vector<std::byte>> inbox;
        size_t n_received = 0;
        uint32_t max_window = 0; // the largest wnd_size this endpoint advertised
        uint32_t window = 0; // the wnd_size this endpoint advertised last
        size_t largest_sent = 0; // bytes of UDP payload
        size_t n_dropped = 0; // datagrams too large for path_mtu
    };

    void SetUp() override
    {
        sender_.address = { *tr_address::from_string("10.0.0.1"sv), tr_port::from_host(6881) };
        receiver_.address = { *tr_address::from_string("10.0.0.2"sv), tr_port::from_host(6882) };
        sender_.peer = &receiver_;
        receiver_.peer = &sender_;

        for (auto* const endpoint : { &sender_, &receiver_ }) {
            endpoint->test = this;
            endpoint->ctx = utp_init(2);
            utp_context_set_userdata(endpoint->ctx, endpoint);
            utp_set_callback(endpoint->ctx, UTP_SENDTO, onSendto);
            utp_set_callback(endpoint->ctx, UTP_GET_MILLISECONDS, onGetMilliseconds);
            utp_set_callback(endpoint->ctx, UTP_GET_MICROSECONDS, onGetMicroseconds);
        }

        tr_peer_socket_utp::init(receiver_.ctx);
        utp_context_set_option(receiver_.ctx, UTP_RCVBUF, ReceiveWindow);
        utp_set_callback(receiver_.ctx, UTP_ON_ACCEPT, onAccept);
    }

    void TearDown() override
    {
        accepted_.reset();
        if (sock_ != nullptr) {
            utp_close(sock_);
        }
        utp_destroy(sender_.ctx);
        utp_destroy(receiver_.ctx);
    }

    // Delivers packets until none are in flight, 1 ms per hop so that libutp measures a
    // delay and grows its congestion window. Like tr_utp_issue_deferred_acks(), each
    // endpoint reads the batch into the peer IOs and then issues its deferred ACKs, after
    // a batch of incoming packets and at no other time.
    void deliverAll()
    {
        while (!std::empty(sender_.inbox) || !std::empty(receiver_.inbox)) {
            for (auto* const endpoint : { &sender_, &receiver_ }) {
                if (!std::empty(endpoint->inbox)) {
                    deliverBatch(*endpoint);
                }
            }
        }
    }

    // Delivers the packets waiting for `endpoint` as one batch.
    void deliverBatch(Endpoint& endpoint)
    {
        ++now_msec_;
        auto const [from, fromlen] = endpoint.peer->address.to_sockaddr();
        for (auto batch = std::exchange(endpoint.inbox, {}); auto const& packet : batch) {
            ++endpoint.n_received;
            utp_process_udp(
                endpoint.ctx,
                reinterpret_cast<uint8_t const*>(std::data(packet)),
                std::size(packet),
                reinterpret_cast<sockaddr const*>(&from),
                fromlen);
        }
        tr_peer_socket_utp::read_received();
        utp_issue_deferred_acks(endpoint.ctx);
    }

    // The receive window a uTP packet advertises: wnd_size, bytes 12-15 of the header (BEP 29).
    [[nodiscard]] static uint32_t advertisedWindow(std::vector<std::byte> const& packet)
    {
        auto window = uint32_t{};
        for (auto i = 12U; i < 16U; ++i) {
            window = (window << 8U) | std::to_integer<uint32_t>(packet.at(i));
        }
        return window;
    }

    void connect()
    {
        sock_ = utp_create_socket(sender_.ctx);
        auto const [to, tolen] = receiver_.address.to_sockaddr();
        ASSERT_EQ(0, utp_connect(sock_, reinterpret_cast<sockaddr const*>(&to), tolen));
        deliverAll();
        ASSERT_NE(nullptr, accepted_);
    }

    // Writes until the receive window has no room for another packet and data waits behind it.
    void fillTheWindow()
    {
        for (;;) {
            // libutp holds a write that fits a window smaller than a packet, but refuses one that
            // doesn't, so write no more than the window.
            auto const size = std::min(std::size(chunk_), size_t{ receiver_.window });
            auto const n = utp_write(sock_, std::data(chunk_), size);
            ASSERT_GE(n, 0);
            if (n == 0) {
                break;
            }
            deliverAll();
        }
        // utp_write() also takes nothing from a socket that cannot send at all
        ASSERT_LT(receiver_.window, sender_.largest_sent);
    }

    // Reads everything the receiver holds, as a peer IO does when its reads are enabled.
    size_t readAll()
    {
        auto n_read = size_t{};
        accepted_->set_read_cb([&] {
            auto inbuf = tr_peer_socket::PeerBuffer{};
            auto error = tr_error{};
            n_read = accepted_->try_read(inbuf, SIZE_MAX, &error);
        });
        accepted_->set_read_enabled(true);
        timer_maker_.timers().front()->fire();
        return n_read;
    }

    // Gives the path an IP MTU: larger datagrams are dropped, as on a route that refuses to fragment.
    // The sender's libutp asks tr_utp_udp_mtu() for the largest size to probe, as the session's does, and
    // learns the route's MTU as a session would from the kernel.
    void setPathMtu(size_t const mtu)
    {
        path_mtu_ = mtu;
        utp_set_callback(sender_.ctx, UTP_GET_UDP_MTU, onGetUdpMtu);
    }

    static constexpr auto ReceiveWindow = 64 * 1024;
    static constexpr auto Ipv4UdpHeaders = size_t{ 28 };

    int receive_window_cap_ = ReceiveWindow; // the receive window accepted_ is created with

    Endpoint sender_;
    Endpoint receiver_;
    UTPSocket* sock_ = nullptr; // the sender's
    std::shared_ptr<tr_peer_socket_utp> accepted_; // the receiver's
    UTPSocket* accepted_sock_ = nullptr; // accepted_'s libutp socket
    FakeTimerMaker timer_maker_;
    std::array<std::byte, 1024> chunk_ = {};
    uint64_t now_msec_ = 1000;
    std::optional<size_t> path_mtu_;

private:
    static uint64_t onSendto(utp_callback_arguments* const args)
    {
        auto* const self = static_cast<Endpoint*>(utp_context_get_userdata(args->context));
        self->largest_sent = std::max(self->largest_sent, args->len);
        if (auto const& mtu = self->test->path_mtu_; mtu && args->len + Ipv4UdpHeaders > *mtu) {
            ++self->n_dropped;
            return 0;
        }
        auto const* const bytes = reinterpret_cast<std::byte const*>(args->buf);
        self->peer->inbox.emplace_back(bytes, bytes + args->len);

        // BEP 29 header: wnd_size is the big-endian uint32 at offset 12
        if (static auto constexpr WndSizeOffset = 12U; args->len >= WndSizeOffset + 4U) {
            auto window = uint32_t{};
            for (auto i = 0U; i < 4U; ++i) {
                window = (window << 8U) | args->buf[WndSizeOffset + i];
            }
            self->max_window = std::max(self->max_window, window);
            self->window = window;
        }
        return 0;
    }

    static uint64_t onGetUdpMtu(utp_callback_arguments* const args)
    {
        auto const* const self = static_cast<Endpoint*>(utp_context_get_userdata(args->context));
        return tr_utp_udp_mtu(AF_INET, *self->test->path_mtu_);
    }

    static uint64_t onGetMilliseconds(utp_callback_arguments* const args)
    {
        return static_cast<Endpoint*>(utp_context_get_userdata(args->context))->test->now_msec_;
    }

    static uint64_t onGetMicroseconds(utp_callback_arguments* const args)
    {
        return onGetMilliseconds(args) * 1000U;
    }

    static uint64_t onAccept(utp_callback_arguments* const args)
    {
        auto const* const self = static_cast<Endpoint*>(utp_context_get_userdata(args->context));
        auto* const test = self->test;
        test->accepted_sock_ = args->socket;
        test->accepted_ = tr_peer_socket_utp::create(
            self->peer->address,
            args->socket,
            test->timer_maker_,
            test->receive_window_cap_);
        return 0;
    }
};

TEST_F(PeerSocketUtpTest, reportsConnectionProgress)
{
    tr_peer_socket_utp::init(sender_.ctx);
    auto outgoing = tr_peer_socket_utp::create(receiver_.address, sender_.ctx, timer_maker_, ReceiveWindow, false);
    ASSERT_TRUE(outgoing);
    EXPECT_FALSE(outgoing->is_connected());

    deliverAll();
    ASSERT_TRUE(accepted_);
    EXPECT_TRUE(outgoing->is_connected());
    EXPECT_TRUE(accepted_->is_connected());
}

TEST_F(PeerSocketUtpTest, reportsQueuingDelaysOnceConnected)
{
    connect();
    ASSERT_GT(utp_write(sock_, std::data(chunk_), std::size(chunk_)), 0);
    deliverAll();

    auto const stats = accepted_->transport_stats();
    EXPECT_TRUE(stats.queue_delay_ours_usec);
    EXPECT_TRUE(stats.queue_delay_theirs_usec);
    // libutp has no accessor for these
    EXPECT_FALSE(stats.rtt_usec);
    EXPECT_FALSE(stats.congestion_window);
    EXPECT_FALSE(stats.peer_window);
}

// A peer IO that stops reading (before its first bandwidth allocation, under a download
// limit, or with a full buffer) lets the receive window fill. Reading again must tell the
// sender the window reopened, because a blocked sender sends nothing to prompt an ACK
// until its keepalive, 29 s later. The sender then sends its queued data on its next
// timeout check, which libutp runs every 500 ms.
TEST_F(PeerSocketUtpTest, readingReopensFullReceiveWindow)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_FALSE(accepted_->is_read_enabled());

    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    auto const n_buffered = readAll();
    EXPECT_GT(n_buffered, size_t{ ReceiveWindow } / 2U);
    EXPECT_LE(n_buffered, size_t{ ReceiveWindow });
    EXPECT_FALSE(std::empty(sender_.inbox)); // the window update goes out at once

    deliverAll();
    now_msec_ += 500U;
    utp_check_timeouts(sender_.ctx);
    deliverAll();
    EXPECT_GT(readAll(), size_t{});
}

// The receive window fits what the UDP socket can queue, but data already read from the
// socket doesn't count against that: with reads stopped, UTP_RCVBUF still fills.
TEST_F(PeerSocketUtpTest, receiveWindowCapLeavesBufferedDataOut)
{
    static auto constexpr Cap = ReceiveWindow / 4;
    receive_window_cap_ = Cap;
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    EXPECT_EQ(uint32_t{ Cap }, receiver_.max_window);
    auto const n_buffered = readAll();
    EXPECT_GT(n_buffered, size_t{ ReceiveWindow } / 2U);
    EXPECT_LE(n_buffered, size_t{ ReceiveWindow });
}

// While the window has room for a packet, the sender keeps sending, so the window update
// from a read waits for the ACK of the sender's next batch instead of costing its own packet.
TEST_F(PeerSocketUtpTest, readingWithRoomLeftSendsNoExtraAck)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    auto const n_written = utp_write(sock_, std::data(chunk_), std::size(chunk_));
    ASSERT_GT(n_written, 0);
    deliverAll();

    EXPECT_EQ(static_cast<size_t>(n_written), readAll());
    EXPECT_TRUE(std::empty(sender_.inbox));
}

// A peer IO without bandwidth reads nothing. The socket must then wait for the peer IO
// to enable reads again, even with more buffered than the window, not retry at once.
TEST_F(PeerSocketUtpTest, fullBufferWaitsForReadsEnabled)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    utp_setsockopt(accepted_sock_, UTP_RCVBUF, ReceiveWindow / 2);

    auto n_reads = 0;
    accepted_->set_read_cb([&] { ++n_reads; });
    auto n_errors = 0;
    accepted_->set_error_cb([&](tr_error const& /*error*/) { ++n_errors; });
    accepted_->set_read_enabled(true);
    auto const* const read_timer = timer_maker_.timers().front();
    auto const n_starts = read_timer->startCount();
    read_timer->fire();

    EXPECT_EQ(1, n_reads);
    EXPECT_EQ(0, n_errors);
    EXPECT_EQ(n_starts, read_timer->startCount()); // not rescheduled
}

// A peer that ignores the receive window cannot grow the buffer without bound.
TEST_F(PeerSocketUtpTest, overrunWindowClosesConnection)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    utp_setsockopt(accepted_sock_, UTP_RCVBUF, ReceiveWindow / 4);

    auto n_reads = 0;
    accepted_->set_read_cb([&] { ++n_reads; });
    auto error_code = 0;
    accepted_->set_error_cb([&](tr_error const& error) { error_code = error.code(); });
    accepted_->set_read_enabled(true);
    timer_maker_.timers().front()->fire();

    EXPECT_EQ(0, n_reads);
    EXPECT_EQ(ENOBUFS, error_code);
}

// Enabling reads again after the report does not report the overrun again.
TEST_F(PeerSocketUtpTest, overrunIsReportedOnce)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    utp_setsockopt(accepted_sock_, UTP_RCVBUF, ReceiveWindow / 4);

    auto n_reads = 0;
    accepted_->set_read_cb([&] { ++n_reads; });
    auto n_errors = 0;
    accepted_->set_error_cb([&](tr_error const& /*error*/) { ++n_errors; });
    accepted_->set_read_enabled(true);
    auto const* const read_timer = timer_maker_.timers().front();
    read_timer->fire();
    ASSERT_EQ(1, n_errors);

    auto const n_starts = read_timer->startCount();
    accepted_->set_read_enabled(true);
    EXPECT_EQ(n_starts, read_timer->startCount()); // the timer that reports it is not armed again
    EXPECT_EQ(0, n_reads);
}

// Data that reaches the socket in later UDP batches does not report the overrun again.
TEST_F(PeerSocketUtpTest, overrunIsNotReportedAgainByLaterBatches)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    utp_setsockopt(accepted_sock_, UTP_RCVBUF, ReceiveWindow / 4);

    auto n_errors = 0;
    accepted_->set_error_cb([&](tr_error const& /*error*/) { ++n_errors; });
    accepted_->set_read_enabled(true);
    timer_maker_.timers().front()->fire();
    ASSERT_EQ(1, n_errors);

    // open the window again and send more, as a peer that ignores the window would
    accepted_->set_read_enabled(true);
    utp_setsockopt(accepted_sock_, UTP_RCVBUF, 8 * ReceiveWindow);
    utp_read_drained(accepted_sock_);
    utp_issue_deferred_acks(receiver_.ctx);
    auto const n_received = receiver_.n_received;
    deliverAll();
    ASSERT_GT(utp_write(sock_, std::data(chunk_), std::size(chunk_)), 0);
    deliverAll();
    ASSERT_GT(receiver_.n_received, n_received);
    EXPECT_EQ(1, n_errors);
}

// The overrun is reported even when the peer IO stops reading before the report goes out.
TEST_F(PeerSocketUtpTest, overrunIsReportedAfterReadsStop)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_NO_FATAL_FAILURE(fillTheWindow());
    utp_setsockopt(accepted_sock_, UTP_RCVBUF, ReceiveWindow / 4);

    auto error_code = 0;
    accepted_->set_error_cb([&](tr_error const& error) { error_code = error.code(); });
    accepted_->set_read_enabled(true);
    accepted_->set_read_enabled(false);
    auto const* const read_timer = timer_maker_.timers().front();
    ASSERT_TRUE(read_timer->isRunning());
    read_timer->fire();

    EXPECT_EQ(ENOBUFS, error_code);
}

// A peer IO queues its first message (the handshake) while the connection is still
// being set up, and does not enable writes for a short one. It must go out when the
// connection comes up, not on the next bandwidth pulse.
TEST_F(PeerSocketUtpTest, connectingWritesQueuedData)
{
    tr_peer_socket_utp::init(sender_.ctx);
    auto const outgoing = tr_peer_socket_utp::create(receiver_.address, sender_.ctx, timer_maker_, ReceiveWindow, false);
    ASSERT_NE(nullptr, outgoing);

    auto n_writes = 0;
    outgoing->set_write_cb([&] { ++n_writes; });
    ASSERT_FALSE(outgoing->is_write_enabled());

    deliverAll();
    EXPECT_NE(nullptr, accepted_);
    EXPECT_EQ(1, n_writes);
}

// The end of the output goes out at once, or a reply ends one round trip late. With more output
// queued, a packet that is not full waits for it while earlier packets are unacked.
TEST_F(PeerSocketUtpTest, lastPacketWaitsOnlyIfMoreIsQueued)
{
    tr_peer_socket_utp::init(sender_.ctx);
    auto const outgoing = tr_peer_socket_utp::create(receiver_.address, sender_.ctx, timer_maker_, ReceiveWindow, false);
    ASSERT_NE(nullptr, outgoing);
    deliverAll();

    auto error = tr_error{};
    auto const write = [&](size_t const n_bytes, bool const more_queued) {
        return outgoing->try_write(std::span{ chunk_ }.first(n_bytes), more_queued, &error);
    };

    // grow the congestion window past the packets below
    for (auto i = 0; i < 16; ++i) {
        ASSERT_EQ(std::size(chunk_), write(std::size(chunk_), false));
        deliverAll();
    }

    static auto constexpr Small = size_t{ 100U };
    for (auto const more_queued : { true, false, true }) {
        ASSERT_EQ(Small, write(Small, more_queued)); // nothing is in flight, so it goes out either way
        ASSERT_EQ(1U, std::size(receiver_.inbox));
        ASSERT_EQ(Small, write(Small, more_queued));
        EXPECT_EQ(more_queued ? 1U : 2U, std::size(receiver_.inbox)) << more_queued;
        deliverAll();
    }
    EXPECT_FALSE(error) << error;
}

// A batch of received data reaches the peer IO before the batch's ACKs go out, so the
// ACKs advertise the window after the read rather than the window minus the batch.
TEST_F(PeerSocketUtpTest, receivedDataIsReadBeforeAcking)
{
    ASSERT_NO_FATAL_FAILURE(connect());

    auto n_read = size_t{};
    accepted_->set_read_cb([&] {
        auto inbuf = tr_peer_socket::PeerBuffer{};
        auto error = tr_error{};
        n_read += accepted_->try_read(inbuf, SIZE_MAX, &error);
        accepted_->set_read_enabled(true); // as tr_peerIo does while it has bandwidth
    });
    accepted_->set_read_enabled(true);

    // one packet, even at libutp's smallest packet size: the rest of a longer write waits for an ACK
    static auto constexpr OnePacket = size_t{ 512U };
    auto const n_written = utp_write(sock_, std::data(chunk_), OnePacket);
    ASSERT_GT(n_written, 0);
    ASSERT_FALSE(std::empty(receiver_.inbox));
    deliverBatch(receiver_);
    EXPECT_EQ(static_cast<size_t>(n_written), n_read);
    EXPECT_FALSE(timer_maker_.timers().front()->isRunning());

    // one ACK pass for the batch, and it advertises the window the read reopened
    ASSERT_EQ(1U, std::size(sender_.inbox));
    EXPECT_EQ(uint32_t{ ReceiveWindow }, advertisedWindow(sender_.inbox.front()));
    deliverAll();
}

// A read with less than a packet of window left flushes deferred ACKs, except during the
// batch's read pass: there the flush would send the ACKs of sockets not read yet, with
// their window from before their read.
TEST_F(PeerSocketUtpTest, batchReadLeavesOtherSocketsAcksToThePass)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    auto* const first_sock = std::exchange(sock_, nullptr);
    auto const first = std::exchange(accepted_, {});
    ASSERT_NO_FATAL_FAILURE(connect());
    auto const second = accepted_;

    // fill the first socket's window to 8 KiB, less than a packet
    for (auto total = size_t{}; total < size_t{ ReceiveWindow } - (size_t{ 8U } * 1024U);) {
        auto const n = utp_write(first_sock, std::data(chunk_), std::size(chunk_));
        ASSERT_GT(n, 0);
        total += static_cast<size_t>(n);
        deliverAll();
    }

    for (auto const& socket : { first, second }) {
        socket->set_read_cb([s = socket.get()] {
            auto inbuf = tr_peer_socket::PeerBuffer{};
            auto error = tr_error{};
            EXPECT_GT(s->try_read(inbuf, SIZE_MAX, &error), size_t{});
        });
        socket->set_read_enabled(true);
    }

    // one batch: the first socket's data, read first, then the second's
    ASSERT_GT(utp_write(first_sock, std::data(chunk_), std::size(chunk_)), 0);
    ASSERT_GT(utp_write(sock_, std::data(chunk_), std::size(chunk_)), 0);
    deliverBatch(receiver_);

    // one ACK each, both with the window after the read
    ASSERT_EQ(2U, std::size(sender_.inbox));
    for (auto const& packet : sender_.inbox) {
        EXPECT_EQ(uint32_t{ ReceiveWindow }, advertisedWindow(packet));
    }
    deliverAll();
    utp_close(first_sock);
}

// A tunnel such as WireGuard (MTU 1420) is narrower than libutp's first MTU probe by default (1402 bytes of
// UDP payload, 1430 on the wire), so that probe would be lost. Sized from the route, the first probe fits.
TEST_F(PeerSocketUtpTest, datagramsFitTheRouteMtu)
{
    static auto constexpr RouteMtu = size_t{ 1420 };
    setPathMtu(RouteMtu);
    ASSERT_NO_FATAL_FAILURE(connect());

    // Writes larger than a packet, so that libutp sends full ones.
    static auto constexpr Size = size_t{ ReceiveWindow / 2 };
    auto data = std::vector<std::byte>(Size);
    for (auto total = size_t{}; total < Size;) {
        auto const n = utp_write(sock_, std::data(data) + total, std::min(size_t{ 16U } * 1024U, Size - total));
        ASSERT_GT(n, 0);
        total += static_cast<size_t>(n);
        deliverAll();
    }

    EXPECT_EQ(0U, sender_.n_dropped);
    EXPECT_EQ(RouteMtu - Ipv4UdpHeaders, sender_.largest_sent);
    EXPECT_EQ(Size, readAll());
}

// Sets up the platform's sockets (Winsock) for the route lookups.
using UtpUdpMtuTest = TransmissionTest;

TEST_F(UtpUdpMtuTest, fitsTheRoute)
{
    // less IP and UDP headers
    EXPECT_EQ(1472U, tr_utp_udp_mtu(AF_INET, 1500U));
    EXPECT_EQ(1392U, tr_utp_udp_mtu(AF_INET, 1420U));
    EXPECT_EQ(1452U, tr_utp_udp_mtu(AF_INET6, 1500U));
    EXPECT_EQ(1232U, tr_utp_udp_mtu(AF_INET6, 1280U));

    // capped at Ethernet's
    EXPECT_EQ(1472U, tr_utp_udp_mtu(AF_INET, 65536U));
    EXPECT_EQ(1452U, tr_utp_udp_mtu(AF_INET6, 65536U));

    // narrower than the 576-byte packets an IPv4 connection starts with
    EXPECT_EQ(548U, tr_utp_udp_mtu(AF_INET, 576U));
    EXPECT_EQ(40U, tr_utp_udp_mtu(AF_INET, 68U));
}

TEST_F(UtpUdpMtuTest, routeMtuOfLoopback)
{
    // from an unbound address, as with the default bind-address settings
    auto const route_mtu = [](std::string_view const to) {
        auto const to_addr = *tr_address::from_string(to);
        auto const [ss, sslen] = tr_socket_address::to_sockaddr(to_addr, tr_port::from_host(9));
        auto const [from, fromlen] = tr_socket_address::to_sockaddr(tr_address::any(to_addr.type), tr_port{});
        return tr_utp_route_mtu(
            reinterpret_cast<sockaddr const*>(&ss),
            sslen,
            reinterpret_cast<sockaddr const*>(&from),
            fromlen);
    };

    // the systems tr_utp_route_mtu() has a lookup for
#if defined(IP_MTU) && defined(IPV6_MTU)
    auto const mtu = route_mtu("127.0.0.1");
    ASSERT_TRUE(mtu.has_value());
    // loopback is at least as wide as the IPv6 minimum
    EXPECT_GE(*mtu, 1280U);
    // unknown if the host has no IPv6
    EXPECT_GE(route_mtu("::1").value_or(1280U), 1280U);
#else
    GTEST_SKIP() << "no route MTU lookup on this system";
#endif
}

// A "port unreachable" in each family's numbers, as the host reads it from the socket.
struct IcmpFamily {
    char const* name;
    std::string_view sender;
    std::string_view receiver;
    std::string_view router;
    uint32_t flags;
    uint8_t type;
    uint8_t code;
};

// ICMP 3/3 and ICMPv6 1/4 are "port unreachable".
auto constexpr IcmpFamilies = std::array{
    IcmpFamily{ .name = "IPv4",
                .sender = "10.0.0.1"sv,
                .receiver = "10.0.0.2"sv,
                .router = "10.0.0.254"sv,
                .flags = 0U,
                .type = 3U,
                .code = 3U },
    IcmpFamily{ .name = "IPv6",
                .sender = "fd00::1"sv,
                .receiver = "fd00::2"sv,
                .router = "fd00::fe"sv,
                .flags = UTP_ICMP_V6,
                .type = 1U,
                .code = 4U },
};

class PeerSocketUtpIcmpTest : public PeerSocketUtpTest
{
protected:
    // Starts a connect from the sender in `family`'s addresses and reports "port unreachable" on
    // its SYN, from `offender` if it is set. Returns the errors the connect got.
    std::vector<int> reportPortUnreachableOnSyn(
        IcmpFamily const& family,
        bool const holepunch,
        uint32_t const flags,
        std::optional<std::string_view> const offender)
    {
        sender_.address = { *tr_address::from_string(family.sender), tr_port::from_host(6881) };
        receiver_.address = { *tr_address::from_string(family.receiver), tr_port::from_host(6882) };
        receiver_.inbox.clear();

        auto errors = std::vector<int>{};
        auto const outgoing = tr_peer_socket_utp::create(
            receiver_.address,
            sender_.ctx,
            timer_maker_,
            ReceiveWindow,
            holepunch);
        EXPECT_NE(nullptr, outgoing);
        if (outgoing == nullptr) {
            return errors;
        }
        outgoing->set_error_cb([&errors](tr_error const& error) { errors.push_back(error.code()); });

        EXPECT_EQ(1U, std::size(receiver_.inbox));
        if (std::empty(receiver_.inbox)) {
            return errors;
        }
        auto const& syn = receiver_.inbox.front();
        auto const [to, tolen] = receiver_.address.to_sockaddr();
        // An ICMP sender has no port, as SO_EE_OFFENDER gives it.
        auto const [from, fromlen] = tr_socket_address{
            *tr_address::from_string(offender.value_or(family.router)),
            tr_port{}
        }.to_sockaddr();
        auto const report = utp_icmp_report{
            .buffer = reinterpret_cast<uint8_t const*>(std::data(syn)),
            .len = std::size(syn),
            .to = reinterpret_cast<sockaddr const*>(&to),
            .tolen = tolen,
            .offender = offender ? reinterpret_cast<sockaddr const*>(&from) : nullptr,
            .offenderlen = offender ? fromlen : 0,
            .flags = flags,
            .type = family.type,
            .code = family.code,
            .next_hop_mtu = 0,
        };
        EXPECT_EQ(1, utp_process_icmp(sender_.ctx, &report));
        return errors;
    }
};

// A BEP 55 hole-punch connect may reach the peer's NAT before the peer opens it, and the NAT
// may answer "port unreachable". The connect then keeps trying; a normal connect fails at once.
TEST_F(PeerSocketUtpIcmpTest, holepunchConnectTakesPortUnreachableAsSoft)
{
    tr_peer_socket_utp::init(sender_.ctx);
    for (auto const& family : IcmpFamilies) {
        for (auto const holepunch : { true, false }) {
            SCOPED_TRACE(fmt::format("{} {}", family.name, holepunch ? "hole punch" : "normal"));
            EXPECT_EQ(
                holepunch ? std::vector<int>{} : std::vector<int>{ ECONNREFUSED },
                reportPortUnreachableOnSyn(family, holepunch, family.flags, std::nullopt));
        }
    }
}

// Only the peer, or the NAT in front of it, can say that its port is closed: a report from
// another sender does not end the connect. Type and code are ICMPv6 numbers only with
// UTP_ICMP_V6; read as ICMPv4, ICMPv6's "port unreachable" (1/4) means nothing.
TEST_F(PeerSocketUtpIcmpTest, portUnreachableNeedsPeerAndFamily)
{
    tr_peer_socket_utp::init(sender_.ctx);
    for (auto const& family : IcmpFamilies) {
        SCOPED_TRACE(family.name);
        EXPECT_EQ(std::vector<int>{ ECONNREFUSED }, reportPortUnreachableOnSyn(family, false, family.flags, family.receiver));
        EXPECT_EQ(std::vector<int>{}, reportPortUnreachableOnSyn(family, false, family.flags, family.router));
    }
    auto const& ipv6 = IcmpFamilies[1];
    EXPECT_EQ(std::vector<int>{}, reportPortUnreachableOnSyn(ipv6, false, 0U, std::nullopt));
}

} // namespace

} // namespace tr::test

// A whole window may arrive at once, so the receive window must fit the UDP socket's
// receive buffer: what it holds of payload, at most libutp's 1 MiB.
TEST(PeerSocketUtpWindowTest, fitsTheUdpSocketBuffer)
{
    static auto constexpr FullWindow = 1024 * 1024;

    EXPECT_EQ(FullWindow, tr_peer_socket_utp::socket_window(0));
    EXPECT_EQ(FullWindow, tr_peer_socket_utp::socket_window(-1));
    EXPECT_EQ(1, tr_peer_socket_utp::socket_window(1));
#ifdef __linux__
    // getsockopt() reports twice the payload. net.core.rmem_max = 4194304: the 4 MiB request
    EXPECT_EQ(FullWindow, tr_peer_socket_utp::socket_window(8 * 1024 * 1024));
    // the common net.core.rmem_max = 212992
    EXPECT_EQ(212992, tr_peer_socket_utp::socket_window(2 * 212992));
#else
    // getsockopt() reports the payload; a quarter stays free for DHT and tracker datagrams,
    // e.g. of FreeBSD's default 42080-byte receive buffer
    EXPECT_EQ(FullWindow, tr_peer_socket_utp::socket_window(4 * 1024 * 1024));
    EXPECT_EQ(31560, tr_peer_socket_utp::socket_window(42080));
#endif
}

#endif // WITH_UTP
