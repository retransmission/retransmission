// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#ifdef _WIN32
#include <winsock2.h>
#else
#include <ifaddrs.h>
#include <net/if.h> // IFF_LOOPBACK, IFF_POINTOPOINT
#include <sys/socket.h>
#include <sys/uio.h> // iovec, writev
#include <netinet/in.h>
#include <netinet/tcp.h> // TCP_CONGESTION, TCP_INFO, TCP_CONNECTION_INFO
#endif

#ifdef __linux__
#include <sys/utsname.h>
#endif

#include <algorithm> // std::clamp, std::max, std::min
#include <array>
#include <cstddef> // offsetof
#include <limits>
#include <memory> // std::unique_ptr
#include <optional>
#include <span>
#include <string_view>
#include <utility> // std::cmp_equal, std::pair

#include <event2/event.h>

#include <fmt/format.h>

#include "libtransmission/error.h"
#include "libtransmission/log.h"
#include "libtransmission/peer-socket-tcp.h"
#include "libtransmission/net.h"
#include "libtransmission/session.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils.h" // tr_num_parse()
#include "libtransmission/utils-ev.h"

#define tr_logAddWarnSock(sock, msg) tr_logAddWarn(msg, (sock)->display_name())
#define tr_logAddDebugSock(sock, msg) tr_logAddDebug(msg, (sock)->display_name())
#define tr_logAddTraceSock(sock, msg) tr_logAddTrace(msg, (sock)->display_name())

namespace
{
[[nodiscard]] tr_socket_t create_socket(int const domain)
{
    auto const sockfd = socket(domain, SOCK_STREAM, 0);
    if (!is_valid_socket(sockfd)) {
        if (sockerrno != EAFNOSUPPORT) {
            tr_logAddWarn(
                fmt::format(
                    "Couldn't create socket: {error} ({error_code})",
                    fmt::arg("error", tr_net_strerror(sockerrno)),
                    fmt::arg("error_code", sockerrno)));
        }
        return TR_BAD_SOCKET;
    }

    if (evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(sockfd)) == -1) {
        tr_net_close_socket(sockfd);
        return TR_BAD_SOCKET;
    }

    if (static bool buf_logged = false; !buf_logged) {
        int i = 0;
        socklen_t size = sizeof(i);

        if (getsockopt(sockfd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&i), &size) != -1) {
            tr_logAddTrace(fmt::format("SO_SNDBUF size is {}", i));
        }

        i = 0;
        size = sizeof(i);

        if (getsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&i), &size) != -1) {
            tr_logAddTrace(fmt::format("SO_RCVBUF size is {}", i));
        }

        buf_logged = true;
    }

    return sockfd;
}

#ifndef _WIN32
// Whether the socket's local address is on a network card. A card coalesces arrivals, so by the
// first wakeup a block is usually whole: SO_RCVLOWAT saves no wakeups there and costs a setsockopt()
// per block. A tunnel such as OpenVPN or WireGuard is a point-to-point interface that can hand over
// a packet per wakeup, and so can loopback when tc limits it. Any other interface is taken for a
// card, or a bridge onto one. When the address can't be looked up, the answer is no, so the
// socket keeps the mark.
[[nodiscard]] bool is_on_network_card(tr_socket_t const sock)
{
    auto local = sockaddr_storage{};
    auto len = socklen_t{ sizeof(local) };
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&local), &len) != 0) {
        return false;
    }

    auto const local_address = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&local));
    if (!local_address) {
        return false;
    }

    struct ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0) {
        return false;
    }
    auto const ifa_uniq = std::unique_ptr<ifaddrs, void (*)(struct ifaddrs*)>{ ifa, freeifaddrs };

    for (; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr) {
            continue;
        }

        if (auto const if_addr = tr_socket_address::from_sockaddr(ifa->ifa_addr);
            if_addr && if_addr->address() == local_address->address()) {
            return (ifa->ifa_flags & (IFF_POINTOPOINT | IFF_LOOPBACK)) == 0U;
        }
    }

    return false;
}
#endif

