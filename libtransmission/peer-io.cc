// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::clamp, std::min
#include <cstdint>
#include <ranges>
#include <span>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h> // ntohl, ntohs
#endif

#include <fmt/format.h>

#include "libtransmission/bandwidth.h"
#include "libtransmission/constants.h"
#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/local-data.h"
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-io.h"
#include "libtransmission/peer-socket-tcp.h"
#include "libtransmission/peer-socket-utp.h"
#include "libtransmission/peer-socket.h" // tr_peer_socket, tr_netOpen...
#include "libtransmission/profile.h"
#include "libtransmission/session.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h" // for _()

struct sockaddr;

#define tr_logAddErrorIo(io, msg) tr_logAddError(msg, (io)->display_name())
#define tr_logAddWarnIo(io, msg) tr_logAddWarn(msg, (io)->display_name())
#define tr_logAddDebugIo(io, msg) tr_logAddDebug(msg, (io)->display_name())
#define tr_logAddTraceIo(io, msg) tr_logAddTrace(msg, (io)->display_name())

namespace
{
[[nodiscard]] size_t get_desired_output_buffer_size(tr_peerIo const* io, uint64_t now)
{
    // Hold the next second of output, within the bounds below.
    // That keeps the peer busy through a slow disk read. A longer
    // period costs memory, which adds up when there are many peers.
    static auto constexpr PeriodSecs = uint64_t{ 1U };

    // the 3 is an arbitrary number of blocks;
    // the .5 is to leave room for protocol messages
    static auto constexpr Floor = static_cast<uint64_t>(TrBlockSize * 3.5);

    // A fast peer keeps thousands of requests queued, and the disk can
    // answer them faster than the socket takes the answers. Past this
    // size they wait as requests, a few bytes each, not as blocks.
    // A peer's block reads in flight count against its buffer's free
    // space, so a smaller cap would cut tr::LocalData's read-ahead.
    static auto constexpr Ceil = uint64_t{ 2U * 1024U * 1024U };
    static_assert(Ceil >= tr::LocalData::read_ahead_bytes());

    auto const current_speed = io->get_piece_speed(now, tr_direction::Up);
    return std::clamp(current_speed.base_quantity() * PeriodSecs, Floor, Ceil);
}
} // namespace

// ---

tr_peerIo::tr_peerIo(
    tr_session* session,
    SocketFactories&& socket_factories,
    tr_bandwidth* parent_bandwidth,
    tr_sha1_digest_t const* info_hash,
    bool is_incoming,
    bool client_is_seed)
    : socket_factories_{ std::move(socket_factories) }
    , bandwidth_{ parent_bandwidth }
    , info_hash_{ info_hash != nullptr ? *info_hash : tr_sha1_digest_t{} }
    , session_{ session }
    , flush_outbuf_trigger_{ session->timerMaker().create() }
    , client_is_seed_{ client_is_seed }
    , is_incoming_{ is_incoming }
{
    // The download limits are for blocks. Until this peer may send us some,
    // read it at once: a spent quota would delay our answers to its requests.
    bandwidth_.honor_parent_limits(tr_direction::Down, false);
}

std::shared_ptr<tr_peer_socket> tr_peerIo::new_utp_socket(
    tr_session& session,
    tr_socket_address const& socket_address,
    bool const holepunch)
{
    if (!session.allowsUTP()) {
        return {};
    }
    return tr_peer_socket_utp::create(
        socket_address,
        session.utp_context,
        session.timerMaker(),
        session.utp_receive_window,
        holepunch);
}

std::shared_ptr<tr_peer_socket> tr_peerIo::utp_factory(
    tr_session& session,
    tr_socket_address const& socket_address,
    bool /*client_is_seed*/)
{
    return new_utp_socket(session, socket_address, false);
}

