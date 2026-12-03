// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <event2/util.h>

#include <libtransmission/bandwidth.h>
#include <libtransmission/macros.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/peer-socket.h>
#include <libtransmission/session.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{

TEST(BandwidthClampTest, followsTheLimitsAChildHonors)
{
    auto session = tr_bandwidth{};
    auto torrent = tr_bandwidth{ &session };
    auto peer = tr_bandwidth{ &torrent };

    EXPECT_FALSE(peer.is_clamped(tr_direction::Down));

    session.set_limited(tr_direction::Down, true);
    EXPECT_TRUE(peer.is_clamped(tr_direction::Down));
    EXPECT_FALSE(peer.is_clamped(tr_direction::Up));

    torrent.honor_parent_limits(tr_direction::Down, false);
    EXPECT_FALSE(peer.is_clamped(tr_direction::Down));
    EXPECT_TRUE(session.is_clamped(tr_direction::Down));

    torrent.set_limited(tr_direction::Down, true);
    EXPECT_TRUE(peer.is_clamped(tr_direction::Down));
}

namespace
{

// A µTP socket that takes every write it is given.
// Like a libutp socket that no write has found full, it never reports itself writable,
// so enabling writes sends nothing.
class UtpSocket final : public tr_peer_socket
{
public:
    UtpSocket()
        : tr_peer_socket{ { *tr_address::from_string("127.0.0.1"sv), tr_port::from_host(51413U) } }
    {
    }

    void set_read_enabled(bool /*enabled*/) override
    {
    }

    void set_write_enabled(bool /*enabled*/) override
    {
    }

    [[nodiscard]] bool is_read_enabled() const override
    {
        return false;
    }

    [[nodiscard]] bool is_write_enabled() const override
    {
        return false;
    }

    [[nodiscard]] constexpr bool is_connected() const noexcept override
    {
        return true;
    }

    [[nodiscard]] constexpr tr_transport_protocol type() const noexcept override
    {
        return tr_transport_protocol::UTP;
    }

protected:
    size_t try_read_impl(InBuf& /*buf*/, size_t /*n_bytes*/, tr_error* /*error*/) override
    {
        return {};
    }

    size_t try_write_impl(OutBuf& buf, size_t const n_bytes, tr_error* /*error*/) override
    {
        auto const n_written = std::min(n_bytes, std::size(buf));
        buf.drain(n_written);
        return n_written;
    }
};

class BandwidthPulseTest : public SessionTest
{
protected:
    void TearDown() override
    {
        blockingRunInSessionThread([this] { peer_io_.reset(); });
        for (auto const sock : { remote_sock_, endpoint_sock_ }) {
            if (is_valid_socket(sock)) {
                tr_net_close_socket(sock);
            }
        }

        SessionTest::TearDown();
    }

    // Connects `peer_io_` over loopback TCP to `remote_sock_`.
    void connectTcp()
    {
        endpoint_sock_ = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_TRUE(is_valid_socket(endpoint_sock_));
        ASSERT_EQ(0, evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(endpoint_sock_)));

        auto [addr, addrlen] = tr_socket_address::to_sockaddr(*tr_address::from_string("127.0.0.1"sv), {});
        ASSERT_EQ(0, bind(endpoint_sock_, reinterpret_cast<sockaddr const*>(&addr), addrlen));
        ASSERT_EQ(0, getsockname(endpoint_sock_, reinterpret_cast<sockaddr*>(&addr), &addrlen));
        ASSERT_EQ(0, listen(endpoint_sock_, 1));
        auto const endpoint = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr));
        ASSERT_TRUE(endpoint);

        blockingRunInSessionThread([this, endpoint = *endpoint] {
            peer_io_ = tr_peerIo::new_outgoing(session_, &quota_, endpoint, {}, false, false);
            ASSERT_TRUE(peer_io_);
            countWrites();
        });

        ASSERT_TRUE(waitFor(
            [this] {
                remote_sock_ = accept(endpoint_sock_, nullptr, nullptr);
                return is_valid_socket(remote_sock_);
            },
            5000));
        ASSERT_EQ(0, evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(remote_sock_)));
        ASSERT_TRUE(waitForInSessionThread([this] { return peer_io_->is_connected(); }, 5000));
    }

    void connectUtp()
    {
        blockingRunInSessionThread([this] {
            peer_io_ = tr_peerIo::new_incoming(session_, &quota_, std::make_shared<UtpSocket>());
            countWrites();
        });
    }

    // Queues piece data that only a bandwidth pulse or socket readiness sends, then pulses.
    // Returns the bytes the pulse itself sent.
    [[nodiscard]] size_t pulseWithQueuedPieceData()
    {
        return blockingRunInSessionThread([this] {
            peer_io_->write_bytes(std::data(Payload), std::size(Payload), true, tr_peerIo::Flush::WithNext);
            quota_.allocate(500U);
            return n_written_;
        });
    }

    static constexpr auto Payload = "piece data"sv;

    tr_socket_t endpoint_sock_ = TR_BAD_SOCKET;
    tr_socket_t remote_sock_ = TR_BAD_SOCKET;
    tr_bandwidth quota_;
    std::shared_ptr<tr_peerIo> peer_io_;
    size_t n_written_ = 0U;

private:
    void countWrites()
    {
        peer_io_->set_callbacks(
            nullptr,
            [](tr_peerIo* /*io*/, size_t bytes_written, bool /*was_piece_data*/, void* user_data) {
                *static_cast<size_t*>(user_data) += bytes_written;
            },
            nullptr,
            &n_written_);
    }
};

} // namespace

TEST_F(BandwidthPulseTest, sharesALimitOnThePulse)
{
    ASSERT_NO_FATAL_FAILURE(connectTcp());
    quota_.set_limited(tr_direction::Up, true);
    quota_.set_desired_speed(tr_direction::Up, tr::Values::Speed{ 1U, tr::Values::Speed::Units::MByps });

    EXPECT_EQ(std::size(Payload), pulseWithQueuedPieceData());
}

TEST_F(BandwidthPulseTest, leavesUnlimitedIoToTheSocket)
{
    ASSERT_NO_FATAL_FAILURE(connectTcp());
    EXPECT_EQ(0U, pulseWithQueuedPieceData());

    ASSERT_TRUE(waitForInSessionThread([this] { return n_written_ == std::size(Payload); }, 5000));
    auto received = std::array<char, Payload.size()>{};
    EXPECT_TRUE(waitFor(
        [this, &received] {
            return std::cmp_equal(
                recv(remote_sock_, received.data(), TR_IF_WIN32(static_cast<int>(received.size()), received.size()), MSG_PEEK),
                received.size());
        },
        5000));
    EXPECT_EQ(Payload, (std::string_view{ received.data(), received.size() }));
}

TEST_F(BandwidthPulseTest, writesUnlimitedUtpOnThePulse)
{
    connectUtp();

    EXPECT_EQ(std::size(Payload), pulseWithQueuedPieceData());
}

} // namespace tr::test
