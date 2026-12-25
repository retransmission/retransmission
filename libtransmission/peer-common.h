// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <array>
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint32_t, uint64_t
#include <string>

#include "libtransmission/bitfield.h"
#include "libtransmission/block-info.h"
#include "libtransmission/history.h"
#include "libtransmission/net.h" // tr_port
#include "libtransmission/types.h"

/**
 * @addtogroup peers Peers
 * @{
 */

class BlockRequesterCounts;
class tr_swarm;
struct tr_peer;
struct tr_session;
struct tr_torrent;

// --- Peer Publish / Subscribe

class tr_peer_event
{
    [[nodiscard]] constexpr static auto BlockEvent(tr_block_info const& block_info, tr_block_index_t block) noexcept
    {
        auto const loc = block_info.block_loc(block);
        auto event = tr_peer_event{};
        event.pieceIndex = loc.piece;
        event.offset = loc.piece_offset;
        event.length = block_info.block_size(block);
        return event;
    }

public:
    enum class Type : uint8_t {
        // Unless otherwise specified, all events are for BT peers only
        ClientGotBlock, // applies to webseed too
        ClientGotChoke,
        ClientGotPieceData, // applies to webseed too
        ClientGotAllowedFast,
        ClientGotSuggest,
        ClientGotPort,
        ClientGotRej, // applies to webseed too
        ClientGotBitfield,
        ClientGotHave,
        ClientGotHaveAll,
        ClientGotHaveNone,
        ClientGotInterested,
        ClientGotNotInterested,
        ClientGotUploadOnly,
        ClientSentCancel,
        ClientSentPieceData,
        ClientSentRequest,
        ClientStaleBitfield,
        Error, // generic
    };

    Type type = Type::Error;

    tr_bitfield* bitfield = nullptr; // for GotBitfield
    uint32_t pieceIndex = 0; // for GotBlock, GotHave, Cancel, Allowed, Suggest
    uint32_t offset = 0; // for GotBlock
    uint32_t length = 0; // for GotBlock, GotPieceData
    int err = 0; // errno for GotError
    tr_port port; // for GotPort

    [[nodiscard]] constexpr static auto GotBlock(tr_block_info const& block_info, tr_block_index_t block) noexcept
    {
        auto event = BlockEvent(block_info, block);
        event.type = Type::ClientGotBlock;
        return event;
    }

    [[nodiscard]] constexpr static auto GotAllowedFast(tr_piece_index_t piece) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotAllowedFast;
        event.pieceIndex = piece;
        return event;
    }

    [[nodiscard]] constexpr static auto GotBitfield(tr_bitfield* bitfield) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotBitfield;
        event.bitfield = bitfield;
        return event;
    }

    [[nodiscard]] constexpr static auto GotChoke() noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotChoke;
        return event;
    }

    [[nodiscard]] constexpr static auto GotHave(tr_piece_index_t piece) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotHave;
        event.pieceIndex = piece;
        return event;
    }

    [[nodiscard]] constexpr static auto GotHaveAll() noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotHaveAll;
        return event;
    }

    [[nodiscard]] constexpr static auto GotHaveNone() noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotHaveNone;
        return event;
    }

    [[nodiscard]] constexpr static auto GotInterested() noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotInterested;
        return event;
    }

    [[nodiscard]] constexpr static auto GotNotInterested() noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotNotInterested;
        return event;
    }

    [[nodiscard]] constexpr static auto GotPieceData(uint32_t length) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotPieceData;
        event.length = length;
        return event;
    }

    [[nodiscard]] constexpr static auto GotPort(tr_port port) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotPort;
        event.port = port;
        return event;
    }

    [[nodiscard]] constexpr static auto GotRejected(tr_block_info const& block_info, tr_block_index_t block) noexcept
    {
        auto event = BlockEvent(block_info, block);
        event.type = Type::ClientGotRej;
        return event;
    }

    [[nodiscard]] constexpr static auto GotSuggest(tr_piece_index_t piece) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotSuggest;
        event.pieceIndex = piece;
        return event;
    }

    [[nodiscard]] constexpr static auto GotUploadOnly() noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientGotUploadOnly;
        return event;
    }

    [[nodiscard]] constexpr static auto SentCancel(tr_block_info const& block_info, tr_block_index_t block) noexcept
    {
        auto event = BlockEvent(block_info, block);
        event.type = Type::ClientSentCancel;
        return event;
    }

    [[nodiscard]] constexpr static auto SentPieceData(uint32_t length) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientSentPieceData;
        event.length = length;
        return event;
    }

    [[nodiscard]] constexpr static auto SentRequest(tr_block_info const& block_info, tr_block_span_t block_span) noexcept
    {
        auto const loc_begin = block_info.block_loc(block_span.begin);
        auto const loc_end = block_info.block_loc(block_span.end);
        auto event = tr_peer_event{};
        event.type = Type::ClientSentRequest;
        event.pieceIndex = loc_begin.piece;
        event.offset = loc_begin.piece_offset;
        event.length = loc_end.byte - loc_begin.byte;
        return event;
    }

    [[nodiscard]] constexpr static auto StaleBitfield(tr_bitfield* bitfield) noexcept
    {
        auto event = tr_peer_event{};
        event.type = Type::ClientStaleBitfield;
        event.bitfield = bitfield;
        return event;
    }
};