std::shared_ptr<tr_peer_socket> tr_peerIo::utp_holepunch_factory(
    tr_session& session,
    tr_socket_address const& socket_address,
    bool /*client_is_seed*/)
{
    return new_utp_socket(session, socket_address, true);
}

std::shared_ptr<tr_peer_socket> tr_peerIo::tcp_factory(
    tr_session& session,
    tr_socket_address const& socket_address,
    bool const client_is_seed)
{
    return tr_peer_socket_tcp::create(session, socket_address, client_is_seed);
}

std::shared_ptr<tr_peerIo> tr_peerIo::create(
    tr_session* session,
    std::shared_ptr<tr_peer_socket> socket,
    SocketFactories&& socket_factories,
    tr_bandwidth* parent,
    tr_sha1_digest_t const* info_hash,
    bool is_incoming,
    bool is_seed)
{
    TR_ASSERT(session != nullptr);
    auto const lock = session->unique_lock();

    auto const io = std::shared_ptr<tr_peerIo>{
        new tr_peerIo{ session, std::move(socket_factories), parent, info_hash, is_incoming, is_seed }
    };
    io->set_socket(std::move(socket));
    io->bandwidth().set_peer(io);
    io->flush_outbuf_trigger_->set_callback([weak = io->weak_from_this()] {
        if (auto const ptr = weak.lock()) {
            ptr->write_cb();
        }
    });
    tr_logAddTraceIo(io, fmt::format("bandwidth is {}; its parent is {}", fmt::ptr(&io->bandwidth()), fmt::ptr(parent)));
    return io;
}

std::shared_ptr<tr_peerIo> tr_peerIo::new_incoming(
    tr_session* session,
    tr_bandwidth* parent,
    std::shared_ptr<tr_peer_socket> socket)
{
    TR_ASSERT(session != nullptr);
    return tr_peerIo::create(session, std::move(socket), {}, parent, nullptr, true, false);
}

std::shared_ptr<tr_peerIo> tr_peerIo::new_outgoing(
    tr_session* const session,
    tr_bandwidth* const parent,
    tr_socket_address const& socket_address,
    tr_sha1_digest_t const& info_hash,
    bool const client_is_seed,
    bool const utp)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(socket_address.is_valid());
    TR_ASSERT(!std::empty(session->preferred_transports()));

    auto factories = SocketFactories{};
    for (auto const transport : std::views::reverse(session->preferred_transports())) {
        switch (transport) {
        case tr_transport_protocol::UTP:
            if (utp) {
                factories.emplace_back(utp_factory);
            }
            break;
        case tr_transport_protocol::TCP:
            factories.emplace_back(tcp_factory);
            break;
        }
        // No default label: This switch must handle all `tr_transport_protocol` values
    }

    while (!factories.empty()) {
        if (auto sock = factories.back()(*session, socket_address, client_is_seed)) {
            return tr_peerIo::create(session, std::move(sock), std::move(factories), parent, &info_hash, false, client_is_seed);
        }
        factories.pop_back();
    }

    return {};
}

std::shared_ptr<tr_peerIo> tr_peerIo::new_outgoing_utp(
    tr_session* session,
    tr_bandwidth* parent,
    tr_socket_address const& socket_address,
    tr_sha1_digest_t const& info_hash,
    bool client_is_seed)
{
    TR_ASSERT(session != nullptr);
    TR_ASSERT(socket_address.is_valid());

    auto socket = utp_holepunch_factory(*session, socket_address, client_is_seed);
    if (!socket) {
        return {};
    }

    return tr_peerIo::create(session, std::move(socket), { utp_holepunch_factory }, parent, &info_hash, false, client_is_seed);
}

// NOLINTNEXTLINE(bugprone-exception-escape): logging throws
tr_peerIo::~tr_peerIo()
{
    tr_logAddTraceIo(this, "closing tr_peerIo");
    auto const lock = session_->unique_lock();

    clear_callbacks();
    close();
    bandwidth_.set_parent(nullptr); // leave the parent's list while the session is locked
}