[[nodiscard]] std::pair<tr_socket_t, bool> open_peer_socket(
    tr_session const& session,
    tr_socket_address const& socket_address,
    bool const client_is_seed)
{
    auto const& [addr, port] = socket_address;

    TR_ASSERT(addr.is_valid());

    if (!session.allowsTCP() || !socket_address.is_valid()) {
        return { TR_BAD_SOCKET, false };
    }

    auto const s = create_socket(tr_ip_protocol_to_af(addr.type));
    if (!is_valid_socket(s)) {
        return { TR_BAD_SOCKET, false };
    }

    // seeds don't need a big read buffer, so make it smaller
    if (client_is_seed) {
        constexpr int N = 8192;
        if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char const*>(&N), sizeof(N)) == -1) {
            tr_logAddDebug(fmt::format("Unable to set SO_RCVBUF on socket {}: {}", s, tr_net_strerror(sockerrno)));
        }
    }

    auto const [sock, addrlen] = socket_address.to_sockaddr();

    // set source address
    auto const source_addr = session.bind_address(addr.type);
    auto const [source_sock, sourcelen] = tr_socket_address::to_sockaddr(source_addr, {});

    if (bind(s, reinterpret_cast<sockaddr const*>(&source_sock), sourcelen) == -1) {
        tr_logAddWarn(
            fmt::format(
                "Couldn't set source address {address} on {socket}: {error} ({error_code})",
                fmt::arg("address", source_addr.display_name()),
                fmt::arg("socket", s),
                fmt::arg("error", tr_net_strerror(sockerrno)),
                fmt::arg("error_code", sockerrno)));
        tr_net_close_socket(s);
        return { TR_BAD_SOCKET, false };
    }

    auto const is_connected = connect(s, reinterpret_cast<sockaddr const*>(&sock), addrlen) == 0;
    if (!is_connected &&
#ifdef _WIN32
        sockerrno != WSAEWOULDBLOCK &&
#endif
        sockerrno != EINPROGRESS) {
        if (auto const tmperrno = sockerrno;
            (tmperrno != ECONNREFUSED && tmperrno != ENETUNREACH && tmperrno != EHOSTUNREACH) || addr.is_ipv4()) {
            tr_logAddWarn(
                fmt::format(
                    "Couldn't connect socket {socket} to {address}:{port}: {error} ({error_code})",
                    fmt::arg("socket", s),
                    fmt::arg("address", addr.display_name()),
                    fmt::arg("port", port.host()),
                    fmt::arg("error", tr_net_strerror(tmperrno)),
                    fmt::arg("error_code", tmperrno)));
        }

        tr_net_close_socket(s);
        return { TR_BAD_SOCKET, false };
    }

    tr_logAddTrace(fmt::format("New OUTGOING connection {} ({})", s, socket_address.display_name()));

    return { s, is_connected };
}

void set_congestion_control([[maybe_unused]] tr_socket_t const s, [[maybe_unused]] char const* const algorithm)
{
#ifdef TCP_CONGESTION
    if (setsockopt(s, IPPROTO_TCP, TCP_CONGESTION, algorithm, strlen(algorithm) + 1) == -1) {
        tr_logAddDebug(fmt::format("Can't set congestion control algorithm '{}': {}", algorithm, tr_net_strerror(sockerrno)));
    }
#endif
}

