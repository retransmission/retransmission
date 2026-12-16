// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <atomic>
#include <cstddef> // size_t
#include <functional>
#include <string>
#include <utility> // for std::make_pair()

#include "libtransmission/constants.h"
#include "libtransmission/net.h"
#include "libtransmission/tr-buffer.h"
#include "libtransmission/types.h"

struct UTPSocket;
struct tr_session;

class tr_peer_socket
{
public:
    // The buffer size for incoming & outgoing peer messages.
    // Starts off with enough capacity to read a single BT Piece message,
    // but has a 5x GrowthFactor so that it can quickly grow.
    using PeerBuffer = tr::StackBuffer<TrBlockSize + 16U, std::byte, std::ratio<5, 1>>;

    using InBuf = tr::BufferWriter<std::byte>;
    using OutBuf = tr::BufferReader<std::byte>;

    using RWCb = std::function<void()>;
    using ErrorCb = std::function<void(tr_error const&)>;

    tr_peer_socket(tr_peer_socket&& s) noexcept = delete;
    tr_peer_socket(tr_peer_socket const&) = delete;
    tr_peer_socket& operator=(tr_peer_socket&& s) noexcept = delete;
    tr_peer_socket& operator=(tr_peer_socket const&) = delete;
    virtual ~tr_peer_socket();

    [[nodiscard]] size_t try_read(InBuf& buf, size_t max, tr_error* error);
    [[nodiscard]] size_t try_write(OutBuf& buf, size_t max, tr_error* error);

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

    // What the session trace records about a µTP connection beyond transport_stats().
    // All -1 for other transports.
    struct UtpTrace {
        // Receive window with nothing buffered.
        int64_t rcvbuf = -1;
        int64_t mtu_ceiling = -1;
        // Where the sending side's time went.
        int64_t cwnd_limited_ms = -1;
        int64_t rwnd_limited_ms = -1;
        int64_t app_limited_ms = -1;
        // Congestion window cuts: how many were for loss, and the bytes cut for
        // loss and for queuing delay.
        int64_t loss_cuts = -1;
        int64_t loss_cut_bytes = -1;
        int64_t delay_cut_bytes = -1;
        // Packets that arrived more than once.
        int64_t duplicates_received = -1;
    };

    [[nodiscard]] virtual UtpTrace utp_trace() const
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

    [[nodiscard]] virtual size_t try_read_impl(InBuf& buf, size_t n_bytes, tr_error* error) = 0;
    [[nodiscard]] virtual size_t try_write_impl(OutBuf& buf, size_t n_bytes, tr_error* error) = 0;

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
