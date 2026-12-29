// This file Copyright © Juliusz Chroboczek.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

#ifdef __linux__
#include <netinet/in.h> // IP_MTU
#include <sys/socket.h>
#endif

#include <fmt/format.h> // fmt::ptr

#ifdef WITH_UTP
#include <libutp/utp.h>
#endif

#include "libtransmission/crypto-utils.h" // tr_rand_int()
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-socket-utp.h"
#include "libtransmission/session.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-utp.h"

using namespace std::literals;

uint16_t tr_utp_udp_mtu(int const family, std::optional<size_t> const route_mtu) noexcept
{
    // libutp's own defaults (utp_default_get_udp_mtu(), not in its public API): for IPv4, a
    // 1500-byte Ethernet MTU less IPv4, UDP, GRE, PPPoE and MPPE headers and 36 spare bytes;
    // for IPv6, Teredo's 1280 less IPv6 and UDP headers, which fits every IPv6 route: RFC 8200 requires
    // every IPv6 link to carry at least 1280 bytes.
    static auto constexpr DefaultIpv4 = size_t{ 1402 };
    static auto constexpr DefaultIpv6 = size_t{ 1232 };
    // libutp sends 576-byte IPv4 packets until a probe confirms more. A lower answer would shrink those too.
    static auto constexpr Floor = size_t{ 576 };

    auto const is_ipv6 = family == AF_INET6;
    auto mtu = is_ipv6 ? DefaultIpv6 : DefaultIpv4;
    if (auto const headers = size_t{ is_ipv6 ? 40U : 20U } + 8U; route_mtu) {
        mtu = std::min(mtu, *route_mtu > headers ? *route_mtu - headers : Floor);
    }
    return static_cast<uint16_t>(std::max(mtu, Floor));
}

std::optional<size_t> tr_utp_route_mtu(
    sockaddr const* const to,
    [[maybe_unused]] socklen_t const tolen,
    [[maybe_unused]] sockaddr const* const from,
    [[maybe_unused]] socklen_t const fromlen)
{
    // IPv4 only. Every IPv6 link carries at least 1280 bytes (RFC 8200), so an IPv6 route's MTU, learnt
    // or not, never lowers libutp's IPv6 default.
    if (to->sa_family != AF_INET) {
        return {};
    }

#if (defined(__linux__) || defined(_WIN32)) && defined(IP_MTU)
    // Windows has IP_MTU since Windows 10 version 1703; before that getsockopt() fails.
    // Connecting a UDP socket sends nothing; it only looks up the route.
    auto const sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (!is_valid_socket(sock)) {
        return {};
    }

    // A DWORD on Windows and an int on Linux: 4 bytes either way.
    auto mtu = uint32_t{};
    auto mtu_len = socklen_t{ sizeof(mtu) };
    auto* const mtu_buf = reinterpret_cast<char*>(&mtu);
    // Bound like µTP's socket, so that source-based routing (Linux `ip rule from`) picks the same route.
    auto const ok = bind(sock, from, fromlen) == 0 && connect(sock, to, tolen) == 0 &&
        getsockopt(sock, IPPROTO_IP, IP_MTU, mtu_buf, &mtu_len) == 0;
    tr_net_close_socket(sock);
    return ok && mtu > 0U ? std::optional{ static_cast<size_t>(mtu) } : std::nullopt;
#else
    return {};
#endif
}

#ifndef WITH_UTP

void tr_utp_init(tr_session* /*session*/)
{
}

void tr_utp_set_udp_buffers(tr_session* /*session*/, int /*udp_rcvbuf*/)
{
}

bool tr_utp_packet(
    unsigned char const* /*buf*/,
    size_t /*buflen*/,
    struct sockaddr const* /*from*/,
    socklen_t /*fromlen*/,
    tr_session* /*ss*/,
    uint64_t /*received_us*/)
{
    return false;
}

void tr_utp_issue_deferred_acks(tr_session* /*ss*/)
{
}

void tr_utp_close(tr_session* /*session*/)
{
}

#else

void tr_utp_send_to(
    tr_session const* const ss,
    uint8_t const* const buf,
    size_t const buflen,
    struct sockaddr const* const to,
    socklen_t const tolen,
    uint32_t const flags)
{
    // libutp sets UTP_UDP_DONTFRAG on its MTU probes
    ss->udp_core_->sendto_soon(buf, buflen, to, tolen, (flags & UTP_UDP_DONTFRAG) != 0);
}

