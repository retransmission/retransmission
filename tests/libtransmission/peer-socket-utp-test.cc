// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#ifdef WITH_UTP

#include <array>
#include <cerrno> // ENOBUFS
#include <cstddef> // size_t, std::byte
#include <cstdint> // SIZE_MAX, uint32_t
#include <deque>
#include <memory>
#include <optional>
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

#include "fake-timer.h"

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
        size_t n_writable = 0;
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
        utp_set_callback(sender_.ctx, UTP_ON_STATE_CHANGE, onStateChange);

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
                reinterpret_cast<byte const*>(std::data(packet)),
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

    // Writes until the receive window is full: utp_write() takes nothing more. A write is
    // taken whole or not at all, so the window can stop with up to a chunk free. Writing
    // more than twice the window risks filling libutp's outgoing packet buffer with unsent
    // packets, which blocks the socket for good.
    void fillReceiveWindow()
    {
        for (auto total = size_t{}; total < size_t{ 2U } * ReceiveWindow;) {
            auto const n = utp_write(sock_, std::data(chunk_), std::size(chunk_));
            ASSERT_GE(n, 0);
            if (n == 0) {
                ASSERT_GT(total, size_t{ ReceiveWindow } / 2U);
                return;
            }
            total += static_cast<size_t>(n);
            deliverAll();
        }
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

    static constexpr auto ReceiveWindow = 64 * 1024;

    Endpoint sender_;
    Endpoint receiver_;
    UTPSocket* sock_ = nullptr; // the sender's
    std::shared_ptr<tr_peer_socket_utp> accepted_; // the receiver's
    UTPSocket* accepted_sock_ = nullptr; // accepted_'s libutp socket
    FakeTimerMaker timer_maker_;
    std::array<std::byte, 1024> chunk_ = {};
    uint64_t now_msec_ = 1000;

private:
    static uint64 onSendto(utp_callback_arguments* const args)
    {
        auto const* const self = static_cast<Endpoint*>(utp_context_get_userdata(args->context));
        auto const* const bytes = reinterpret_cast<std::byte const*>(args->buf);
        self->peer->inbox.emplace_back(bytes, bytes + args->len);
        return 0;
    }

    static uint64 onGetMilliseconds(utp_callback_arguments* const args)
    {
        return static_cast<Endpoint*>(utp_context_get_userdata(args->context))->test->now_msec_;
    }

    static uint64 onGetMicroseconds(utp_callback_arguments* const args)
    {
        return onGetMilliseconds(args) * 1000U;
    }

    static uint64 onStateChange(utp_callback_arguments* const args)
    {
        // libutp's callback arguments are a union
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access)
        if (args->state == UTP_STATE_WRITABLE) {
            ++static_cast<Endpoint*>(utp_context_get_userdata(args->context))->n_writable;
        }
        return 0;
    }

    static uint64 onAccept(utp_callback_arguments* const args)
    {
        auto const* const self = static_cast<Endpoint*>(utp_context_get_userdata(args->context));
        auto* const test = self->test;
        test->accepted_sock_ = args->socket;
        test->accepted_ = tr_peer_socket_utp::create(self->peer->address, args->socket, test->timer_maker_);
        return 0;
    }
};

TEST_F(PeerSocketUtpTest, reportsConnectionProgress)
{
    tr_peer_socket_utp::init(sender_.ctx);
    auto outgoing = tr_peer_socket_utp::create(receiver_.address, sender_.ctx, timer_maker_, false);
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
// until its keepalive, 29 s later. The window update makes libutp tell the sender's
// application that the socket is writable again.
TEST_F(PeerSocketUtpTest, readingReopensFullReceiveWindow)
{
    ASSERT_NO_FATAL_FAILURE(connect());
    ASSERT_FALSE(accepted_->is_read_enabled());

    ASSERT_NO_FATAL_FAILURE(fillReceiveWindow());
    ASSERT_EQ(0, utp_write(sock_, std::data(chunk_), std::size(chunk_)));
    auto const n_writable = sender_.n_writable;
    auto const n_buffered = readAll();
    EXPECT_GT(n_buffered, size_t{ ReceiveWindow } / 2U);
    EXPECT_LE(n_buffered, size_t{ ReceiveWindow });

    deliverAll();
    EXPECT_GT(sender_.n_writable, n_writable);
    ASSERT_GT(utp_write(sock_, std::data(chunk_), std::size(chunk_)), 0);
    deliverAll();
    EXPECT_GT(readAll(), size_t{});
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
    ASSERT_NO_FATAL_FAILURE(fillReceiveWindow());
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
    ASSERT_NO_FATAL_FAILURE(fillReceiveWindow());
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
    ASSERT_NO_FATAL_FAILURE(fillReceiveWindow());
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
    ASSERT_NO_FATAL_FAILURE(fillReceiveWindow());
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
    ASSERT_NO_FATAL_FAILURE(fillReceiveWindow());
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
    auto const outgoing = tr_peer_socket_utp::create(receiver_.address, sender_.ctx, timer_maker_, false);
    ASSERT_NE(nullptr, outgoing);

    auto n_writes = 0;
    outgoing->set_write_cb([&] { ++n_writes; });
    ASSERT_FALSE(outgoing->is_write_enabled());

    deliverAll();
    EXPECT_NE(nullptr, accepted_);
    EXPECT_EQ(1, n_writes);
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

    // one packet: libutp sends at its IPv4 MTU floor, 576 bytes, until the MTU search confirms more
    static auto constexpr Payload = size_t{ 512U };
    ASSERT_EQ(static_cast<ssize_t>(Payload), utp_write(sock_, std::data(chunk_), Payload));
    ASSERT_FALSE(std::empty(receiver_.inbox));
    deliverBatch(receiver_);
    EXPECT_EQ(Payload, n_read);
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
    for (auto i = 0; i < 4; ++i) {
        ASSERT_GT(utp_write(first_sock, std::data(chunk_), std::size(chunk_)), 0);
    }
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

// A "port unreachable" in each family's numbers, as the host reads it from the socket.
struct IcmpFamily {
    char const* name;
    std::string_view sender;
    std::string_view receiver;
    std::string_view router;
    uint32 flags;
    uint8 type;
    uint8 code;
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
        uint32 const flags,
        std::optional<std::string_view> const offender)
    {
        sender_.address = { *tr_address::from_string(family.sender), tr_port::from_host(6881) };
        receiver_.address = { *tr_address::from_string(family.receiver), tr_port::from_host(6882) };
        receiver_.inbox.clear();

        auto errors = std::vector<int>{};
        auto const outgoing = tr_peer_socket_utp::create(receiver_.address, sender_.ctx, timer_maker_, holepunch);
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
            .buffer = reinterpret_cast<byte const*>(std::data(syn)),
            .len = std::size(syn),
            .to = reinterpret_cast<sockaddr const*>(&to),
            .tolen = tolen,
            .offender = offender ? reinterpret_cast<sockaddr const*>(&from) : nullptr,
            .offenderlen = offender ? fromlen : 0,
            .flags = flags | (offender ? uint32{ UTP_ICMP_OFFENDER } : 0U),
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

#endif // WITH_UTP