// What the kernel reports about the connection. The round-trip times stay empty until its first sample.
[[nodiscard]] tr_peer_transport_stat get_transport_stats([[maybe_unused]] tr_socket_t const s)
{
    auto stats = tr_peer_transport_stat{};
#if defined(TCP_INFO) && (defined(__linux__) || defined(__FreeBSD__))
#ifdef __linux__
    static auto constexpr LastFieldEnd = offsetof(tcp_info, tcpi_total_retrans) + sizeof(tcp_info::tcpi_total_retrans);
#else
    static auto constexpr LastFieldEnd = offsetof(tcp_info, tcpi_snd_rexmitpack) + sizeof(tcp_info::tcpi_snd_rexmitpack);
#endif
    auto info = tcp_info{};
    auto len = socklen_t{ sizeof(info) };
    // qemu-user copies only an int of every SOL_TCP option
    if (getsockopt(s, IPPROTO_TCP, TCP_INFO, &info, &len) != 0 || len < LastFieldEnd) {
        return stats;
    }
    if (info.tcpi_rtt != 0U) {
        stats.rtt_usec = info.tcpi_rtt;
        stats.rtt_var_usec = info.tcpi_rttvar;
    }
    stats.max_payload_per_packet = info.tcpi_snd_mss;
#ifdef __linux__
    // Linux counts the congestion window in segments
    stats.congestion_window = uint64_t{ info.tcpi_snd_cwnd } * info.tcpi_snd_mss;
    stats.path_mtu = info.tcpi_pmtu;
    stats.retransmit_count = info.tcpi_total_retrans;
#else
    stats.congestion_window = info.tcpi_snd_cwnd;
    stats.retransmit_count = info.tcpi_snd_rexmitpack;
#endif
#elif defined(TCP_CONNECTION_INFO)
    auto info = tcp_connection_info{};
    auto len = socklen_t{ sizeof(info) };
    if (getsockopt(s, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &len) != 0) {
        return stats;
    }
    // macOS reports the round-trip times in milliseconds
    if (info.tcpi_srtt != 0U) {
        stats.rtt_usec = info.tcpi_srtt * 1000U;
        stats.rtt_var_usec = info.tcpi_rttvar * 1000U;
    }
    stats.congestion_window = info.tcpi_snd_cwnd;
    stats.max_payload_per_packet = info.tcpi_maxseg;
    stats.retransmit_count = info.tcpi_txretransmitpackets;
#endif
    return stats;
}

