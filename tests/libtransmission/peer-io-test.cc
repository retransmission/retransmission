// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#ifdef WITH_UTP

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <event2/util.h>

#include <libtransmission/bandwidth.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/session.h>
#include <libtransmission/variant.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

class PeerIoTest : public SessionTest
{
protected:
    void TearDown() override
    {
        blockingRunInSessionThread([this] { peer_io_.reset(); });
        for (auto const sock : socks_) {
            tr_net_close_socket(sock);
        }

        SessionTest::TearDown();
    }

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

    std::vector<tr_socket_t> socks_;
    std::optional<tr_socket_address> endpoint_;
    tr_bandwidth quota_;
    std::shared_ptr<tr_peerIo> peer_io_;
};

} // namespace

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

} // namespace tr::test

#endif // WITH_UTP
