// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef WITH_UTP
#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <event2/util.h>
#endif

#include <libtransmission/bandwidth.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/error.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/peer-mse.h>
#include <libtransmission/peer-socket.h>
#include <libtransmission/session.h>
#include <libtransmission/variant.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

// Accepts up to `budget` bytes, then fails with `budget_error` (default EWOULDBLOCK).
class BudgetSocket final : public tr_peer_socket
{
public:
    BudgetSocket()
        : tr_peer_socket{ tr_socket_address{ *tr_address::from_string("127.0.0.1"sv), {} } }
    {
    }

    constexpr void set_read_enabled(bool /*enabled*/) noexcept override
    {
    }

    constexpr void set_write_enabled(bool const enabled) noexcept override
    {
        write_enabled_ = enabled;
    }

    [[nodiscard]] constexpr bool is_read_enabled() const noexcept override
    {
        return false;
    }

    [[nodiscard]] constexpr bool is_write_enabled() const noexcept override
    {
        return write_enabled_;
    }

    [[nodiscard]] constexpr bool is_connected() const noexcept override
    {
        return true;
    }

    [[nodiscard]] constexpr tr_transport_protocol type() const noexcept override
    {
        return tr_transport_protocol::TCP;
    }

    size_t budget = SIZE_MAX;
    int budget_error = EWOULDBLOCK;
    std::string output;
    std::vector<std::pair<size_t /*n_bytes*/, bool /*more_queued*/>> writes;

protected:
    [[nodiscard]] size_t try_read_impl(InBuf& /*buf*/, size_t /*max*/, tr_error* const error) override
    {
        if (error != nullptr) {
            *error = tr_net_error(EWOULDBLOCK);
        }
        return {};
    }

    [[nodiscard]] size_t try_write_impl(std::span<std::byte const> const buf, bool const more_queued, tr_error* const error)
        override
    {
        writes.emplace_back(std::size(buf), more_queued);

        auto const n = std::min(std::size(buf), budget);
        if (n == 0U) {
            if (error != nullptr) {
                *error = tr_net_error(budget_error);
            }
            return {};
        }

        output.append(reinterpret_cast<char const*>(std::data(buf)), n);
        budget -= n;
        return n;
    }

private:
    bool write_enabled_ = false;
};

class PeerIoTest : public SessionTest
{
protected:
    void TearDown() override
    {
        blockingRunInSessionThread([this] {
            if (peer_io_) {
                peer_io_->clear_callbacks();
                peer_io_.reset();
            }
        });
#ifdef WITH_UTP
        for (auto const sock : socks_) {
            tr_net_close_socket(sock);
        }
#endif

        SessionTest::TearDown();
    }

#ifdef WITH_UTP
    // Binds a listening TCP socket and a UDP socket to one loopback port, and sets endpoint_ to it.
    // A port bind() picks for one protocol can be taken or reserved for the other (Windows: WSAEACCES).
    // Windows reserves ports in ranges and can hand out ports in sequence.
    // Alternating which protocol picks the port gets each retry out of such a range.
    // Every socket stays open until TearDown(), so neither protocol picks a port twice.
    void bindEndpoints()
    {
        static auto constexpr MaxSockets = size_t{ 32U };

        for (auto tcp_picks = true;; tcp_picks = !tcp_picks) {
            auto const tcp_sock = socket(AF_INET, SOCK_STREAM, 0);
            ASSERT_TRUE(is_valid_socket(tcp_sock)) << tr_net_error(sockerrno);
            socks_.push_back(tcp_sock);
            auto const udp_sock = socket(AF_INET, SOCK_DGRAM, 0);
            ASSERT_TRUE(is_valid_socket(udp_sock)) << tr_net_error(sockerrno);
            socks_.push_back(udp_sock);
            auto const picker = tcp_picks ? tcp_sock : udp_sock;
            auto const follower = tcp_picks ? udp_sock : tcp_sock;

            auto [addr, addrlen] = tr_socket_address::to_sockaddr(*tr_address::from_string("127.0.0.1"sv), {});
            ASSERT_EQ(0, bind(picker, reinterpret_cast<sockaddr const*>(&addr), addrlen)) << tr_net_error(sockerrno);
            ASSERT_EQ(0, getsockname(picker, reinterpret_cast<sockaddr*>(&addr), &addrlen)) << tr_net_error(sockerrno);
            if (bind(follower, reinterpret_cast<sockaddr const*>(&addr), addrlen) == 0) {
                endpoint_ = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr));
                ASSERT_TRUE(endpoint_);
                ASSERT_EQ(0, evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(tcp_sock))) << tr_net_error(sockerrno);
                ASSERT_EQ(0, listen(tcp_sock, 8)) << tr_net_error(sockerrno);
                return;
            }
            ASSERT_LT(std::size(socks_), MaxSockets) << tr_net_error(sockerrno);
        }
    }