class tr_peer_socket_tcp_impl final
    : public tr_peer_socket_tcp
    , public std::enable_shared_from_this<tr_peer_socket_tcp_impl>
{
public:
    tr_peer_socket_tcp_impl(
        tr_session& session,
        tr_socket_address const& socket_address,
        tr_socket_t const sock,
        bool const is_connected)
        : tr_peer_socket_tcp{ socket_address }
        , sock_{ sock }
        , connect_error_{ is_connected ? 0 : EWOULDBLOCK }
    {
        TR_ASSERT(is_valid_socket(sock_));

        session.setSocketDiffServ(sock, address().type);

        if (auto const& algo = session.peerCongestionAlgorithm(); !std::empty(algo)) {
            set_congestion_control(sock, algo.c_str());
        }

        // Persistent, so a busy socket stays registered with the event loop between reads.
        // set_read_enabled(false) is what stops polling.
        event_read_.reset(
            tr::evhelpers::event_new_pri2(
                session.event_base(),
                static_cast<evutil_socket_t>(sock_),
                EV_READ | EV_PERSIST,
                event_read_cb,
                this));

        if (is_connected) {
            install_write_cb(session.event_base());
        } else {
            event_write_.reset(
                tr::evhelpers::event_new_pri2(
                    session.event_base(),
                    static_cast<evutil_socket_t>(sock_),
                    EV_WRITE | EV_PERSIST,
                    event_connect_cb,
                    this));
            event_add(event_write_.get(), nullptr);
        }

        tr_logAddTraceSock(this, fmt::format("socket (tcp) is {}", sock_));
    }

    tr_peer_socket_tcp_impl(tr_peer_socket_tcp_impl const&) = delete;
    tr_peer_socket_tcp_impl& operator=(tr_peer_socket_tcp_impl const&) = delete;
    tr_peer_socket_tcp_impl(tr_peer_socket_tcp_impl&&) = delete;
    tr_peer_socket_tcp_impl& operator=(tr_peer_socket_tcp_impl&&) = delete;

    ~tr_peer_socket_tcp_impl() override
    {
        event_read_.reset();
        event_write_.reset();
        tr_net_close_socket(sock_);
    }

    void set_read_enabled(bool const enabled) override
    {
        if (is_read_enabled_ == enabled) {
            return;
        }

        is_read_enabled_ = enabled;
        if (enabled) {
            if (connect_error_ == 0) {
                tr_logAddTraceSock(this, "enabling ready-to-read polling");
                event_add(event_read_.get(), nullptr);
            }
        } else {
            tr_logAddTraceSock(this, "disabling ready-to-read polling");
            event_del(event_read_.get());
        }
    }

    void set_write_enabled(bool const enabled) override
    {
        if (is_write_enabled_ == enabled) {
            return;
        }

        is_write_enabled_ = enabled;

        // Before the TCP handshake is complete, the write event is repurposed to wait for the handshake to complete,
        // and it is always pending or active.
        if (connect_error_ == 0) {
            if (enabled) {
                tr_logAddTraceSock(this, "enabling ready-to-write polling");
                event_add(event_write_.get(), nullptr);
            } else {
                tr_logAddTraceSock(this, "disabling ready-to-write polling");
                event_del(event_write_.get());
            }
        }
    }

    [[nodiscard]] bool is_read_enabled() const override
    {
        return is_read_enabled_;
    }

    void set_read_low_watermark([[maybe_unused]] size_t const n_bytes) override
    {
        // Winsock doesn't let SO_RCVLOWAT be set.
#ifndef _WIN32
        if (n_bytes > 1U && !max_read_low_watermark_) {
            if (!kernel_handles_read_low_watermark()) {
                tr_logAddTraceSock(this, "Not setting SO_RCVLOWAT: the kernel holds back ACKs while it is unmet");
                max_read_low_watermark_ = 1;
            } else if (is_on_network_card(sock_)) {
                tr_logAddTraceSock(this, "Not setting SO_RCVLOWAT: the connection is on a network card");
                max_read_low_watermark_ = 1;
            } else {
                max_read_low_watermark_ = find_max_read_low_watermark();
            }
        }
        auto const max = static_cast<size_t>(max_read_low_watermark_.value_or(1));
        auto const lowat = static_cast<int>(std::clamp(n_bytes, size_t{ 1U }, max));
        if (lowat == read_low_watermark_) {
            return;
        }

        if (setsockopt(sock_, SOL_SOCKET, SO_RCVLOWAT, &lowat, sizeof(lowat)) == 0) {
            read_low_watermark_ = lowat;
            return;
        }

        tr_logAddDebugSock(
            this,
            fmt::format(
                "Unable to set SO_RCVLOWAT to {lowat}: {error} ({error_code})",
                fmt::arg("lowat", lowat),
                fmt::arg("error", tr_net_strerror(sockerrno)),
                fmt::arg("error_code", sockerrno)));

        // The kernel keeps its old mark, and so does the cache. A socket that never took a mark
        // won't take the next one either, so stop asking. One that holds a mark above 1 must get
        // back to 1, so the next call tries again.
        if (read_low_watermark_ == 1) {
            max_read_low_watermark_ = 1;
        }
#endif
    }

    [[nodiscard]] bool is_write_enabled() const override
    {
        return is_write_enabled_;
    }

    [[nodiscard]] constexpr bool is_connected() const noexcept override
    {
        return connect_error_ == 0;
    }

    [[nodiscard]] constexpr tr_transport_protocol type() const noexcept override
    {
        return tr_transport_protocol::TCP;
    }

    [[nodiscard]] tr_peer_transport_stat transport_stats() const override
    {
        return is_connected() ? get_transport_stats(sock_) : tr_peer_transport_stat{};
    }

protected:
    size_t try_read_impl(InBuf& buf, size_t n_bytes, tr_error* error) override
    {
        if (connect_error_ != 0) {
            if (error != nullptr) {
                *error = tr_net_error(connect_error_);
            }
            return {};
        }

        auto const [bufptr, buflen] = buf.reserve_space(n_bytes);
        n_bytes = std::min(n_bytes, buflen);
        TR_ASSERT(n_bytes > 0U);
        auto const n_read = recv(sock_, reinterpret_cast<char*>(bufptr), TR_IF_WIN32(static_cast<int>(n_bytes), n_bytes), 0);
        auto const err = sockerrno;

        if (n_read > 0) {
            buf.commit_space(n_read);
            return static_cast<size_t>(n_read);
        }

        // When a stream socket peer has performed an orderly shutdown,
        // the return value will be 0 (the traditional "end-of-file" return).
        if (error != nullptr) {
            *error = tr_net_error(n_read == 0 ? ENOTCONN : err);
        }

        return {};
    }

    [[nodiscard]] size_t try_write_impl(OutBufs const bufs, tr_error* const error) override
    {
        if (connect_error_ != 0) {
            if (error != nullptr) {
                *error = tr_net_error(connect_error_);
            }
            return {};
        }

        // Windows send()/WSASend() and macOS writev() reject totals above INT_MAX.
        static auto constexpr MaxBytes = static_cast<size_t>(std::numeric_limits<int>::max());
#ifdef _WIN32
        // Not zeroed: pack_iovecs() fills every entry WSASend() reads.
        std::array<WSABUF, MaxWriteIov> iov; // NOLINT(cppcoreguidelines-pro-type-member-init)
        auto const n_iov = pack_iovecs(
            bufs,
            std::span{ iov },
            MaxBytes,
            [](std::byte const* const data, size_t const len) noexcept {
                return WSABUF{
                    .len = static_cast<ULONG>(len),
                    .buf = reinterpret_cast<CHAR*>(const_cast<std::byte*>(data)),
                };
            });

        auto n_sent = DWORD{};
        if (WSASend(sock_, std::data(iov), static_cast<DWORD>(n_iov), &n_sent, 0, nullptr, nullptr) == 0) {
            return n_sent;
        }
#else
        ssize_t n_sent = {};
        if (std::size(bufs) == 1U || (std::size(bufs) == 2U && std::empty(bufs[1]))) {
            auto const buf = bufs.front();
            n_sent = send(sock_, reinterpret_cast<char const*>(std::data(buf)), std::min(std::size(buf), MaxBytes), 0);
        } else {
            // Not zeroed: pack_iovecs() fills every entry writev() reads.
            std::array<iovec, MaxWriteIov> iov; // NOLINT(cppcoreguidelines-pro-type-member-init)
            auto const n_iov = pack_iovecs(
                bufs,
                std::span{ iov },
                MaxBytes,
                [](std::byte const* const data, size_t const len) noexcept {
                    return iovec{
                        .iov_base = const_cast<std::byte*>(data),
                        .iov_len = len,
                    };
                });
            n_sent = n_iov == 1U ? send(sock_, iov[0].iov_base, iov[0].iov_len, 0) :
                                   writev(sock_, std::data(iov), static_cast<int>(n_iov));
        }
        if (n_sent >= 0) {
            return static_cast<size_t>(n_sent);
        }
#endif

        if (error != nullptr) {
            *error = tr_net_error(sockerrno);
        }

        return {};
    }

private:
    static void event_connect_cb([[maybe_unused]] evutil_socket_t const fd, short /*event*/, void* const vs)
    {
        // The socket can destruct inside the callbacks, so keep it alive for the time being.
        auto const s = static_cast<tr_peer_socket_tcp_impl*>(vs)->shared_from_this();
        tr_logAddTraceSock(s, "libevent says we can check TCP handshake status");
        TR_ASSERT(std::cmp_equal(s->sock_, fd));

        int err = {};
        socklen_t error_len = sizeof(err);
        if (getsockopt(s->sock_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &error_len) == -1) {
            err = sockerrno;
            if (tr_error::is_transient(err)) {
                return;
            }
            tr_logAddWarnSock(s, fmt::format("failed to get socket error: {} ({})", tr_net_strerror(err), err));
        } else if (err != 0) {
            tr_logAddDebugSock(s, fmt::format("socket error in TCP handshake: {} ({})", tr_net_strerror(err), err));
        }

        s->connect_error_ = err;
        s->install_write_cb(event_get_base(s->event_write_.get()));

        if (err != 0) {
            // The callback can destroy this socket.
            s->error_cb(tr_net_error(err));
            return;
        }

        if (s->is_read_enabled_) {
            event_add(s->event_read_.get(), nullptr);
        }
        if (s->is_write_enabled_) {
            event_add(s->event_write_.get(), nullptr);
        }
    }

    static void event_read_cb([[maybe_unused]] evutil_socket_t fd, short /*event*/, void* vs)
    {
        // The socket can destruct inside read_cb(), so keep it alive
        // for the duration of this code block. This can happen when
        // a BT handshake did not complete successfully for example.
        auto const s = static_cast<tr_peer_socket_tcp_impl*>(vs)->shared_from_this();
        tr_logAddTraceSock(s, "libevent says this peer socket is ready for reading");

        TR_ASSERT(std::cmp_equal(s->sock_, fd));

        // With nobody to drain the socket, the persistent event would fire on every loop.
        if (!s->read_cb_) {
            s->set_read_enabled(false);
            return;
        }

        s->read_cb();
    }

    static void event_write_cb([[maybe_unused]] evutil_socket_t fd, short /*event*/, void* vs)
    {
        // The socket can destruct inside write_cb(), so keep it alive
        // for the duration of this code block. This can happen because
        // of a socket error for example.
        auto const s = static_cast<tr_peer_socket_tcp_impl*>(vs)->shared_from_this();
        tr_logAddTraceSock(s, "libevent says this peer socket is ready for writing");

        TR_ASSERT(std::cmp_equal(s->sock_, fd));

        s->is_write_enabled_ = false;
        s->write_cb();
    }

    void install_write_cb(struct event_base* const evbase)
    {
        event_write_.reset(
            tr::evhelpers::event_new_pri2(evbase, static_cast<evutil_socket_t>(sock_), EV_WRITE, event_write_cb, this));
    }

    tr::evhelpers::event_unique_ptr event_read_;
    tr::evhelpers::event_unique_ptr event_write_;

    tr_socket_t sock_;
    int connect_error_;

#ifndef _WIN32
    // A mark near the size of the receive buffer can stall the connection: the buffer fills
    // before the mark is reached, the sender has no window left to send the rest, and nothing
    // wakes the reader. A quarter of SO_RCVBUF stays clear of that, also on Linux, which reports
    // twice the payload the buffer takes. Read once: the kernel may grow the buffer, never shrink it.
    [[nodiscard]] int find_max_read_low_watermark() const
    {
        auto rcvbuf = 0;
        auto len = socklen_t{ sizeof(rcvbuf) };
        if (getsockopt(sock_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &len) != 0) {
            return 1;
        }
        return std::max(rcvbuf / 4, 1);
    }

    // The largest mark to set, or unset until a mark above 1 is first asked for. Fixed for the
    // life of the connection, which keeps its local address.
    std::optional<int> max_read_low_watermark_;
    int read_low_watermark_ = 1;
#endif

    bool is_read_enabled_ = false;
    bool is_write_enabled_ = false;
};
} // namespace

