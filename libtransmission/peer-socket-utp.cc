// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno> // ENOBUFS
#include <cstddef> // size_t
#include <memory>
#include <utility> // std::cmp_greater
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <fmt/format.h>

#ifdef WITH_UTP
#include <libutp/utp.h>
#endif

#include "libtransmission/error.h"
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-socket-utp.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-buffer.h"

#define tr_logAddErrorSock(sock, msg) tr_logAddError(msg, (sock)->display_name())
#define tr_logAddTraceSock(sock, msg) tr_logAddTrace(msg, (sock)->display_name())

namespace
{
#ifdef WITH_UTP
// libutp cannot drop data that does not fit in the receive window[1], so a peer that
// ignores the window could grow the read buffer without bound. An honest sender stays
// within it, apart from libutp's one-packet zero-window probes. A connection whose
// buffer passes this many windows is closed.
//
// [1]: "Receive window" here refers to BEP-29 wnd_size.
//      https://www.bittorrent.org/beps/bep_0029.html
auto constexpr MaxBufferedWindows = 2U;

void get_bufsize(tr_socket_t const fd, int const optname, int& ret)
{
    auto tmp = int{};
    socklen_t len = sizeof(tmp);
    if (getsockopt(fd, SOL_SOCKET, optname, reinterpret_cast<char*>(&tmp), &len) == 0) {
        ret = std::max(tmp, ret);
    }
}

[[nodiscard]] int default_udp_bufsize(int const optname)
{
    int ret = -1;

    if (auto const fd = socket(PF_INET, SOCK_DGRAM, 0); is_valid_socket(fd)) {
        get_bufsize(fd, optname, ret);
        tr_net_close_socket(fd);
    }

    if (auto const fd = socket(PF_INET6, SOCK_DGRAM, 0); is_valid_socket(fd)) {
        get_bufsize(fd, optname, ret);
        tr_net_close_socket(fd);
    }

    tr_logAddTrace(fmt::format("max UDP option {} was {}", optname, ret));
    return ret;
}

class tr_peer_socket_utp_impl;

// Sockets that received data in the UDP batch being processed. Each session processes its
// µTP context on its own thread, so each thread has its own list.
thread_local auto received_sockets = std::vector<std::weak_ptr<tr_peer_socket_utp_impl>>{};
thread_local auto is_reading_received = false;

class tr_peer_socket_utp_impl final
    : public tr_peer_socket_utp
    , public std::enable_shared_from_this<tr_peer_socket_utp_impl>
{
public:
    tr_peer_socket_utp_impl(
        tr_socket_address const& socket_address,
        UTPSocket* sock,
        tr::TimerMaker& timer_maker,
        bool const is_connected)
        : tr_peer_socket_utp{ socket_address }
        , sock_{ sock }
        , read_timer_{ timer_maker.create([this] { read_now(); }) }
        , is_connected_{ is_connected }

    {
        TR_ASSERT(sock != nullptr);
        utp_set_userdata(sock_, this);
        tr_logAddTraceSock(this, fmt::format("socket (µTP) is {}", fmt::ptr(sock_)));
    }

    tr_peer_socket_utp_impl(tr_peer_socket_utp_impl const&) = delete;
    tr_peer_socket_utp_impl& operator=(tr_peer_socket_utp_impl const&) = delete;
    tr_peer_socket_utp_impl(tr_peer_socket_utp_impl&&) = delete;
    tr_peer_socket_utp_impl& operator=(tr_peer_socket_utp_impl&&) = delete;

    ~tr_peer_socket_utp_impl() override
    {
        utp_set_userdata(sock_, nullptr);
        utp_close(sock_);
    }

    void set_read_enabled(bool const enabled) override
    {
        is_read_enabled_ = enabled;
        if (enabled) {
            maybe_read_soon();
        } else if (!is_overflowed_) { // the timer carries the overrun report
            read_timer_->stop();
        }
    }

    void set_write_enabled(bool const enabled) override
    {
        is_write_enabled_ = enabled;
    }

    [[nodiscard]] bool is_read_enabled() const override
    {
        return is_read_enabled_;
    }

    [[nodiscard]] bool is_write_enabled() const override
    {
        return is_write_enabled_;
    }

    [[nodiscard]] constexpr bool is_connected() const noexcept override
    {
        return is_connected_;
    }

    // libutp has no accessor yet for the round-trip time's variation, the congestion window
    // or the peer's window, so those stay empty
    [[nodiscard]] tr_peer_transport_stat transport_stats() const override
    {
        auto stats = tr_peer_transport_stat{};
        if (!is_connected_) {
            return stats;
        }

        auto ours = uint32{};
        auto theirs = uint32{};
        if (utp_get_delays(sock_, &ours, &theirs, nullptr) == 0) {
            stats.queue_delay_ours_usec = ours;
            stats.queue_delay_theirs_usec = theirs;
        }

        if (auto rtt_usec = uint32{}; utp_get_rtt(sock_, &rtt_usec) == 0) {
            stats.rtt_usec = rtt_usec;
        }

        // nullptr in libutp builds that keep no statistics
        if (auto const* const utp_stats = utp_get_stats(sock_); utp_stats != nullptr) {
            // mtu_guess is the UDP payload; libutp's get_packet_size() takes off the 20-byte µTP header
            static auto constexpr UtpHeaderSize = uint32_t{ 20U };
            static auto constexpr UdpHeaderSize = uint32_t{ 8U };
            auto const ip_header_size = address().is_ipv4() ? uint32_t{ 20U } : uint32_t{ 40U };
            stats.max_payload_per_packet = utp_stats->mtu_guess - UtpHeaderSize;
            stats.path_mtu = utp_stats->mtu_guess + UdpHeaderSize + ip_header_size;
            stats.retransmit_count = uint64_t{ utp_stats->rexmit } + utp_stats->fastrexmit;
            stats.mtu_probes = utp_stats->mtu_probes;
            stats.mtu_probes_lost = utp_stats->mtu_probes_lost;
            stats.icmp_too_big = utp_stats->icmp_too_big;
        }

        return stats;
    }

    [[nodiscard]] UtpTrace utp_trace() const override
    {
        auto ret = UtpTrace{ .rcvbuf = utp_getsockopt(sock_, UTP_RCVBUF) };
        if (auto const* const stats = utp_get_stats(sock_); stats != nullptr) {
            ret.mtu_ceiling = stats->mtu_ceiling;
            ret.cwnd_limited_ms = stats->cwnd_limited_ms;
            ret.rwnd_limited_ms = stats->rwnd_limited_ms;
            ret.app_limited_ms = stats->app_limited_ms;
            ret.loss_cuts = stats->loss_cuts;
            ret.loss_cut_bytes = static_cast<int64_t>(stats->loss_cut_bytes);
            ret.delay_cut_bytes = static_cast<int64_t>(stats->delay_cut_bytes);
            ret.duplicates_received = stats->nduprecv;
        }
        return ret;
    }

    [[nodiscard]] constexpr tr_transport_protocol type() const noexcept override
    {
        return tr_transport_protocol::UTP;
    }

    [[nodiscard]] auto read_buffer_size() const noexcept
    {
        return std::size(inbuf_);
    }

    // The receive window libutp advertises: the room left in inbuf_.
    [[nodiscard]] size_t window_left() const
    {
        auto const rcvbuf = static_cast<size_t>(std::max(utp_getsockopt(sock_, UTP_RCVBUF), 0));
        auto const buffered = read_buffer_size();
        return rcvbuf > buffered ? rcvbuf - buffered : 0U;
    }

    void maybe_read_soon()
    {
        if (is_overflowed_) {
            return; // the overrun is reported once; nothing is read after it
        }

        if (std::cmp_greater(read_buffer_size(), MaxBufferedWindows * utp_getsockopt(sock_, UTP_RCVBUF))) {
            // Report it from the timer: this runs inside libutp and peer IO calls,
            // and the error callback can destroy the socket.
            is_overflowed_ = true;
            read_timer_->start_single_shot(std::chrono::milliseconds::zero());
        } else if (is_read_enabled() && !std::empty(inbuf_)) {
            read_timer_->start_single_shot(std::chrono::milliseconds::zero());
        }
    }

    // --- libutp

    void on_utp_read(unsigned char const* const data, size_t const len)
    {
        inbuf_.add(data, len);
        if (!is_received_) {
            is_received_ = true;
            received_sockets.emplace_back(weak_from_this());
        }
        maybe_read_soon();
    }

    // Reads now what the read timer would read on its next tick. After an overrun the read timer
    // carries the report, once, as maybe_read_soon() arranges; nothing is read after it.
    void read_batch()
    {
        is_received_ = false;
        if (!is_overflowed_ && is_read_enabled() && !std::empty(inbuf_)) {
            read_timer_->stop();
            read_now();
        }
    }

    void on_utp_state_change(int const state)
    {
        // The socket can destruct inside the callbacks, so keep it alive for the duration of this code block.
        auto const keep_alive = shared_from_this();

        switch (state) {
        case UTP_STATE_CONNECT:
            // utp_write() takes nothing before the connection is up, and libutp raises
            // UTP_STATE_WRITABLE only for a socket that a utp_write() found full, so this is
            // the first chance to send what was queued while connecting. Writes can still be
            // off: a peer IO enables them for a short message, such as the plaintext
            // handshake, only at its next bandwidth pulse.
            tr_logAddTraceSock(this, "utp_on_state_change -- changed to connected");
            is_connected_ = true;
            write_cb();
            break;
        case UTP_STATE_WRITABLE:
            tr_logAddTraceSock(this, "utp_on_state_change -- changed to writable");
            if (is_write_enabled()) {
                write_cb();
            }
            break;
        case UTP_STATE_EOF:
            error_cb(tr_net_error(ENOTCONN));
            break;
        case UTP_STATE_DESTROYING:
            tr_logAddErrorSock(this, "Impossible state UTP_STATE_DESTROYING");
            break;
        default:
            tr_logAddErrorSock(this, fmt::format("Unknown state: {state}", fmt::arg("state", state)));
            break;
        }
    }

    void on_utp_error(int const errcode) const
    {
        tr_logAddTraceSock(this, fmt::format("on_utp_error -- {}", utp_error_code_names[errcode]));

        if (!error_cb_) {
            return;
        }

        // The socket can destruct inside error_cb_(), so keep it alive for the duration of this code block.
        auto const keepalive = shared_from_this();
        auto error = tr_error{};
        switch (errcode) {
        case UTP_ECONNREFUSED:
            error = tr_net_error(ECONNREFUSED);
            break;
        case UTP_ECONNRESET:
            error = tr_net_error(ECONNRESET);
            break;
        case UTP_ETIMEDOUT:
            error = tr_net_error(ETIMEDOUT);
            break;
        default:
            error.set(errcode, utp_error_code_names[errcode]);
            break;
        }

        error_cb_(error);
    }

protected:
    size_t try_read_impl(InBuf& buf, size_t n_bytes, tr_error* /*error*/) override
    {
        auto const window_before = window_left();

        n_bytes = std::min(n_bytes, read_buffer_size());
        buf.add(std::data(inbuf_), n_bytes);
        inbuf_.drain(n_bytes);

        // Draining inbuf_ reopens the receive window, and the sender must hear of it.
        // utp_read_drained() sends that update at once only if the last ACK advertised 0 bytes;
        // otherwise it schedules an ACK, and scheduled ACKs wait for the next incoming UDP batch.
        // Waiting is safe if the window before this read fit a packet: the sender still had room,
        // so its next packet brings that batch. With less room it may have stopped, so flush now.
        // While a UDP batch's sockets are being read, the batch's own ACK pass follows, so leave
        // it to that.
        if (n_bytes > 0U) {
            utp_read_drained(sock_);
            if (!is_reading_received && window_before < MaxPacketSize) {
                utp_issue_deferred_acks(utp_get_context(sock_));
            }
        }

        return n_bytes;
    }

    size_t try_write_impl(OutBuf& buf, size_t n_bytes, tr_error* error) override
    {
        n_bytes = std::min(n_bytes, std::size(buf));
        if (n_bytes == 0U) {
            return {};
        }

        set_sockerrno(0);
        // NB: utp_write() does not modify its 2nd arg, but a wart in
        // libutp's public API requires it to be non-const anyway :shrug:
        if (auto const n_written = utp_write(sock_, const_cast<std::byte*>(std::data(buf)), n_bytes); n_written >= 0) {
            buf.drain(n_written);
            return static_cast<size_t>(n_written);
        }

        if (auto const error_code = sockerrno; error != nullptr && error_code != 0) {
            *error = tr_net_error(error_code);
        }

        return {};
    }

private:
    // A bound on any sender's µTP packet: the payload of a 9000-byte jumbo frame.
    // Senders on standard Ethernet send at most about 1400 bytes.
    static constexpr auto MaxPacketSize = size_t{ 9000U };

    void read_now()
    {
        // The socket can destruct inside read_cb(), so keep it alive
        // for the duration of this code block. This can happen when
        // a BT handshake did not complete successfully for example.
        auto const keep_alive = shared_from_this();

        if (is_overflowed_) {
            tr_logAddTraceSock(this, "µTP peer overran the receive window");
            error_cb(tr_net_error(ENOBUFS));
            return;
        }

        tr_logAddTraceSock(this, "this µTP socket is ready for reading");

        is_read_enabled_ = false;
        read_cb();

        // Continue processing any remaining data
        maybe_read_soon();
    }

    // ---

    UTPSocket* sock_;

    // This buffer acts in place of the OS's receive buffer.
    // Care should be taken to have it mimic that behaviour.
    PeerBuffer inbuf_;

    std::unique_ptr<tr::Timer> read_timer_;

    bool is_read_enabled_ = false;
    bool is_write_enabled_ = false;
    bool is_overflowed_ = false;
    bool is_received_ = false; // in received_sockets

    bool is_connected_;
};
#endif
} // namespace