namespace
{
/* Greg says 50ms works for them. */
auto constexpr UtpInterval = 50ms;

void utp_on_accept(tr_session* const session, UTPSocket* const utp_sock)
{
    auto from_storage = sockaddr_storage{};
    auto* const from = reinterpret_cast<sockaddr*>(&from_storage);
    socklen_t fromlen = sizeof(from_storage);

    if (!session->allowsUTP()) {
        utp_close(utp_sock);
        return;
    }

    utp_getpeername(utp_sock, from, &fromlen);

    if (auto addrport = tr_socket_address::from_sockaddr(reinterpret_cast<struct sockaddr*>(&from_storage)); addrport) {
        session->addIncoming(
            tr_peer_socket_utp::create(*addrport, utp_sock, session->timerMaker(), session->utp_receive_window));
    } else {
        tr_logAddWarn("Unknown socket family");
        utp_close(utp_sock);
    }
}

uint64 utp_callback(utp_callback_arguments* args)
{
    auto* const session = static_cast<tr_session*>(utp_context_get_userdata(args->context));

    TR_ASSERT(session != nullptr);
    TR_ASSERT(session->utp_context == args->context);

    switch (args->callback_type) {
#ifdef TR_UTP_TRACE
    case UTP_LOG:
        tr_logAddTrace(fmt::format("[µTP] {}", reinterpret_cast<char const*>(args->buf)));
        break;
#endif

    case UTP_ON_ACCEPT:
        utp_on_accept(session, args->socket);
        break;

    case UTP_SENDTO:
        tr_utp_send_to(session, args->buf, args->len, args->address, args->address_len, args->flags);
        break;

    case UTP_GET_UDP_MTU:
        {
            auto const family = args->address->sa_family;
            if (family != AF_INET) {
                return tr_utp_udp_mtu(family, std::nullopt);
            }

            auto const [from, fromlen] = tr_socket_address::to_sockaddr(
                session->bind_address(tr_af_to_ip_protocol(family)),
                tr_port{});
            return tr_utp_udp_mtu(
                family,
                tr_utp_route_mtu(args->address, args->address_len, reinterpret_cast<sockaddr const*>(&from), fromlen));
        }

    default:
        break;
    }

    return 0;
}

void restart_timer(tr_session* session)
{
    auto interval = std::chrono::milliseconds{};
    auto const random_percent = tr_rand_int(1000U) / 1000.0;

    if (session->allowsUTP()) {
        static auto constexpr MinInterval = UtpInterval * 0.5;
        static auto constexpr MaxInterval = UtpInterval * 1.5;
        auto const target = MinInterval + random_percent * (MaxInterval - MinInterval);
        interval = std::chrono::duration_cast<std::chrono::milliseconds>(target);
    } else {
        // If somebody has disabled µTP, then we still want to run
        // utp_check_timeouts, in order to let closed sockets finish
        // gracefully and so on.  However, since we're not particularly
        // interested in that happening in a timely manner, we might as
        // well use a large timeout.
        static auto constexpr MinInterval = 2s;
        static auto constexpr MaxInterval = 3s;
        auto const target = MinInterval + random_percent * (MaxInterval - MinInterval);
        interval = std::chrono::duration_cast<std::chrono::milliseconds>(target);
    }

    session->utp_timer->start_single_shot(interval);
}

void timer_callback(void* vsession)
{
    auto* session = static_cast<tr_session*>(vsession);

    utp_check_timeouts(session->utp_context);
    restart_timer(session);
}
} // namespace

void tr_utp_init(tr_session* session)
{
    if (session->utp_context != nullptr) {
        return;
    }

    auto* const ctx = utp_init(2);

    if (ctx == nullptr) {
        return;
    }

    utp_context_set_userdata(ctx, session);
    utp_set_callback(ctx, UTP_ON_ACCEPT, &utp_callback);
    utp_set_callback(ctx, UTP_SENDTO, &utp_callback);
    utp_set_callback(ctx, UTP_GET_UDP_MTU, &utp_callback);
    tr_peer_socket_utp::init(ctx);

#ifdef TR_UTP_TRACE
    utp_set_callback(ctx, UTP_LOG, &utp_callback);
    utp_context_set_option(ctx, UTP_LOG_NORMAL, 1);
    utp_context_set_option(ctx, UTP_LOG_MTU, 1);
    utp_context_set_option(ctx, UTP_LOG_DEBUG, 1);
#endif

    session->utp_context = ctx;
    session->utp_timer = session->timerMaker().create(timer_callback, session);
    restart_timer(session);

    if (session->udp_core_) {
        tr_utp_set_udp_buffers(session, session->udp_core_->receive_buffer());
    }
}

void tr_utp_set_udp_buffers(tr_session* session, int const udp_rcvbuf)
{
    if (session->utp_context == nullptr) {
        return;
    }

    auto const window = tr_peer_socket_utp::socket_window(udp_rcvbuf);
    if (window == session->utp_receive_window) {
        return; // the receive window is unchanged: nothing more to set or report
    }

    session->utp_receive_window = window;
    if (window < tr_peer_socket_utp::socket_window(0)) {
        tr_logAddInfo(
            fmt::format("The UDP receive buffer holds {} bytes, which limits each µTP connection to that window", window));
#ifdef __linux__
        // the receive buffer tr-udp.cc asks for, shared by every µTP connection
        static auto constexpr RecommendedRmemMax = 4 * 1024 * 1024;
        tr_logAddInfo(
            fmt::format("For faster µTP downloads, add 'net.core.rmem_max = {}' to /etc/sysctl.conf", RecommendedRmemMax));
#endif
    }
}

bool tr_utp_packet(
    unsigned char const* buf,
    size_t buflen,
    struct sockaddr const* from,
    socklen_t fromlen,
    tr_session* ss,
    uint64_t const received_us)
{
    return utp_process_udp_received(ss->utp_context, buf, buflen, from, fromlen, received_us) != 0;
}

// NOLINTNEXTLINE(misc-const-correctness)
void tr_utp_issue_deferred_acks(tr_session* ss)
{
    tr_peer_socket_utp::read_received();
    utp_issue_deferred_acks(ss->utp_context);
}

void tr_utp_close(tr_session* session)
{
    session->utp_timer.reset();

    if (session->utp_context != nullptr) {
        utp_destroy(session->utp_context);
        session->utp_context = nullptr;
    }
}

#endif /* #ifndef WITH_UTP ... else */
