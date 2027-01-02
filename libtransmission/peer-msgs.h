// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <array>
#include <atomic>
#include <cstddef> // for size_t
#include <ctime> // for time_t
#include <memory>
#include <optional>
#include <utility> // std::pair

#include "libtransmission/bep55-holepunch.h"
#include "libtransmission/net.h" // tr_socket_address
#include "libtransmission/peer-common.h" // for tr_peer
#include "libtransmission/shared-string.h"
#include "libtransmission/types.h"

class tr_peerIo;
class tr_peerMsgs;
class tr_peer_info;
struct tr_torrent;

/**
 * @addtogroup peers Peers
 * @{
 */

using tr_peer_callback_bt = void (*)(tr_peerMsgs* peer, tr_peer_event const& event, void* client_data);

class tr_peerMsgs : public tr_peer
{
public:
    tr_peerMsgs(
        tr_torrent const& tor,
        std::shared_ptr<tr_peer_info> peer_info_in,
        tr_peer_id_t peer_id,
        bool connection_is_encrypted,
        bool connection_is_incoming,
        bool connection_is_utp);

    ~tr_peerMsgs() override;

    tr_peerMsgs(tr_peerMsgs const&) = delete;
    tr_peerMsgs(tr_peerMsgs&&) = delete;
    tr_peerMsgs& operator=(tr_peerMsgs const&) = delete;
    tr_peerMsgs& operator=(tr_peerMsgs&&) = delete;

    [[nodiscard]] static auto size() noexcept
    {
        return n_peers.load();
    }

    [[nodiscard]] constexpr auto client_is_choked() const noexcept
    {
        return client_is_choked_;
    }

    [[nodiscard]] constexpr auto client_is_interested() const noexcept
    {
        return client_is_interested_;
    }

    [[nodiscard]] constexpr auto peer_is_choked() const noexcept
    {
        return peer_is_choked_;
    }

    [[nodiscard]] constexpr auto peer_is_interested() const noexcept
    {
        return peer_is_interested_;
    }

    [[nodiscard]] constexpr auto is_encrypted() const noexcept
    {
        return connection_is_encrypted_;
    }

    [[nodiscard]] constexpr auto is_incoming_connection() const noexcept
    {
        return connection_is_incoming_;
    }

    [[nodiscard]] constexpr auto is_utp_connection() const noexcept
    {
        return connection_is_utp_;
    }

    [[nodiscard]] constexpr auto const& user_agent() const noexcept
    {
        return user_agent_;
    }

    [[nodiscard]] constexpr auto const& peer_id() const noexcept
    {
        return peer_id_;
    }

    [[nodiscard]] constexpr auto is_active(tr_direction direction) const noexcept
    {
        return is_active_[static_cast<uint8_t>(direction)];
    }

    [[nodiscard]] constexpr auto is_disconnecting() const noexcept
    {
        return is_disconnecting_;
    }

    constexpr void disconnect_soon() noexcept
    {
        is_disconnecting_ = true;
    }

    [[nodiscard]] virtual tr_socket_address socket_address() const = 0;

    // What the connection's transport reports about it.
    [[nodiscard]] virtual tr_peer_transport_stat transport_stats() const = 0;

    // Ignored while the choke is locked, so a peer is not choked and unchoked in quick succession.
    virtual void set_choke(bool peer_is_choked) = 0;
    [[nodiscard]] virtual bool is_choke_locked() const = 0;

    // Unchokes a new peer before it says whether it's interested, which saves it a round trip.
    virtual void unchoke_early() = 0;

    // Whether the peer counts toward the upload slot limit: it's unchoked, and it's interested or,
    // after unchoke_early(), may be about to say so. Other unchoked peers use no slot, and
    // neither do upload-only peers: they don't download, and a rechoke chokes them.
    // Nor does a peer that has stopped requesting.
    [[nodiscard]] virtual bool holds_upload_slot() const noexcept = 0;

    // how long since the peer connected, got or sent piece data, or had a new reason to request some
    [[nodiscard]] virtual time_t idle_secs(time_t now) const noexcept = 0;

    virtual void set_interested(bool client_is_interested) = 0;

    virtual void pulse() = 0;

    // how many blocks could we request from this peer right now?
    [[nodiscard]] virtual std::pair<size_t, tr_desired_reqs_reason> max_available_reqs() const = 0;

    // see the `tr_peer_stat` fields `desired_reqs_to_peer` and `reqq`
    [[nodiscard]] virtual size_t desired_request_count() const noexcept = 0;
    [[nodiscard]] virtual tr_desired_reqs_reason desired_request_reason() const noexcept = 0;
    [[nodiscard]] virtual std::optional<size_t> peer_reqq() const noexcept = 0;

    virtual void on_torrent_got_metainfo() = 0;

    virtual void on_piece_completed(tr_piece_index_t) = 0;

    // Tells the peer that we lost a piece we had announced (BEP 54), unless it already knows.
    virtual void on_piece_lost(tr_piece_index_t piece) = 0;

    // Tells the peer whether we're upload-only (BEP 21), unless it already knows.
    virtual void send_upload_only() = 0;

    [[nodiscard]] virtual bool can_ut_pex() const noexcept = 0;
    [[nodiscard]] virtual bool can_ut_holepunch() const noexcept = 0;
    virtual void send_ut_holepunch(
        bep55::MsgType msg_type,
        tr_socket_address const& addr,
        bep55::ErrorCode err_code = bep55::ErrNonError) = 0;

    [[nodiscard]] static std::shared_ptr<tr_peerMsgs> create(
        tr_torrent& torrent,
        std::shared_ptr<tr_peer_info> peer_info,
        std::shared_ptr<tr_peerIo> io,
        tr_peer_id_t peer_id,
        tr_peer_callback_bt callback,
        void* callback_data);

protected:
    constexpr void set_client_choked(bool val) noexcept
    {
        client_is_choked_ = val;
    }

    constexpr void set_client_interested(bool val) noexcept
    {
        client_is_interested_ = val;
    }

    constexpr void set_peer_choked(bool val) noexcept
    {
        peer_is_choked_ = val;
    }

    constexpr void set_peer_interested(bool val) noexcept
    {
        peer_is_interested_ = val;
    }

    constexpr void set_active(tr_direction direction, bool active) noexcept
    {
        is_active_[static_cast<uint8_t>(direction)] = active;
    }

    void set_user_agent(tr::shared_string val) noexcept
    {
        user_agent_ = std::move(val);
    }

public:
    std::shared_ptr<tr_peer_info> const peer_info;

private:
    static inline auto n_peers = std::atomic<size_t>{};

    // What software the peer is running.
    // Derived from the `v` string in LTEP's handshake dictionary, when available.
    tr::shared_string user_agent_;

    tr_peer_id_t const peer_id_;

    bool const connection_is_encrypted_;
    bool const connection_is_incoming_;
    bool const connection_is_utp_;

    std::array<bool, 2> is_active_ = {};

    // whether or not the peer is choking us.
    bool client_is_choked_ = true;

    // whether or not we've indicated to the peer that we would download from them if unchoked
    bool client_is_interested_ = false;

    // whether or not we've choked this peer
    bool peer_is_choked_ = true;

    // whether or not the peer has indicated it will download from us
    bool peer_is_interested_ = false;

    // whether or not we should free this peer soon.
    bool is_disconnecting_ = false;
};

/* @} */