tr_peer_socket_utp::tr_peer_socket_utp(tr_socket_address const& socket_address)
    : tr_peer_socket{ socket_address }
{
}

std::shared_ptr<tr_peer_socket_utp> tr_peer_socket_utp::create(
    tr_socket_address const& socket_address,
    UTPSocket* sock,
    tr::TimerMaker& timer_maker)
{
#ifdef WITH_UTP
    return std::make_shared<tr_peer_socket_utp_impl>(socket_address, sock, timer_maker, true);
#else
    return {};
#endif
}

std::shared_ptr<tr_peer_socket_utp> tr_peer_socket_utp::create(
    tr_socket_address const& socket_address,
    struct_utp_context* ctx,
    tr::TimerMaker& timer_maker)
{
#ifdef WITH_UTP
    auto* const sock = utp_create_socket(ctx);
    auto const [ss, sslen] = socket_address.to_sockaddr();
    if (utp_connect(sock, reinterpret_cast<sockaddr const*>(&ss), sslen) == 0) {
        return std::make_shared<tr_peer_socket_utp_impl>(socket_address, sock, timer_maker, false);
    }
#endif
    return {};
}

void tr_peer_socket_utp::read_received()
{
#ifdef WITH_UTP
    // The two lists trade places each pass, so both keep their capacity.
    thread_local auto reading = std::vector<std::weak_ptr<tr_peer_socket_utp_impl>>{};
    reading.swap(received_sockets);

    is_reading_received = true;
    // read_cb() can close sockets but not add any, and read_batch() clears each
    // socket's flag first, so a socket that gets more data in the meantime is added
    // to the emptied list for the next pass.
    for (auto const& weak : reading) {
        if (auto const socket = weak.lock()) {
            socket->read_batch();
        }
    }
    is_reading_received = false;
    reading.clear();
#endif
}