// ---

// Only call this method for a peer IO object managed by shared_ptr,
// i.e. NEVER call this method in the constructor
void tr_peerIo::set_socket(std::shared_ptr<tr_peer_socket> socket_in)
{
    TR_ASSERT(socket_in && socket_in->socket_address().is_valid());
    close(); // tear down the previous socket, if any

    socket_ = std::move(socket_in);
    socket_address_ = socket_->socket_address();

    // The socket owns this callback, so `sock` outlives every call to it.
    socket_->set_read_cb([weak = weak_from_this(), sock = socket_.get()] {
        if (auto const io = weak.lock(); io && io->socket_.get() == sock) {
            io->read_cb();
        } else {
            // Nothing will drain the socket, so stop polling it.
            sock->set_read_enabled(false);
        }
    });
    socket_->set_write_cb([weak = weak_from_this()] {
        if (auto const io = weak.lock()) {
            io->write_cb();
        }
    });
    socket_->set_error_cb([weak = weak_from_this()](tr_error const& error) {
        if (auto const io = weak.lock()) {
            io->call_error_callback(error);
        }
    });
}

void tr_peerIo::close()
{
    if (socket_) {
        socket_.reset();
    }
    inbuf_.clear();
    outbuf_.clear();
    outbuf_info_.clear();
    encrypt_disable();
    decrypt_disable();
}

void tr_peerIo::clear()
{
    clear_callbacks();
    set_enabled(tr_direction::Up, false);
    set_enabled(tr_direction::Down, false);
    close();
}

bool tr_peerIo::reconnect(bool const keep_transport)
{
    TR_ASSERT(!is_incoming());

    auto const was_write_enabled = socket_ ? socket_->is_write_enabled() : false;

    close();

    if (!keep_transport && !socket_factories_.empty()) {
        socket_factories_.pop_back();
    }

    while (!socket_factories_.empty()) {
        if (auto sock = socket_factories_.back()(*session_, socket_address(), client_is_seed())) {
            set_socket(std::move(sock));

            // The old socket's read setting can't be reused: a read error turns it off.
            update_read_enabled();
            socket_->set_write_enabled(was_write_enabled);

            return true;
        }

        if (keep_transport) {
            break;
        }

        socket_factories_.pop_back();
    }

    return false;
}

// ---

void tr_peerIo::did_write_wrapper(size_t bytes_transferred)
{
    auto const keep_alive = shared_from_this();
    auto const now = tr_time_msec();

    if (bytes_transferred > 0U) {
        bandwidth().notify_bandwidth_consumed(tr_direction::Up, bytes_transferred, false, now);
    }

    while (bytes_transferred > 0U && !std::empty(outbuf_info_)) {
        auto& [n_bytes_left, is_piece_data] = outbuf_info_.front();
        auto const payload = std::min(n_bytes_left, bytes_transferred);

        if (is_piece_data) {
            bandwidth().notify_bandwidth_consumed(tr_direction::Up, payload, true, now);
        }

        if (did_write_ != nullptr) {
            did_write_(this, payload, is_piece_data, user_data_);
        }

        bytes_transferred -= payload;
        n_bytes_left -= payload;
        if (n_bytes_left == 0U) {
            outbuf_info_.pop_front();
        }
    }
}

