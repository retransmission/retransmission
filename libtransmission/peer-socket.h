// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <atomic>
#include <cstddef> // size_t
#include <functional>
#include <span>
#include <string>
#include <utility> // for std::make_pair()

#include "libtransmission/constants.h"
#include "libtransmission/net.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-buffer.h"
#include "libtransmission/types.h"

struct UTPSocket;
struct tr_session;

class tr_peer_socket
{
public:
    // Starts off with enough capacity for a single BT Piece message.
    static auto constexpr PeerBufferSize = TrBlockSize + 16U;

    // The buffer for incoming peer messages.
    // Buffers never shrink: input that backs up can grow peer IO's to about
    // 0.52 MB (up to ~0.7 MB; see tr_peerIo::RcvBuf) and the µTP socket's to
    // about 2.1 MB (UTP_RCVBUF, 1 MiB).
    // Before changing the GrowthFactor, work out which size the growth would stop at.
    using PeerBuffer = tr::StackBuffer<PeerBufferSize, std::byte, std::ratio<2, 1>>;

    using InBuf = tr::BufferWriter<std::byte>;
    using OutBufs = std::span<std::span<std::byte const> const>;

    using RWCb = std::function<void()>;
    using ErrorCb = std::function<void(tr_error const&)>;

    tr_peer_socket(tr_peer_socket&& s) noexcept = delete;
    tr_peer_socket(tr_peer_socket const&) = delete;
    tr_peer_socket& operator=(tr_peer_socket&& s) noexcept = delete;
    tr_peer_socket& operator=(tr_peer_socket const&) = delete;
    virtual ~tr_peer_socket();

    [[nodiscard]] size_t try_read(InBuf& buf, size_t max, tr_error* error);

    [[nodiscard]] size_t try_write(OutBufs const bufs, tr_error* const error)
    {
        auto const it = std::ranges::find_if(bufs, [](auto const& buf) noexcept { return !std::empty(buf); });
        if (it == std::ranges::end(bufs)) {
            return {};
        }

        return try_write_impl(bufs.subspan(static_cast<size_t>(it - std::ranges::begin(bufs))), error);
    }

    [[nodiscard]] size_t try_write(std::span<std::byte const> const buf, tr_error* const error)
    {
        return std::empty(buf) ? size_t{} : try_write_impl(std::span{ &buf, 1U }, error);
    }

    virtual void set_read_enabled(bool enabled) = 0;
    virtual void set_write_enabled(bool enabled) = 0;
    [[nodiscard]] virtual bool is_read_enabled() const = 0;
    [[nodiscard]] virtual bool is_write_enabled() const = 0;

    [[nodiscard]] constexpr virtual bool is_connected() const noexcept = 0;

    // What the transport reports about the connection; empty by default.
    [[nodiscard]] virtual tr_peer_transport_stat transport_stats() const
    {
        return {};
    }

    // Asks to be woken for reading only once this many bytes have arrived.
    // A hint: sockets that can't wait for a byte count ignore it.
    virtual void set_read_low_watermark(size_t /*n_bytes*/)
    {
    }

    void set_read_cb(RWCb cb)
    {
        read_cb_ = std::move(cb);
    }
    void set_write_cb(RWCb cb)
    {
        write_cb_ = std::move(cb);
    }
    void set_error_cb(ErrorCb cb)
    {
        error_cb_ = std::move(cb);
    }

    [[nodiscard]] constexpr auto const& socket_address() const noexcept
    {
        return socket_address_;
    }

    [[nodiscard]] constexpr auto const& address() const noexcept
    {
        return socket_address().address();
    }

    [[nodiscard]] constexpr auto port() const noexcept
    {
        return socket_address().port();
    }

    [[nodiscard]] std::string display_name() const
    {
        return socket_address().display_name();
    }

    [[nodiscard]] constexpr virtual tr_transport_protocol type() const noexcept = 0;

    [[nodiscard]] constexpr auto is_utp() const noexcept
    {
        return type() == tr_transport_protocol::UTP;
    }

    [[nodiscard]] constexpr auto is_tcp() const noexcept
    {
        return type() == tr_transport_protocol::TCP;
    }

    [[nodiscard]] static bool limit_reached(tr_session const* session) noexcept;

    // How many peer sockets are open, those of handshakes included.
    [[nodiscard]] static size_t open_count() noexcept
    {
        return n_open_sockets.load();
    }

protected:
    explicit tr_peer_socket(tr_socket_address const& socket_address);

    static auto constexpr MaxWriteIov = size_t{ 16U };

    // Packs non-empty spans from `bufs` into `out` up to `max_bytes` total.
    // Precondition: `bufs` contains at least one non-empty span, `!out.empty()`, and `max_bytes > 0`.
    template<typename Iov, size_t Extent, typename MakeIov>
    [[nodiscard]] static size_t pack_iovecs(
        OutBufs const bufs,
        std::span<Iov, Extent> const out,
        size_t const max_bytes,
        MakeIov make_iov) noexcept
    {
        TR_ASSERT(!std::empty(out));
        TR_ASSERT(max_bytes > 0U);
        auto n_iov = size_t{};
        auto total = size_t{};
        for (auto const buf : bufs) {
            if (std::empty(buf)) {
                continue;
            }
            auto const room = max_bytes - total;
            if (room == 0U || n_iov == std::size(out)) {
                break;
            }
            auto const len = std::min(std::size(buf), room);
            out[n_iov++] = make_iov(std::data(buf), len);
            total += len;
        }
        TR_ASSERT(n_iov > 0U);
        return n_iov;
    }

    [[nodiscard]] virtual size_t try_read_impl(InBuf& buf, size_t n_bytes, tr_error* error) = 0;
    // Precondition: `!bufs.empty() && !bufs.front().empty()`.
    [[nodiscard]] virtual size_t try_write_impl(OutBufs bufs, tr_error* error) = 0;

    void read_cb() const
    {
        if (read_cb_) {
            read_cb_();
        }
    }
    void write_cb() const
    {
        if (write_cb_) {
            write_cb_();
        }
    }
    void error_cb(tr_error const& error) const
    {
        if (error_cb_) {
            error_cb_(error);
        }
    }

    tr_socket_address socket_address_;

    RWCb read_cb_;
    RWCb write_cb_;
    ErrorCb error_cb_;

private:
    static inline std::atomic<size_t> n_open_sockets = {};
};