tr_peer_socket_tcp::tr_peer_socket_tcp(tr_socket_address const& socket_address)
    : tr_peer_socket{ socket_address }
{
}

// Linux before 4.18 delayed ACKs while the mark was unmet, so the sender stalled until the
// delayed-ACK timer fired (796f82eafcd9 "tcp: fix delayed acks behavior for SO_RCVLOWAT").
bool tr_peer_socket_tcp::kernel_handles_read_low_watermark()
{
#ifdef __linux__
    static bool const handles = [] {
        auto name = utsname{};
        if (uname(&name) != 0) {
            return false;
        }

        auto remainder = std::string_view{ name.release };
        auto const major = tr_num_parse<int>(remainder, &remainder);
        if (!major || !remainder.starts_with('.')) {
            return false;
        }
        remainder.remove_prefix(1);
        auto const minor = tr_num_parse<int>(remainder, &remainder);
        return minor && std::pair{ *major, *minor } >= std::pair{ 4, 18 };
    }();
    return handles;
#else
    return true;
#endif
}

std::shared_ptr<tr_peer_socket_tcp> tr_peer_socket_tcp::create(
    tr_session& session,
    tr_socket_address const& socket_address,
    bool const client_is_seed)
{
    if (auto const [sock, is_connected] = open_peer_socket(session, socket_address, client_is_seed); is_valid_socket(sock)) {
        return std::make_shared<tr_peer_socket_tcp_impl>(session, socket_address, sock, is_connected);
    }
    return {};
}

std::shared_ptr<tr_peer_socket_tcp> tr_peer_socket_tcp::create(
    tr_session& session,
    tr_socket_address const& socket_address,
    tr_socket_t sock)
{
    return std::make_shared<tr_peer_socket_tcp_impl>(session, socket_address, sock, true);
}