#endif

    [[nodiscard]] std::shared_ptr<BudgetSocket> makeBudgetPeerIo()
    {
        auto socket = std::make_shared<BudgetSocket>();
        peer_io_ = tr_peerIo::new_incoming(session_, &quota_, socket);
        EXPECT_TRUE(peer_io_);
        return socket;
    }

    // Writes 18000 bytes and flushes 10000 of them so 8000 bytes remain wrapped across the end of
    // the inline capacity (6400 bytes at the end, 1600 at the front). Returns all 18000 bytes.
    [[nodiscard]] std::string writeWrappedOutput()
    {
        auto stream = std::string(18000U, '\0');
        for (size_t i = 0; i < std::size(stream); ++i) {
            stream[i] = static_cast<char>('a' + (i % 23U));
        }
        peer_io_->write_bytes(std::data(stream), 12000U, false, tr_peerIo::Flush::WithNext);
        EXPECT_EQ(10000U, peer_io_->flush(tr_direction::Up, 10000U));
        peer_io_->write_bytes(std::data(stream) + 12000U, 6000U, false, tr_peerIo::Flush::WithNext);
        return stream;
    }

    [[nodiscard]] std::pair<std::shared_ptr<BudgetSocket>, std::string> startWithWrappedOutput()
    {
        auto socket = makeBudgetPeerIo();
        auto stream = writeWrappedOutput();
        return { std::move(socket), std::move(stream) };
    }

    void recordCallbacks(bool const drop_io_on_write = false) noexcept
    {
        n_did_write_ = 0U;
        last_error_ = {};
        drop_io_on_write_ = drop_io_on_write;
        peer_io_->set_callbacks(
            nullptr,
            [](tr_peerIo* /*io*/, size_t const n_bytes, bool /*was_piece_data*/, void* const vself) noexcept {
                auto* const self = static_cast<PeerIoTest*>(vself);
                self->n_did_write_ += n_bytes;
                if (self->drop_io_on_write_) {
                    self->peer_io_.reset();
                }
            },
            [](tr_peerIo* /*io*/, tr_error const& err, void* const vself) {
                static_cast<PeerIoTest*>(vself)->last_error_ = err;
            },
            this);
    }

#ifdef WITH_UTP
    std::vector<tr_socket_t> socks_;
    std::optional<tr_socket_address> endpoint_;
#endif
    tr_bandwidth quota_;
    std::shared_ptr<tr_peerIo> peer_io_;
    size_t n_did_write_ = 0U;
    tr_error last_error_;
    bool drop_io_on_write_ = false;
};

} // namespace

TEST_F(PeerIoTest, oneFlushWritesFromBothWrappedPieces)
{
    blockingRunInSessionThread([this] {
        auto const [socket, stream] = startWithWrappedOutput();

        // 6400 bytes are in the first piece and 1600 in the second
        EXPECT_EQ(7000U, peer_io_->flush(tr_direction::Up, 7000U));
        EXPECT_TRUE(socket->is_write_enabled());

        EXPECT_EQ(1000U, peer_io_->flush(tr_direction::Up, SIZE_MAX));
        EXPECT_FALSE(socket->is_write_enabled());
        EXPECT_EQ(stream, socket->output);
    });
}

// A socket holds a last packet that is not full while more output is queued to fill it.
TEST_F(PeerIoTest, writesSayWhetherMoreIsQueued)
{
    using Writes = decltype(BudgetSocket::writes);

    blockingRunInSessionThread([this] {
        auto const [socket, stream] = startWithWrappedOutput();

        // cut short, as by a speed limit
        socket->writes.clear();
        EXPECT_EQ(400U, peer_io_->flush(tr_direction::Up, 400U));
        EXPECT_EQ((Writes{ { 400U, true } }), socket->writes);

        // the rest, in two pieces
        socket->writes.clear();
        EXPECT_EQ(7600U, peer_io_->flush(tr_direction::Up, SIZE_MAX));
        EXPECT_EQ((Writes{ { 6000U, true }, { 1600U, false } }), socket->writes);
    });
}

TEST_F(PeerIoTest, bytesSentBeforeAWouldBlockAreCounted)
{
    blockingRunInSessionThread([this] {
        auto const [socket, stream] = startWithWrappedOutput();
        recordCallbacks();

        // socket accepts the first piece (6400 B), then returns EWOULDBLOCK on the second
        socket->budget = 6400U;
        EXPECT_EQ(6400U, peer_io_->flush(tr_direction::Up, SIZE_MAX));
        EXPECT_EQ(6400U, n_did_write_);
        EXPECT_TRUE(socket->is_write_enabled());

        socket->budget = SIZE_MAX;
        EXPECT_EQ(1600U, peer_io_->flush(tr_direction::Up, SIZE_MAX));
        EXPECT_EQ(8000U, n_did_write_);
        EXPECT_FALSE(socket->is_write_enabled());
        EXPECT_EQ(stream, socket->output);
    });
}