size_t tr_peerIo::try_write(size_t max)
{
    TR_PROFILE_SCOPE("peer.try_write");
    static auto constexpr Dir = tr_direction::Up;

    if (max == 0U) {
        return {};
    }

    if (!socket_) {
        return {};
    }

    auto& buf = outbuf_;
    max = std::min(max, std::size(buf));
    max = bandwidth().clamp(Dir, max);
    if (max == 0U) {
        set_enabled(Dir, false);
        return {};
    }

    // Wrapped output sits in two spans; a socket writes one span per call.
    auto error = tr_error{};
    auto n_written = size_t{};
    for (auto const span : buf.peek(max)) {
        if (std::empty(span)) {
            break;
        }
        auto const more_queued = n_written + std::size(span) < std::size(buf);
        auto const n = socket_->try_write(span, more_queued, &error);
        n_written += n;
        if (n < std::size(span)) {
            break;
        }
    }
    buf.drain(n_written);
    // enable further writes if there's more data to write
    set_enabled(Dir, !std::empty(buf) && (!error || error.is_transient()));

    // Keep `this` alive across `did_write_wrapper()` in case the second span also hit a fatal error.
    auto const keep_alive = shared_from_this();

    // the first span can be sent before the second fails or would block
    if (n_written > 0U) {
        did_write_wrapper(n_written);
    }

    if (error && !error.is_transient()) {
        tr_logAddTraceIo(this, fmt::format("try_write err: wrote:{}, errno:{} ({})", n_written, error.code(), error.message()));
        call_error_callback(error);
    }

    return n_written;
}

void tr_peerIo::write_cb()
{
    // Write as much as possible. Since the socket is non-blocking,
    // write() will return if it can't write any more without blocking
    auto const n_wrote = try_write(SIZE_MAX);
    tr_logAddTraceIo(this, fmt::format("tr_peerIo::write_cb() wrote {} bytes", n_wrote));
}

// ---

void tr_peerIo::can_read_wrapper(size_t bytes_transferred)
{
    TR_PROFILE_SCOPE("peer.process_incoming");
    // try to consume the input buffer

    if (can_read_ == nullptr) {
        return;
    }

    auto const lock = session_->unique_lock();
    auto const keep_alive = shared_from_this();

    auto const now = tr_time_msec();
    auto done = false;
    auto err = false;

    if (bytes_transferred > 0U) {
        bandwidth().notify_bandwidth_consumed(tr_direction::Down, bytes_transferred, false, now);
    }

    while (!done && !err) {
        auto piece = size_t{};
        auto const read_state = can_read_ != nullptr ? can_read_(this, user_data_, &piece) : ReadState::Err;

        if (piece > 0U) {
            bandwidth().notify_bandwidth_consumed(tr_direction::Down, piece, true, now);
        }

        switch (read_state) {
        case ReadState::Now:
        case ReadState::Break:
            if (std::empty(inbuf_)) {
                done = true;
            }
            break;

        case ReadState::Later:
            done = true;
            break;

        case ReadState::Err:
            err = true;
            break;
        }
    }

    // The callbacks may have made room in inbuf_.
    if (!err) {
        update_read_enabled();
    }
}

size_t tr_peerIo::try_read(size_t max)
{
    TR_PROFILE_SCOPE("peer.try_read");
    static auto constexpr Dir = tr_direction::Down;

    if (!socket_) {
        return {};
    }

    // Do not read more than the bandwidth allows.
    // If we can't take any bytes at all, disable reads. The socket is
    // still readable, so leaving them on would spin the event loop.
    // tr_bandwidth::allocate() and can_read_wrapper() turn them back on.
    max = bandwidth().clamp(Dir, max);
    if (max == 0U) {
        set_enabled(Dir, false);
        return {};
    }

    auto& buf = inbuf_;
    auto error = tr_error{};
    auto const n_read = socket_->try_read(buf, max, &error);
    set_enabled(Dir, !error || error.is_transient());

    if (error) {
        if (!error.is_transient()) {
            tr_logAddTraceIo(this, fmt::format("try_read err: n_read:{} errno:{} ({})", n_read, error.code(), error.message()));
            call_error_callback(error);
        }
    } else if (!std::empty(buf)) {
        can_read_wrapper(n_read);
    }

    return n_read;
}