using tr_peer_callback_generic = void (*)(tr_peer* peer, tr_peer_event const& event, void* client_data);

/**
 * State information about a connected peer.
 *
 * @see tr_peer_info
 * @see tr_peerMsgs
 */
struct tr_peer {
    using Speed = tr::Values::Speed;

    explicit tr_peer(tr_torrent const& tor);
    tr_peer(tr_peer const&) = delete;
    tr_peer(tr_peer&&) = delete;
    tr_peer& operator=(tr_peer const&) = delete;
    tr_peer& operator=(tr_peer&&) = delete;
    virtual ~tr_peer();

    [[nodiscard]] virtual Speed get_piece_speed(uint64_t now, tr_direction direction) const = 0;

    [[nodiscard]] bool has_piece(tr_piece_index_t piece) const noexcept
    {
        return has().test(piece);
    }

    [[nodiscard]] bool is_seed() const noexcept
    {
        return has().has_all();
    }

    [[nodiscard]] virtual std::string display_name() const = 0;

    [[nodiscard]] virtual tr_bitfield const& has() const noexcept = 0;

    // requests that have been made but haven't been fulfilled yet
    [[nodiscard]] virtual size_t active_req_count(tr_direction) const noexcept = 0;

    virtual void request_blocks(tr_block_span_t const* block_spans, size_t n_spans) = 0;

    // Request blocks up to the desired count, if we may download from this peer.
    virtual void request_more_blocks() = 0;

    virtual void maybe_cancel_block_request(tr_block_index_t /*block*/)
    {
    }

    // A block this peer should not be offered right now even though its own
    // active_requests bit for it is already clear, e.g. a block it just
    // rejected, before that rejection has propagated to the wishlist.
    [[nodiscard]] virtual bool is_refill_excluded(tr_block_index_t /*block*/) const noexcept
    {
        return false;
    }

    // Whether a request sent to this peer can be cancelled again. Endgame
    // duplicates rely on cancelling the losing copy, so only such peers get them.
    [[nodiscard]] virtual bool can_cancel_requests() const noexcept
    {
        return true;
    }

    virtual void ban() = 0;

    tr_session* const session;

    tr_swarm* const swarm;

    [[nodiscard]] constexpr tr_bitfield const& active_requests() const noexcept
    {
        return active_requests_;
    }

    void set_active_requests(tr_block_span_t span);
    void unset_active_request(tr_block_index_t block);
    void clear_active_requests() noexcept;

    // Count this peer's active requests in `counts` from now on, or stop
    // counting them with nullptr. The swarm owns `counts` and must clear it
    // here before the peer leaves the swarm.
    void set_requester_counts(BlockRequesterCounts* counts);

    /// The following fields are only to be used in peer-mgr.cc.
    /// TODO(ckerr): refactor them out of `tr_peer`

    // whether or not this peer sent us any given block
    tr_bitfield blame;

    // how many bad pieces this piece has contributed to
    uint8_t strikes = 0;

    tr_recentHistory<size_t> bytes_sent_to_client;
    tr_recentHistory<size_t> bytes_sent_to_peer;

    // The count of senders that last counted this peer, and its rate then. Its request share
    // weighs that rate against the total of the same count, not a newer rate against an older total.
    uint64_t sender_count_id = 0U;
    uint64_t sender_rate_byps = 0U;

private:
    tr_bitfield active_requests_;

    BlockRequesterCounts* requester_counts_ = nullptr;
};

// ---

struct tr_swarm_stats {
    std::array<uint16_t, 2> active_peer_count;
    uint16_t active_webseed_count;
    // connected peers
    uint16_t peer_count;
    // connected peers by peer source
    std::array<uint16_t, TR_PEER_FROM_N_TYPES> peer_from_count;
    // known peers by peer source
    std::array<uint16_t, TR_PEER_FROM_N_TYPES> known_peer_from_count;
};

[[nodiscard]] tr_swarm_stats tr_swarmGetStats(tr_swarm const* swarm);

/** @} */