void tr_peer_socket_utp::init([[maybe_unused]] struct_utp_context* ctx)
{
#ifdef WITH_UTP
    // Mimic OS UDP socket buffer
    if (auto const rcvbuf = default_udp_bufsize(SO_RCVBUF); rcvbuf > 0) {
        utp_context_set_option(ctx, UTP_RCVBUF, rcvbuf);
    }
    if (auto const sndbuf = default_udp_bufsize(SO_SNDBUF); sndbuf > 0) {
        utp_context_set_option(ctx, UTP_SNDBUF, sndbuf);
    }

    // note: all the callback handlers here need to check `userdata` for nullptr
    // because libutp can fire callbacks on a socket after utp_close() is called

    utp_set_callback(ctx, UTP_ON_READ, [](utp_callback_arguments* const args) -> uint64 {
        if (auto* const s = static_cast<tr_peer_socket_utp_impl*>(utp_get_userdata(args->socket)); s != nullptr) {
            s->on_utp_read(args->buf, args->len);

            // utp_read_drained() notifies libutp that we read a packet from them.
            // It opens up the congestion window by sending an ACK (soonish) if
            // one was not going to be sent.
            utp_read_drained(args->socket);
        }
        return {};
    });

    utp_set_callback(ctx, UTP_GET_READ_BUFFER_SIZE, [](utp_callback_arguments* const args) -> uint64 {
        if (auto const* const s = static_cast<tr_peer_socket_utp_impl*>(utp_get_userdata(args->socket)); s != nullptr) {
            return s->read_buffer_size();
        }
        return {};
    });

    utp_set_callback(ctx, UTP_ON_ERROR, [](utp_callback_arguments* const args) -> uint64 {
        if (auto const* const s = static_cast<tr_peer_socket_utp_impl*>(utp_get_userdata(args->socket)); s != nullptr) {
            s->on_utp_error(args->error_code);
        }
        return {};
    });

    utp_set_callback(ctx, UTP_ON_STATE_CHANGE, [](utp_callback_arguments* const args) -> uint64 {
        if (auto* const s = static_cast<tr_peer_socket_utp_impl*>(utp_get_userdata(args->socket)); s != nullptr) {
            s->on_utp_state_change(args->state);
        }
        return {};
    });
#endif
}