TEST_F(PeerIoTest, fatalErrorOnSecondPieceCountsFirstAndKeepsIoAlive)
{
    blockingRunInSessionThread([this] {
        auto const [socket, stream] = startWithWrappedOutput();
        // Drop the owner's last shared_ptr in did_write_ before try_write() delivers the second piece's error.
        recordCallbacks(true);

        socket->budget = 6400U;
        socket->budget_error = ECONNRESET;
        EXPECT_EQ(6400U, peer_io_->flush(tr_direction::Up, SIZE_MAX));
        EXPECT_EQ(6400U, n_did_write_);
        EXPECT_FALSE(socket->is_write_enabled());
        EXPECT_EQ(ECONNRESET, last_error_.code());
        EXPECT_FALSE(peer_io_);
    });
}

TEST_F(PeerIoTest, writeBufferSpaceCountsWrappedBytes)
{
    blockingRunInSessionThread([this] {
        auto const socket = makeBudgetPeerIo();
        ASSERT_TRUE(peer_io_);

        auto constexpr Now = uint64_t{ 1000U };
        auto const empty_space = peer_io_->get_write_buffer_space(Now);
        ASSERT_GT(empty_space, 12000U);

        (void)writeWrappedOutput();
        EXPECT_EQ(empty_space - 8000U, peer_io_->get_write_buffer_space(Now));
    });
}

TEST_F(PeerIoTest, encryptedWriteAcrossRingWrapMatchesContiguousCiphertext)
{
    blockingRunInSessionThread([this] {
        auto const socket = makeBudgetPeerIo();
        ASSERT_TRUE(peer_io_);

        using tr_message_stream_encryption::DH;
        auto dh_local = DH{ DH::private_key_bigend_t{ std::byte{ 1 } } };
        auto peer_dh = DH{ DH::private_key_bigend_t{ std::byte{ 2 } } };
        dh_local.setPeerPublicKey(peer_dh.publicKey());
        auto const info_hash = tr_sha1::digest("outbuf-ring-encrypt-test"sv);

        peer_io_->encrypt_init(false, dh_local, info_hash);

        // wraps across the 16400-byte inline boundary, invoking Filter::encrypt on both spans
        auto const stream = writeWrappedOutput();
        EXPECT_EQ(8000U, peer_io_->flush(tr_direction::Up, SIZE_MAX));

        auto expected = stream;
        auto reference_filter = tr_message_stream_encryption::Filter{};
        reference_filter.encrypt_init(false, dh_local, info_hash);
        reference_filter.encrypt(std::data(stream), std::size(stream), std::data(expected));
        EXPECT_EQ(expected, socket->output);
    });
}

#ifdef WITH_UTP
TEST_F(PeerIoTest, reconnectsInPreferredTransportOrder)
{
    ASSERT_NO_FATAL_FAILURE(bindEndpoints());

    blockingRunInSessionThread([this, endpoint = *endpoint_] {
        for (
            auto const transports : {
                std::array{ tr_transport_protocol::UTP, tr_transport_protocol::TCP },
                std::array{ tr_transport_protocol::TCP, tr_transport_protocol::UTP },
            }) {
            SCOPED_TRACE(std::string{ tr_transport_protocol_to_sv(transports.front()) });
            auto settings = tr_variant::Vector{};
            for (auto const protocol : transports) {
                settings.emplace_back(protocol == tr_transport_protocol::UTP ? "utp"sv : "tcp"sv);
            }
            ASSERT_TRUE(session_->load_preferred_transports(tr_variant{ std::move(settings) }));

            peer_io_ = tr_peerIo::new_outgoing(session_, &quota_, endpoint, {}, false, true);
            ASSERT_TRUE(peer_io_);
            EXPECT_EQ(transports[0], peer_io_->transport_protocol());
            ASSERT_TRUE(peer_io_->reconnect(true));
            EXPECT_EQ(transports[0], peer_io_->transport_protocol());
            ASSERT_TRUE(peer_io_->reconnect(false));
            EXPECT_EQ(transports[1], peer_io_->transport_protocol());
            EXPECT_FALSE(peer_io_->reconnect(false));

            peer_io_ = tr_peerIo::new_outgoing(session_, &quota_, endpoint, {}, false, false);
            ASSERT_TRUE(peer_io_);
            EXPECT_EQ(tr_transport_protocol::TCP, peer_io_->transport_protocol());
            ASSERT_TRUE(peer_io_->reconnect(true));
            EXPECT_EQ(tr_transport_protocol::TCP, peer_io_->transport_protocol());
            EXPECT_FALSE(peer_io_->reconnect(false));
            peer_io_.reset();
        }
    });
}
#endif // WITH_UTP

} // namespace tr::test