void tr_peerIo::read_cb()
{
    static auto constexpr MaxLen = RcvBuf;

    // if we don't have any bandwidth left, stop reading
    auto const n_used = read_buffer_size();
    auto const n_left = n_used >= MaxLen ? 0U : MaxLen - n_used;
    auto const n_read = try_read(n_left);
    tr_logAddTraceIo(this, fmt::format("tr_peerIo::read_cb() read {} bytes", n_read));
}

// ---

void tr_peerIo::update_read_enabled()
{
    set_enabled(tr_direction::Down, read_buffer_size() < RcvBuf && has_bandwidth_left(tr_direction::Down));
}

void tr_peerIo::set_read_low_watermark(size_t const n_bytes)
{
    if (socket_) {
        socket_->set_read_low_watermark(n_bytes);
    }
}

void tr_peerIo::set_enabled(tr_direction dir, bool is_enabled)
{
    if (!socket_) {
        return;
    }

    if (dir == tr_direction::Up) {
        socket_->set_write_enabled(is_enabled);
    } else {
        socket_->set_read_enabled(is_enabled);
    }
}

// ---

size_t tr_peerIo::flush_outgoing_protocol_msgs()
{
    size_t byte_count = 0U;

    /* count up how many bytes are used by non-piece-data messages
       at the front of our outbound queue */
    for (auto const& [n_bytes, is_piece_data] : outbuf_info_) {
        if (is_piece_data) {
            break;
        }

        byte_count += n_bytes;
    }

    return flush(tr_direction::Up, byte_count);
}

void tr_peerIo::flush_outbuf_soon()
{
    flush_outbuf_trigger_->start_single_shot(std::chrono::milliseconds::zero());
    tr_logAddTraceIo(this, "scheduled outbuf flush");
}

void tr_peerIo::write_bytes(void const* bytes, size_t n_bytes, bool is_piece_data, Flush const flush)
{
    if (n_bytes == 0U) {
        return;
    }

    if (!std::empty(outbuf_info_) && outbuf_info_.back().second == is_piece_data) {
        outbuf_info_.back().first += n_bytes;
    } else {
        outbuf_info_.emplace_back(n_bytes, is_piece_data);
    }

    outbuf_.write(n_bytes, [this, src = static_cast<std::byte const*>(bytes)](std::span<std::byte> const dst) mutable noexcept {
        filter_.encrypt(src, std::size(dst), std::data(dst));
        src += std::size(dst);
    });

    if (flush == Flush::Soon) {
        flush_outbuf_soon();
    }
}

// ---

size_t tr_peerIo::get_write_buffer_space(uint64_t now) const noexcept
{
    size_t const desired_len = get_desired_output_buffer_size(this, now);
    size_t const current_len = std::size(outbuf_);
    return desired_len > current_len ? desired_len - current_len : 0U;
}

// ---

void tr_peerIo::read_bytes(void* bytes, size_t n_bytes)
{
    auto walk = static_cast<std::byte*>(bytes);
    n_bytes = std::min(n_bytes, std::size(inbuf_));
    if (n_decrypt_remain_) {
        if (auto& n_remain = *n_decrypt_remain_; n_remain <= n_bytes) {
            filter_.decrypt(std::data(inbuf_), n_remain, walk);
            inbuf_.drain(n_remain);
            if (walk != nullptr) {
                walk += n_remain;
            }
            n_bytes -= n_remain;
            filter_.decrypt_disable();
            n_decrypt_remain_.reset();
        } else {
            n_remain -= n_bytes;
        }
    }
    filter_.decrypt(std::data(inbuf_), n_bytes, walk);
    inbuf_.drain(n_bytes);
}

void tr_peerIo::read_uint16(uint16_t* setme)
{
    auto tmp = uint16_t{};
    read_bytes(&tmp, sizeof(tmp));
    *setme = ntohs(tmp);
}

void tr_peerIo::read_uint32(uint32_t* setme)
{
    auto tmp = uint32_t{};
    read_bytes(&tmp, sizeof(tmp));
    *setme = ntohl(tmp);
}
