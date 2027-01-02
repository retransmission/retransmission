// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <bitset>
#include <cerrno> // ECANCELED
#include <cstddef>
#include <cstdint> // uint8_t, uint32_t, int64_t
#include <cstring> // std::memcpy
#include <ctime>
#include <deque>
#include <functional> // std::greater
#include <iterator>
#include <list>
#include <memory> // std::unique_ptr
#include <optional>
#include <queue>
#include <ranges>
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <small/set.hpp>
#include <small/vector.hpp>

#include "libtransmission/bep55-holepunch.h"
#include "libtransmission/bitfield.h"
#include "libtransmission/block-data.h"
#include "libtransmission/block-info.h"
#include "libtransmission/clients.h"
#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/local-data.h"
#include "libtransmission/log.h"
#include "libtransmission/macros.h"
#include "libtransmission/peer-common.h"
#include "libtransmission/peer-io.h"
#include "libtransmission/peer-mgr.h"
#include "libtransmission/peer-msgs.h"
#include "libtransmission/profile.h"
#include "libtransmission/quark.h"
#include "libtransmission/session.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/timer.h"
#include "libtransmission/torrent-magnet.h"
#include "libtransmission/torrent.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-buffer.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h"
#include "libtransmission/variant.h"
#include "libtransmission/version.h"

struct tr_error;

using namespace std::literals;

namespace
{
// initial capacity is big enough to hold a BtPeerMsgs::Piece message
using MessageBuffer = tr::StackBuffer<TrBlockSize + 16U, std::byte, std::ratio<5, 1>>;
using MessageReader = tr::BufferReader<std::byte>;
using MessageWriter = tr::BufferWriter<std::byte>;

// these values are hardcoded by various BEPs as noted
namespace BtPeerMsgs
{
// https://www.bittorrent.org/beps/bep_0003.html#peer-messages
auto constexpr Choke = uint8_t{ 0 };
auto constexpr Unchoke = uint8_t{ 1 };
auto constexpr Interested = uint8_t{ 2 };
auto constexpr NotInterested = uint8_t{ 3 };
auto constexpr Have = uint8_t{ 4 };
auto constexpr Bitfield = uint8_t{ 5 };
auto constexpr Request = uint8_t{ 6 };
auto constexpr Piece = uint8_t{ 7 };
auto constexpr Cancel = uint8_t{ 8 };

// https://www.bittorrent.org/beps/bep_0005.html#bittorrent-protocol-extension
auto constexpr DhtPort = uint8_t{ 9 };

// https://www.bittorrent.org/beps/bep_0006.html
auto constexpr FextSuggest = uint8_t{ 13 };
auto constexpr FextHaveAll = uint8_t{ 14 };
auto constexpr FextHaveNone = uint8_t{ 15 };
auto constexpr FextReject = uint8_t{ 16 };
auto constexpr FextAllowedFast = uint8_t{ 17 };

// https://www.bittorrent.org/beps/bep_0010.html
// see also LtepMessageIds below
auto constexpr Ltep = uint8_t{ 20 };

[[nodiscard]] constexpr std::string_view debug_name(uint8_t type) noexcept
{
    switch (type) {
    case Bitfield:
        return "bitfield"sv;
    case Cancel:
        return "cancel"sv;
    case Choke:
        return "choke"sv;
    case FextAllowedFast:
        return "fext-allow-fast"sv;
    case FextHaveAll:
        return "fext-have-all"sv;
    case FextHaveNone:
        return "fext-have-none"sv;
    case FextReject:
        return "fext-reject"sv;
    case FextSuggest:
        return "fext-suggest"sv;
    case Have:
        return "have"sv;
    case Interested:
        return "interested"sv;
    case Ltep:
        return "ltep"sv;
    case NotInterested:
        return "not-interested"sv;
    case Piece:
        return "piece"sv;
    case DhtPort:
        return "dht-port"sv;
    case Request:
        return "request"sv;
    case Unchoke:
        return "unchoke"sv;
    default:
        return "unknown"sv;
    }
}

// messages that only a peer that advertised BEP 6 support may send
[[nodiscard]] constexpr bool needs_fext(uint8_t const type) noexcept
{
    switch (type) {
    case FextSuggest:
    case FextHaveAll:
    case FextHaveNone:
    case FextReject:
    case FextAllowedFast:
        return true;
    default:
        return false;
    }
}

} // namespace BtPeerMsgs

namespace LtepMessages
{

// https://www.bittorrent.org/beps/bep_0010.html
auto constexpr Handshake = uint8_t{ 0 };

} // namespace LtepMessages

// https://www.bittorrent.org/beps/bep_0010.html
// Client-defined extension message IDs that we tell peers about
// in the LTEP handshake and will respond to when sent in an LTEP
// message.
enum LtepMessageIds : uint8_t {
    // we support peer exchange (bep 11)
    // https://www.bittorrent.org/beps/bep_0011.html
    UT_PEX_ID = 1,

    // we support holepunch (bep 55)
    // https://www.bittorrent.org/beps/bep_0055.html
    UT_HOLEPUNCH_ID = bep55::LtepExtensionId,

    // we support sending metadata files (bep 9)
    // https://www.bittorrent.org/beps/bep_0009.html
    // see also MetadataMsgType below
    UT_METADATA_ID = 3,

    // we support upload_only updates: a one-byte payload, 0 or 1.
    // Not in a BEP, but libtorrent and BiglyBT send them.
    UPLOAD_ONLY_ID = 4,

    // we support being told that a peer lost a piece (bep 54)
    // https://www.bittorrent.org/beps/bep_0054.html
    LT_DONTHAVE_ID = 5,
};

// https://www.bittorrent.org/beps/bep_0009.html
namespace MetadataMsgType
{

auto constexpr Request = 0;
auto constexpr Data = 1;
auto constexpr Reject = 2;

} // namespace MetadataMsgType

// Arbitrary upper size limit to avoid memory exhaustion attacks.
auto constexpr MaxIncomingMsgBytes = size_t{ 4U * 1024U * 1024U };

auto constexpr MinChokePeriodSec = time_t{ 10 };

// How long a peer that was unchoked early may hold its upload slot before it says that it's interested.
// Peers say so a round trip after our bitfield. This allows for a slow link and a lost packet.
auto constexpr MaxInterestWaitSecs = time_t{ 3 };
static_assert(MaxInterestWaitSecs < MinChokePeriodSec);

// How long an unchoked, interested peer may go without requesting before we take it to want nothing.
// The idle purge waits longer than this, so that it doesn't close the peer first and forget why.
auto constexpr WantsNothingSecs = time_t{ 60 };

// idle seconds before we send a keepalive
auto constexpr KeepaliveIntervalSecs = time_t{ 100 };

auto constexpr MetadataReqQ = size_t{ 64U };

// most metadata requests a peer can leave unanswered
auto constexpr MaxClientMetadataRequests = size_t{ 2U };

auto constexpr PeerReqQDefault = 500U;

// when we're making requests from another peer,
// batch them together to send enough requests to
// meet our bandwidth goals for the next N seconds
auto constexpr RequestBufSecs = time_t{ 10 };

// ---

auto constexpr MaxPexPeerCount = size_t{ 50U };

// https://www.bittorrent.org/beps/bep_0011.html
// Peers should send PEX at most once a minute. A slow connection can deliver a few at once.
auto constexpr MaxPexMessagesPerPeriod = size_t{ 6U };
auto constexpr PexMessagesPeriodSecs = time_t{ 60 };

// ---

struct peer_request {
    uint32_t index = 0;
    uint32_t offset = 0;
    uint32_t length = 0;

    [[nodiscard]] auto constexpr operator==(peer_request const& that) const noexcept
    {
        return this->index == that.index && this->offset == that.offset && this->length == that.length;
    }

    // <index><begin><length>, the payload of Request, Cancel and FextReject
    [[nodiscard]] static auto from_payload(MessageReader& payload)
    {
        auto req = peer_request{};
        req.index = payload.to_uint32();
        req.offset = payload.to_uint32();
        req.length = payload.to_uint32();
        return req;
    }

    [[nodiscard]] static auto from_block(tr_torrent const& tor, tr_block_index_t block) noexcept
    {
        auto const loc = tor.block_loc(block);
        return peer_request{ .index = loc.piece, .offset = loc.piece_offset, .length = tor.block_size(block) };
    }
};

// ---

/* this is raw, unchanged data from the peer regarding
 * the current message that it's sending us. */
struct tr_incoming {
    std::optional<uint32_t> length; // the full message payload length. Includes the +1 for id length
    std::optional<uint8_t> id; // the protocol message, e.g. BtPeerMsgs::Piece
    MessageBuffer payload;

    struct incoming_piece_data {
        incoming_piece_data(tr_block_index_t block_in, uint32_t block_size)
            : block{ block_in }
            , buf{ std::make_unique<tr::LocalData::BlockData>() }
            , block_size_{ block_size }
        {
            buf->resize(block_size);
        }

        [[nodiscard]] bool add_span(size_t begin, size_t end)
        {
            if (begin > end || end > block_size_) {
                return false;
            }

            for (; begin < end; ++begin) {
                have_.set(begin);
            }

            return true;
        }

        [[nodiscard]] auto has_all() const noexcept
        {
            return have_.count() >= block_size_;
        }

        tr_block_index_t const block;
        std::unique_ptr<tr::LocalData::BlockData> buf;

    private:
        std::bitset<TrBlockSize> have_;
        uint32_t const block_size_;
    };

    // Blocks arriving in more than one Piece message, oldest first.
    // A peer sends a block's parts back to back, so one that still waits
    // for parts while newer blocks arrive was most likely abandoned.
    // Starting one more than MaxPartialBlocks drops the oldest.
    static constexpr auto MaxPartialBlocks = size_t{ 8U };
    std::list<incoming_piece_data> blocks;

    // The block of a Piece message that carries one whole block. Its bytes are read
    // here instead of into `payload`, which then holds only <index><begin>.
    std::unique_ptr<tr::LocalData::BlockData> block;
};

#define myLogMacro(msgs, level, text) \
    do { \
        if (tr_logLevelIsActive(level)) { \
            tr_logAddMessage( \
                __FILE__, \
                __LINE__, \
                (level), \
                fmt::format("{:s} [{:s}]: {:s}", (msgs)->display_name(), (msgs)->user_agent().sv(), text), \
                (msgs)->tor_.name()); \
        } \
    } while (0)

#define logdbg(msgs, text) myLogMacro(msgs, TR_LOG_DEBUG, text)
#define logtrace(msgs, text) myLogMacro(msgs, TR_LOG_TRACE, text)
#define logwarn(msgs, text) myLogMacro(msgs, TR_LOG_WARN, text)

using ReadResult = std::pair<ReadState, size_t /*n_piece_data_bytes_read*/>;

/**
 * Low-level communication state information about a connected peer.
 *
 * This structure remembers the low-level protocol states that we're
 * in with this peer, such as active requests, pex messages, and so on.
 * Its fields are all private to peer-msgs.c.
 *
 * Data not directly involved with sending & receiving messages is
 * stored in tr_peer, where it can be accessed by both peermsgs and
 * the peer manager.
 *
 * @see tr_peer
 * @see tr_peer_info
 */
class tr_peerMsgsImpl final
    : public tr_peerMsgs
    , public std::enable_shared_from_this<tr_peerMsgsImpl>
{
public:
    tr_peerMsgsImpl(
        tr_torrent& torrent_in,
        std::shared_ptr<tr_peer_info> peer_info_in,
        std::shared_ptr<tr_peerIo> io_in,
        tr_peer_id_t peer_id,
        tr_peer_callback_bt callback,
        void* callback_data)
        : tr_peerMsgs{ torrent_in,           std::move(peer_info_in), peer_id, io_in->is_encrypted(),
                       io_in->is_incoming(), io_in->is_utp() }
        , tor_{ torrent_in }
        , io_{ std::move(io_in) }
        , have_{ torrent_in.piece_count() }
        , callback_{ callback }
        , callback_data_{ callback_data }
    {
        if (io_->supports_ltep()) {
            send_ltep_handshake();
        }

        protocol_send_bitfield();

        if (session->allowsDHT() && io_->supports_dht()) {
            protocol_send_dht_port(session->udpPort());
        }

        io_->set_callbacks(can_read, did_write, got_error, this);
        update_desired_request_count();

        update_active();
    }

    tr_peerMsgsImpl(tr_peerMsgsImpl&&) = delete;
    tr_peerMsgsImpl(tr_peerMsgsImpl const&) = delete;
    tr_peerMsgsImpl& operator=(tr_peerMsgsImpl&&) = delete;
    tr_peerMsgsImpl& operator=(tr_peerMsgsImpl const&) = delete;

    // NOLINTNEXTLINE(bugprone-exception-escape): logging throws
    ~tr_peerMsgsImpl() override
    {
        set_active(tr_direction::Up, false);
        set_active(tr_direction::Down, false);

        logtrace(this, "in ~tr_peerMsgsImpl");
        if (io_) {
            io_->clear();
        }
    }

    // ---

    [[nodiscard]] Speed get_piece_speed(uint64_t now, tr_direction dir) const override
    {
        return io_->get_piece_speed(now, dir);
    }

    [[nodiscard]] size_t active_req_count(tr_direction dir) const noexcept override
    {
        switch (dir) {
        case tr_direction::ClientToPeer: // requests we sent
            return active_requests().count();

        case tr_direction::PeerToClient: // requests they sent
            return std::size(peer_requested_) + std::size(reading_);

        default:
            TR_ASSERT(0);
            return {};
        }
    }

    [[nodiscard]] tr_socket_address socket_address() const override
    {
        return io_->socket_address();
    }

    [[nodiscard]] tr_peer_transport_stat transport_stats() const override
    {
        return io_->transport_stats();
    }

    [[nodiscard]] std::string display_name() const override
    {
        return socket_address().display_name();
    }

    [[nodiscard]] tr_bitfield const& has() const noexcept override
    {
        return have_;
    }

    // ---

    void ban() override
    {
        peer_info->ban();
        disconnect_soon();
    }

    void on_torrent_got_metainfo() override
    {
        // A peer may not be interesting to us anymore after
        // sending us metadata, so do a status update
        update_active();

        TR_ASSERT(tor_.has_metainfo());

        // Torrent piece count was not known before this point,
        // and this sets the bitfield size to the piece count.
        if (!have_.init_size(tor_.piece_count())) {
            auto const peer_bitfield_bytes = tr_bytes_needed(have_.size());
            auto const actual_bitfield_bytes = tr_bytes_needed(tor_.piece_count());
            if (peer_bitfield_bytes != actual_bitfield_bytes) {
                logdbg(
                    this,
                    fmt::format(
                        "peer sent bitfield with {} bytes, but a valid bitfield should take {} bytes, disconnecting",
                        peer_bitfield_bytes,
                        actual_bitfield_bytes));
                disconnect_soon();
                return;
            }

            [[maybe_unused]] auto const shrink_to_res = have_.shrink_to(tor_.piece_count());
            TR_ASSERT(shrink_to_res);
        }

        // Neither init_size() nor shrink_to() can turn "have all" off, so writing
        // `false` here could only discard what an earlier connection told us.
        if (is_seed()) {
            peer_info->set_seed();
        }
    }

    // Forgets a request that won't be answered, so that its block is offered to peers again.
    void release_request(tr_block_index_t const block)
    {
        if (active_requests().test(block)) {
            unset_active_request(block);
            publish(tr_peer_event::GotRejected(tor_.block_info(), block));
        }
    }

    void cancel_block_request(tr_block_index_t block)
    {
        release_request(block);
        protocol_send_cancel(peer_request::from_block(tor_, block));
    }

    void maybe_cancel_block_request(tr_block_index_t block) override
    {
        if (active_requests().test(block)) {
            cancel_block_request(block);
        }
    }

    void set_choke(bool peer_is_choked) override
    {
        if (is_choke_locked()) {
            logtrace(this, fmt::format("Not changing choke to {} to avoid fibrillation", peer_is_choked));
        } else if (this->peer_is_choked() != peer_is_choked) {
            set_peer_choked(peer_is_choked);

            // https://www.bittorrent.org/beps/bep_0006.html#reject-request
            // A peer SHOULD choke first and then reject requests so that
            // the peer receiving the choke does not re-request the pieces.
            protocol_send_choke(peer_is_choked);
            choke_changed_at_ = tr_time();
            if (peer_is_choked) {
                reject_all_requests();
            } else {
                peer_wanted_data_at_ = choke_changed_at_;
            }

            update_active(tr_direction::ClientToPeer);
        }
    }

    [[nodiscard]] bool is_choke_locked() const override
    {
        return choke_changed_at_ > tr_time() - MinChokePeriodSec;
    }

    void unchoke_early() override
    {
        set_choke(false);
        is_awaiting_interest_ = !peer_is_choked() && !peer_is_interested();
    }

    [[nodiscard]] bool holds_upload_slot() const noexcept override
    {
        return !peer_is_choked() && !peer_info->is_upload_only() && (peer_is_interested() || is_awaiting_interest_) &&
            !wants_nothing(tr_time());
    }

    [[nodiscard]] time_t idle_secs(time_t const now) const noexcept override
    {
        return now - std::max(peer_info->latest_piece_data_time(), peer_wanted_data_at_);
    }

    void pulse() override;

    void request_more_blocks() override
    {
        update_desired_request_count();
        maybe_send_block_requests();
    }

    [[nodiscard]] size_t max_available_reqs() const override;

    void on_piece_completed(tr_piece_index_t piece) override
    {
        client_lost_pieces_.erase(piece);
        protocol_send_have(piece);

        // it may be the only piece that the peer still wants
        if (tor_.left_until_done() == 0U) {
            peer_wanted_data_at_ = tr_time();
        }
    }

    void on_piece_lost(tr_piece_index_t const piece) override
    {
        if (client_lost_pieces_.insert(piece).second) {
            protocol_send_dont_have(piece);
        }
    }

    void send_upload_only() override
    {
        if (auto const upload_only = tor_.is_done(); upload_only_id_ != 0U && client_sent_upload_only_ != upload_only) {
            client_sent_upload_only_ = upload_only;
            protocol_send_message(BtPeerMsgs::Ltep, upload_only_id_, static_cast<uint8_t>(upload_only));
        }
    }

    void set_interested(bool interested) override
    {
        if (client_is_interested() != interested) {
            set_client_interested(interested);
            protocol_send_interest(interested);
            update_active(tr_direction::PeerToClient);

            // make sure this is after we send the "interested" msg
            update_desired_request_count();
            maybe_send_block_requests();
        }
    }

    // ---

    void request_blocks(tr_block_span_t const* block_spans, size_t n_spans) override
    {
        TR_ASSERT(tor_.client_can_download());
        TR_ASSERT(client_is_interested());
        TR_ASSERT(!client_is_choked());

        auto const timeout = tr_time() + RequestTimeoutSecs;
        for (auto const *span = block_spans, *span_end = span + n_spans; span != span_end; ++span) {
            auto const [block_begin, block_end] = *span;
            for (auto block = block_begin; block < block_end; ++block) {
                // In endgame, the block's other requester let go of it.
                if (active_requests().test(block)) {
                    continue;
                }

                // Note that requests can't cross over a piece boundary.
                // So if a piece isn't evenly divisible by the block size,
                // we need to split our block request info per-piece chunks.
                auto const byte_begin = tor_.block_loc(block).byte;
                auto const block_size = tor_.block_size(block);
                auto const byte_end = byte_begin + block_size;
                for (auto offset = byte_begin; offset < byte_end;) {
                    auto const loc = tor_.byte_loc(offset);
                    auto const left_in_block = block_size - loc.block_offset;
                    auto const left_in_piece = tor_.piece_size(loc.piece) - loc.piece_offset;
                    auto const req_len = std::min(left_in_block, left_in_piece);
                    protocol_send_request({ .index = loc.piece, .offset = loc.piece_offset, .length = req_len });
                    offset += req_len;
                }

                request_timeouts_.emplace_back(block, timeout);
            }

            set_active_requests({ .begin = block_begin, .end = block_end });
            publish(tr_peer_event::SentRequest(tor_.block_info(), *span));
        }

        io_->bandwidth().honor_parent_limits(tr_direction::Down, true);
    }

    void update_active()
    {
        update_active(tr_direction::ClientToPeer);
        update_active(tr_direction::PeerToClient);
    }

    void update_active(tr_direction direction)
    {
        set_active(direction, calculate_active(direction));
    }

    [[nodiscard]] bool calculate_active(tr_direction direction) const
    {
        if (direction == tr_direction::ClientToPeer) {
            return peer_is_interested() && !peer_is_choked();
        }

        // tr_direction::PeerToClient

        if (!tor_.has_metainfo()) {
            return true;
        }

        auto const active = client_is_interested() && !client_is_choked();
        TR_ASSERT(!active || !tor_.is_done());
        return active;
    }

    [[nodiscard]] bool can_ut_pex() const noexcept override
    {
        return tor_.allows_pex() && ut_pex_id_ != 0U;
    }

    [[nodiscard]] bool can_ut_holepunch() const noexcept override
    {
        return tor_.allows_holepunch() && ut_holepunch_id_ != 0U;
    }

    void send_ut_holepunch(bep55::MsgType const msg_type, tr_socket_address const& addr, bep55::ErrorCode const err_code)
        override
    {
        auto payload = tr::StackBuffer<bep55::PayloadFullIPv6>{};
        if (can_ut_holepunch() && bep55::encode(payload, msg_type, addr, err_code)) {
            protocol_send_message(BtPeerMsgs::Ltep, ut_holepunch_id_, payload);
            if (msg_type == bep55::MsgRendezvous) {
                auto const now = tr_time();
                prune_rendezvous_sent(now);
                rendezvous_sent_.push_back({ .target = addr, .sent_at = now });
            }
        }
    }

private:
    // ---

    [[nodiscard]] bool is_valid_request(peer_request const& req) const;

    // Whether we have the piece and the peer hasn't been told otherwise.
    [[nodiscard]] bool can_upload_piece(tr_piece_index_t const piece) const
    {
        return tor_.has_piece(piece) && !client_lost_pieces_.contains(piece);
    }

    void reject_all_requests()
    {
        if (auto const must_send_rej = io_->supports_fext(); must_send_rej) {
            std::ranges::for_each(peer_requested_, [this](peer_request const& req) { protocol_send_reject(req); });
            std::ranges::for_each(reading_, [this](peer_request const& req) { protocol_send_reject(req); });
        }

        // In-flight reads will find their request gone and drop their data.
        peer_requested_.clear();
        reading_.clear();
    }

    // Whether the peer makes no use of its unchoke:
    // it says that it's interested, but it requests nothing and we owe it nothing.
    [[nodiscard]] bool wants_nothing(time_t const now) const noexcept
    {
        return is_active(tr_direction::ClientToPeer) && now - peer_wanted_data_at_ >= WantsNothingSecs &&
            active_req_count(tr_direction::PeerToClient) == 0U && !io_->has_piece_data_to_write();
    }

    [[nodiscard]] bool can_add_request_from_peer(peer_request const& req);

    void on_peer_cancelled_request(peer_request const& req)
    {
        // bep6: "Even when a request is cancelled, the peer receiving the
        // cancel should respond with either the corresponding reject or the
        // corresponding piece".
        //
        // We drop the request either way, so a reject is the only answer
        // we can still send.
        auto const queued = std::ranges::find(peer_requested_, req);
        if (queued != std::ranges::end(peer_requested_)) {
            peer_requested_.erase(queued);
        } else if (auto const reading = std::ranges::find(reading_, req); reading != std::ranges::end(reading_)) {
            reading_.erase(reading);
        } else {
            return;
        }

        if (io_->supports_fext()) {
            protocol_send_reject(req);
        }
    }

    void on_peer_made_request(peer_request const& req)
    {
        if (can_add_request_from_peer(req)) {
            peer_requested_.emplace_back(req);
            peer_wanted_data_at_ = tr_time();
            peer_info->on_wanted_something();

            fill_output_buffer(tr_time(), tr_time_msec());
        } else if (io_->supports_fext()) {
            protocol_send_reject(req);
        }
    }

    void update_desired_request_count()
    {
        desired_request_count_ = max_available_reqs();
    }

    void maybe_send_block_requests();

    void check_request_timeout(time_t now);
    void check_interest_wait(time_t now);

    [[nodiscard]] constexpr auto client_reqq() const noexcept
    {
        return session->reqq();
    }

    // ---

    [[nodiscard]] constexpr bool can_xfer_metadata() const noexcept
    {
        return tor_.is_public() && ut_metadata_id_ != 0U;
    }

    [[nodiscard]] std::optional<int64_t> pop_next_metadata_request()
    {
        auto& reqs = peer_requested_metadata_pieces_;

        if (std::empty(reqs)) {
            return {};
        }

        auto next = reqs.front();
        reqs.pop();
        return next;
    }

    // forgets one of our requests for `piece`; false if we made none
    bool forget_client_metadata_request(int64_t const piece) noexcept
    {
        auto& reqs = client_requested_metadata_pieces_;
        auto const iter = std::ranges::find(reqs, piece);
        if (iter == std::ranges::end(reqs)) {
            return false;
        }

        reqs.erase(iter);
        return true;
    }

    void maybe_send_metadata_requests(time_t now);
    [[nodiscard]] size_t add_next_metadata_piece();
    [[nodiscard]] bool start_next_read(uint64_t now_msec);
    void on_upload_read(peer_request const& req, tr_error const& error, std::span<uint8_t const> data);

    [[nodiscard]] size_t fill_output_buffer_impl(time_t now_sec, uint64_t now_msec);
    void fill_output_buffer(time_t now_sec, uint64_t now_msec)
    {
        auto const was_filling = std::exchange(filling_, true);
        while (fill_output_buffer_impl(now_sec, now_msec) != 0U) {
        }
        filling_ = was_filling;
    }

    // Refills once, after the session thread's current event.
    // Reads finish in batches, and one refill serves the batch.
    // The socket takes piece data inside tr_bandwidth::phase_one(), whose
    // loop a refill made there would keep going while the disk keeps up.
    void refill_soon()
    {
        if (filling_ || std::exchange(refill_queued_, true)) {
            return;
        }

        session->queue_session_thread([weak = weak_from_this()] {
            if (auto const self = weak.lock(); self) {
                auto const lock = self->session->unique_lock();
                self->refill_queued_ = false;
                self->fill_output_buffer(tr_time(), tr_time_msec());
            }
        });
    }

    // ---

    void send_ltep_handshake();
    void parse_ltep_handshake(MessageReader& payload);
    void parse_ut_metadata(MessageReader& payload_in);
    void parse_ut_pex(MessageReader& payload);
    void parse_ut_holepunch(MessageReader& payload);
    void parse_upload_only(MessageReader& payload);
    void parse_lt_donthave(MessageReader& payload);
    void parse_ltep(MessageReader& payload);

    void prune_rendezvous_sent(time_t now) noexcept;

    // BEP 55: whether a connect to `target` answers a rendezvous we sent this peer, which it uses up
    [[nodiscard]] bool take_rendezvous_answer(tr_socket_address const& target, time_t now) noexcept;

    // BEP 55: whether this peer may have us dial one more endpoint of its choosing
    [[nodiscard]] bool take_holepunch_connect(time_t now) noexcept;

    void send_ut_pex();

    [[nodiscard]] bool client_got_block(std::unique_ptr<tr::LocalData::BlockData> block_data, tr_block_index_t block);
    // `block_data` holds the block if can_read_impl() read it there instead of into `payload`.
    [[nodiscard]] ReadResult read_piece_data(MessageReader& payload, std::unique_ptr<tr::LocalData::BlockData> block_data = {});

    // Whether a Piece message with this <index><begin> carries one whole block of `len` bytes.
    [[nodiscard]] bool is_whole_block(MessageReader const& piece_header, size_t len) const;

    // Bytes still to arrive before the incoming block message is whole, or 1 if no block is incoming.
    [[nodiscard]] size_t bytes_left_in_block(tr_peerIo const& io) const noexcept;

    // Precondition: `payload` is a complete message body whose length
    // can_read_impl() has already accepted for `id`.
    [[nodiscard]] ReadResult process_peer_message(uint8_t id, MessageReader& payload);

    // ---

    size_t protocol_send_keepalive() const; // NOLINT(modernize-use-nodiscard)
    size_t protocol_send_piece(peer_request const& req, std::span<uint8_t const> data) const; // NOLINT(modernize-use-nodiscard)

    template<typename... Args>
    size_t protocol_send_message(uint8_t type, Args const&... args) const;

    size_t protocol_send_reject(peer_request const& req) const // NOLINT(modernize-use-nodiscard)
    {
        TR_ASSERT(io_->supports_fext());
        return protocol_send_message(BtPeerMsgs::FextReject, req.index, req.offset, req.length);
    }

    size_t protocol_send_cancel(peer_request const& req) const // NOLINT(modernize-use-nodiscard)
    {
        return protocol_send_message(BtPeerMsgs::Cancel, req.index, req.offset, req.length);
    }

    size_t protocol_send_request(peer_request const& req) const // NOLINT(modernize-use-nodiscard)
    {
        TR_ASSERT(is_valid_request(req));
        return protocol_send_message(BtPeerMsgs::Request, req.index, req.offset, req.length);
    }

    size_t protocol_send_dht_port(tr_port const port) const // NOLINT(modernize-use-nodiscard)
    {
        return protocol_send_message(BtPeerMsgs::DhtPort, port.host());
    }

    size_t protocol_send_have(tr_piece_index_t const index) const // NOLINT(modernize-use-nodiscard)
    {
        static_assert(sizeof(tr_piece_index_t) == sizeof(uint32_t));
        return protocol_send_message(BtPeerMsgs::Have, index);
    }

    void protocol_send_dont_have(tr_piece_index_t const index) const
    {
        if (lt_donthave_id_ != 0U) {
            protocol_send_message(BtPeerMsgs::Ltep, lt_donthave_id_, index);
        }
    }

    size_t protocol_send_choke(bool const choke) const // NOLINT(modernize-use-nodiscard)
    {
        return protocol_send_message(choke ? BtPeerMsgs::Choke : BtPeerMsgs::Unchoke);
    }

    void protocol_send_interest(bool const b) const
    {
        protocol_send_message(b ? BtPeerMsgs::Interested : BtPeerMsgs::NotInterested);
    }

    void protocol_send_bitfield();

    // ---

    void publish(tr_peer_event const& peer_event)
    {
        if (callback_ != nullptr) {
            (*callback_)(this, peer_event, callback_data_);
        }
    }

    void set_peer_upload_only(bool const upload_only)
    {
        auto const was_upload_only = peer_info->is_upload_only();
        peer_info->set_upload_only(upload_only);
        if (peer_info->is_upload_only() != was_upload_only) {
            publish(tr_peer_event::GotUploadOnly());
        }
    }

    // Call before changing `have_`: the handler reads has().
    void publish_stale_bitfield()
    {
        if (!have_.has_none()) {
            publish(tr_peer_event::StaleBitfield(&have_));
        }
    }

    // ---

    [[nodiscard]] ReadResult can_read_impl(tr_peerIo* io);

    static void did_write(tr_peerIo* /*io*/, size_t bytes_written, bool was_piece_data, void* vmsgs);
    static ReadState can_read(tr_peerIo* io, void* vmsgs, size_t* piece);
    static void got_error(tr_peerIo* /*io*/, tr_error const& /*error*/, void* vmsgs);

    // ---

    bool client_sent_ltep_handshake_ = false;
    bool peer_sent_ltep_handshake_ = false;

    // what we last told the peer about being upload-only
    bool client_sent_upload_only_ = false;

    size_t desired_request_count_ = 0;

    uint8_t ut_pex_id_ = 0;
    uint8_t ut_metadata_id_ = 0;
    uint8_t ut_holepunch_id_ = 0;
    uint8_t upload_only_id_ = 0;
    uint8_t lt_donthave_id_ = 0;

    // BEP 55: the rendezvous we sent this peer
    struct SentRendezvous {
        tr_socket_address target;
        time_t sent_at;
    };
    std::vector<SentRendezvous> rendezvous_sent_;

    // BEP 55: the unsolicited connects this peer sent since `holepunch_connects_since_`
    time_t holepunch_connects_since_ = 0;
    uint8_t n_holepunch_connects_ = 0U;

    tr_torrent& tor_;

    std::shared_ptr<tr_peerIo> const io_;

    // requests from this peer that we haven't started reading yet
    std::deque<peer_request> peer_requested_;

    // requests from this peer whose read, or the check of whose piece,
    // is in flight. A completion looks for its request here. If it's
    // gone, the request was cancelled or rejected, so the data is dropped.
    std::vector<peer_request> reading_;

    // bytes of the reads and checks in flight for this peer, counting
    // those whose requests were cancelled since. Their buffers still
    // exist, so they still count against the cap.
    size_t n_bytes_reading_ = 0U;

    // true while fill_output_buffer() runs
    bool filling_ = false;

    // true from when refill_soon() queues a refill until it runs
    bool refill_queued_ = false;

    std::array<std::vector<tr_pex>, NUM_TR_AF_INET_TYPES> pex_;

    // when the peer's latest PEX messages came, oldest first
    std::array<time_t, MaxPexMessagesPerPeriod> pex_received_at_ = {};

    std::queue<int64_t> peer_requested_metadata_pieces_;

    // metadata pieces we requested from this peer and it hasn't answered
    std::vector<int64_t> client_requested_metadata_pieces_;

    // the metadata size this peer announced, or 0 (BEP 9)
    int64_t metadata_size_ = 0;

    // when we last wrote to the peer, starting with the handshake
    time_t client_sent_at_ = tr_time();

    time_t choke_changed_at_ = 0;

    // when the peer connected, or last had a new reason to request, requested, or was sent piece data
    time_t peer_wanted_data_at_ = tr_time();

    // set by unchoke_early() until the peer answers or runs out of time
    bool is_awaiting_interest_ = false;

    std::vector<std::pair<tr_block_index_t, time_t>> request_timeouts_;

    tr_incoming incoming_ = {};

    // if the peer supports the Extension Protocol in BEP 10 and
    // supplied a reqq argument, it's stored here.
    std::optional<size_t> peer_reqq_;

    std::unique_ptr<tr::Timer> pex_timer_;

    tr_bitfield have_;

    // Pieces that we lost, or couldn't read for this peer, since we last announced them to it.
    // The torrent may still have those that couldn't be read.
    small::set<tr_piece_index_t> client_lost_pieces_;

    tr_peer_callback_bt const callback_;
    void* const callback_data_;

    // seconds between periodic send_ut_pex() calls
    static auto constexpr SendPexInterval = 90s;

    // how many seconds we expect the next piece block to arrive
    static auto constexpr RequestTimeoutSecs = time_t{ 25 };

    // BEP 55: how long a relay has to answer our rendezvous with a connect
    static auto constexpr RendezvousAnswerSecs = time_t{ 30 };

    // BEP 55: how many endpoints of its choosing a peer can have us dial per period
    static auto constexpr MaxHolepunchConnectsPerPeriod = uint8_t{ 4U };
    static auto constexpr HolepunchConnectsPeriodSecs = time_t{ 60 };
};

// ---

[[nodiscard]] constexpr bool is_message_length_correct(tr_torrent const& tor, uint8_t const id, uint32_t const len) noexcept
{
    switch (id) {
    case BtPeerMsgs::Choke:
    case BtPeerMsgs::Unchoke:
    case BtPeerMsgs::Interested:
    case BtPeerMsgs::NotInterested:
    case BtPeerMsgs::FextHaveAll:
    case BtPeerMsgs::FextHaveNone:
        return len == sizeof(id);

    case BtPeerMsgs::Have:
    case BtPeerMsgs::FextSuggest:
    case BtPeerMsgs::FextAllowedFast:
        return len == sizeof(id) + sizeof(uint32_t /*piece*/);

    case BtPeerMsgs::Bitfield:
        if (tor.has_metainfo()) {
            return len == sizeof(id) + tr_bytes_needed(tor.piece_count());
        }
        break;

    case BtPeerMsgs::Request:
    case BtPeerMsgs::Cancel:
    case BtPeerMsgs::FextReject:
        return len == sizeof(id) + sizeof(uint32_t /*piece*/) + sizeof(uint32_t /*offset*/) + sizeof(uint32_t /*length*/);

    case BtPeerMsgs::Piece:
        {
            auto constexpr HeaderLen = sizeof(id) + sizeof(uint32_t /*piece*/) + sizeof(uint32_t /*offset*/);
            return len >= HeaderLen && len <= HeaderLen + TrBlockSize;
        }

    case BtPeerMsgs::DhtPort:
        return len == sizeof(id) + sizeof(uint16_t /*port*/);

    case BtPeerMsgs::Ltep:
        if (len < sizeof(id) + sizeof(uint8_t /*ltep_msgid*/)) {
            return false;
        }
        break;

    default: // unrecognized message
        return false;
    }

    // IMPORTANT: Any branches with no upper bound checks MUST NOT
    // return early in order for program execution to reach this line.
    // N.B. Every caller ensures len >= sizeof(id), so we don't need
    // to check that here.
    return len <= MaxIncomingMsgBytes;
}

namespace protocol_send_message_helpers
{
[[nodiscard]] constexpr auto get_param_length(uint8_t param) noexcept
{
    return sizeof(param);
}

[[nodiscard]] constexpr auto get_param_length(uint16_t param) noexcept
{
    return sizeof(param);
}

[[nodiscard]] constexpr auto get_param_length(uint32_t param) noexcept
{
    return sizeof(param);
}

template<typename T>
[[nodiscard]] constexpr auto get_param_length(T const& param) noexcept
{
    return std::size(param);
}

// ---

void add_param(MessageWriter& buffer, uint8_t param) noexcept
{
    buffer.add_uint8(param);
}

void add_param(MessageWriter& buffer, uint16_t param) noexcept
{
    buffer.add_uint16(param);
}

void add_param(MessageWriter& buffer, uint32_t param) noexcept
{
    buffer.add_uint32(param);
}

template<typename T>
void add_param(MessageWriter& buffer, T const& param) noexcept
{
    buffer.add(param);
}

// ---

[[nodiscard]] std::string log_param(uint8_t param)
{
    return fmt::format(" {:d}", static_cast<int>(param));
}

[[nodiscard]] std::string log_param(uint16_t param)
{
    return fmt::format(" {:d}", static_cast<int>(param));
}

[[nodiscard]] std::string log_param(uint32_t param)
{
    return fmt::format(" {:d}", static_cast<int>(param));
}

template<typename T>
[[nodiscard]] std::string log_param(T const& /*unused*/)
{
    return " []";
}

template<typename... Args>
[[nodiscard]] std::string build_log_message(uint8_t type, Args const&... args)
{
    auto text = fmt::format("sending '{:s}'", BtPeerMsgs::debug_name(type));
    (text.append(log_param(args)), ...);
    return text;
}

template<typename... Args>
size_t build_peer_message(MessageWriter& out, uint8_t type, Args const&... args)
{
    // NOLINTNEXTLINE(misc-const-correctness): https://github.com/llvm/llvm-project/issues/235460
    auto msg_len = sizeof(type);
    ((msg_len += get_param_length(args)), ...);
    out.add_uint32(msg_len);
    out.add_uint8(type);
    (add_param(out, args), ...);

    return msg_len;
}
} // namespace protocol_send_message_helpers

template<typename... Args>
size_t tr_peerMsgsImpl::protocol_send_message(uint8_t type, Args const&... args) const
{
    using namespace protocol_send_message_helpers;

    TR_ASSERT(type != BtPeerMsgs::Piece);
    logtrace(this, build_log_message(type, args...));

    auto out = MessageBuffer{};
    [[maybe_unused]] auto const msg_len = build_peer_message(out, type, args...);
    TR_ASSERT(is_message_length_correct(tor_, type, msg_len));
    auto const n_bytes_added = std::size(out);
    // Every completed piece queues a HAVE for every peer, and nothing waits on one,
    // so HAVEs ride along with the next flush instead of each scheduling their own.
    io_->write(out, false, type == BtPeerMsgs::Have ? tr_peerIo::Flush::WithNext : tr_peerIo::Flush::Soon);
    return n_bytes_added;
}

size_t tr_peerMsgsImpl::protocol_send_piece(peer_request const& req, std::span<uint8_t const> const data) const
{
    using namespace protocol_send_message_helpers;

    logtrace(this, build_log_message(BtPeerMsgs::Piece, req.index, req.offset, data));

    auto const msg_len = static_cast<uint32_t>(sizeof(BtPeerMsgs::Piece) + sizeof(req.index) + sizeof(req.offset) + req.length);
    TR_ASSERT(is_message_length_correct(tor_, BtPeerMsgs::Piece, msg_len));

    auto header = tr::StackBuffer<16U, std::byte>{};
    header.add_uint32(msg_len);
    header.add_uint8(BtPeerMsgs::Piece);
    header.add_uint32(req.index);
    header.add_uint32(req.offset);

    auto const n_bytes_added = std::size(header) + req.length;
    io_->write_bytes(std::data(header), std::size(header), true, tr_peerIo::Flush::WithNext);
    io_->write_bytes(std::data(data), req.length, true, tr_peerIo::Flush::Soon);
    return n_bytes_added;
}

void tr_peerMsgsImpl::protocol_send_bitfield()
{
    bool const fext = io_->supports_fext();

    if (fext && tor_.has_all()) {
        protocol_send_message(BtPeerMsgs::FextHaveAll);
    } else if (fext && tor_.has_none()) {
        protocol_send_message(BtPeerMsgs::FextHaveNone);
    } else if (!tor_.has_none()) {
        // https://www.bittorrent.org/beps/bep_0003.html#peer-messages
        // Downloaders which don't have anything yet may skip the 'bitfield' message.
        protocol_send_message(BtPeerMsgs::Bitfield, tor_.create_piece_bitfield());
    }
}

size_t tr_peerMsgsImpl::protocol_send_keepalive() const
{
    logtrace(this, "sending 'keepalive'");

    auto out = MessageBuffer{};
    out.add_uint32(0);

    auto const n_bytes_added = std::size(out);
    io_->write(out, false);
    return n_bytes_added;
}

// ---

void tr_peerMsgsImpl::parse_ltep(MessageReader& payload)
{
    TR_ASSERT(!std::empty(payload));

    auto const ltep_msgid = payload.to_uint8();

    if (ltep_msgid == LtepMessages::Handshake) {
        auto const is_first_handshake = !peer_sent_ltep_handshake_;
        parse_ltep_handshake(payload);

        // The peer most likely supports LTEP, so send our LTEP handshake in
        // case we haven't yet. Usually we would have sent our LTEP handshake
        // by this point, unless the peer didn't set the "extended" bit (20)
        // in the reserved bytes of the BT handshake.
        send_ltep_handshake();

        // our state may have changed since our handshake
        send_upload_only();
        if (is_first_handshake) {
            std::ranges::for_each(client_lost_pieces_, [this](auto const piece) { protocol_send_dont_have(piece); });
        }

        // later handshakes don't restart the PEX schedule
        if (can_ut_pex() && !pex_timer_) {
            pex_timer_ = session->timerMaker().create([this] { send_ut_pex(); });
            pex_timer_->start_repeating(SendPexInterval);
            send_ut_pex();
        }
    } else if (ltep_msgid == UT_PEX_ID) {
        parse_ut_pex(payload);
    } else if (ltep_msgid == UT_METADATA_ID) {
        parse_ut_metadata(payload);
    } else if (ltep_msgid == UT_HOLEPUNCH_ID) {
        parse_ut_holepunch(payload);
    } else if (ltep_msgid == UPLOAD_ONLY_ID) {
        parse_upload_only(payload);
    } else if (ltep_msgid == LT_DONTHAVE_ID) {
        parse_lt_donthave(payload);
    } else {
        logtrace(this, fmt::format("skipping unknown ltep message ({:d})", static_cast<int>(ltep_msgid)));
    }
}

void tr_peerMsgsImpl::parse_ut_pex(MessageReader& payload)
{
    if (!tor_.allows_pex()) {
        if (tor_.is_private()) {
            logwarn(this, "got ut pex in private torrent, rejecting");
        }
        return;
    }

    auto const now = tr_time();
    if (now < pex_received_at_.back()) {
        pex_received_at_ = {}; // the clock went back
    }
    if (now - pex_received_at_.front() < PexMessagesPeriodSecs) {
        logdbg(this, "too many ut_pex messages, disconnecting");
        disconnect_soon();
        return;
    }
    std::ranges::rotate(pex_received_at_, pex_received_at_.begin() + 1);
    pex_received_at_.back() = now;

    auto const var = tr_variant_serde::benc().inplace().parse(payload.to_string_view());
    if (!var) {
        return;
    }

    auto const* const map = var->get_if<tr_variant::Map>();
    if (map == nullptr) {
        return;
    }

    logtrace(this, "got ut pex");

    if (auto const added = map->value_if<std::string_view>(TR_KEY_added)) {
        auto const added_f = map->value_if<std::string_view>(TR_KEY_added_f);
        auto pex = tr_pex::from_compact_ipv4(*added, added_f.value_or(""sv));
        pex.resize(std::min(MaxPexPeerCount, std::size(pex)));
        tr_peerMgrAddPex(&tor_, TR_PEER_FROM_PEX, pex);
        tr_peerMgrRecordPexIntroducers(&tor_, io_->socket_address(), pex);
    }

    if (auto const added = map->value_if<std::string_view>(TR_KEY_added6)) {
        auto const added_f = map->value_if<std::string_view>(TR_KEY_added6_f);
        auto pex = tr_pex::from_compact_ipv6(*added, added_f.value_or(""sv));
        pex.resize(std::min(MaxPexPeerCount, std::size(pex)));
        tr_peerMgrAddPex(&tor_, TR_PEER_FROM_PEX, pex);
        tr_peerMgrRecordPexIntroducers(&tor_, io_->socket_address(), pex);
    }
}

[[nodiscard]] constexpr std::string_view get_bep55_error_name(uint32_t const c) noexcept
{
    switch (c) {
    case bep55::ErrNoSuchPeer:
        return "NoSuchPeer";
    case bep55::ErrNotConnected:
        return "NotConnected";
    case bep55::ErrNoSupport:
        return "NoSupport";
    case bep55::ErrNoSelf:
        return "NoSelf";
    default:
        return "Unknown";
    }
}

// is_global_unicast() counts unique local IPv6 addresses as global
[[nodiscard]] bool is_public(tr_address const& address) noexcept
{
    return address.is_global_unicast() && !address.is_ipv6_unique_local();
}

void tr_peerMsgsImpl::prune_rendezvous_sent(time_t const now) noexcept
{
    // a clock that went back expires them too
    std::erase_if(rendezvous_sent_, [now](SentRendezvous const& sent) {
        return now < sent.sent_at || now - sent.sent_at >= RendezvousAnswerSecs;
    });
}

bool tr_peerMsgsImpl::take_rendezvous_answer(tr_socket_address const& target, time_t const now) noexcept
{
    prune_rendezvous_sent(now);

    auto const iter = std::ranges::find(rendezvous_sent_, target, &SentRendezvous::target);
    if (iter == std::end(rendezvous_sent_)) {
        return false;
    }

    rendezvous_sent_.erase(iter);
    return true;
}

bool tr_peerMsgsImpl::take_holepunch_connect(time_t const now) noexcept
{
    // a clock that went back starts a new period too
    if (now < holepunch_connects_since_ || now - holepunch_connects_since_ >= HolepunchConnectsPeriodSecs) {
        holepunch_connects_since_ = now;
        n_holepunch_connects_ = 0U;
    }

    if (n_holepunch_connects_ >= MaxHolepunchConnectsPerPeriod) {
        return false;
    }

    ++n_holepunch_connects_;
    return true;
}

void tr_peerMsgsImpl::parse_ut_holepunch(MessageReader& payload)
{
    if (!can_ut_holepunch()) {
        return;
    }

    auto const msg = bep55::decode(payload);
    if (!msg) {
        logdbg(this, "got malformed ut_holepunch message");
        return;
    }

    switch (msg->msg_type) {
    case bep55::MsgRendezvous:
        logdbg(
            this,
            fmt::format("got ut_holepunch rendezvous from {} -> {}", io_->display_name(), msg->socket_address.display_name()));
        tr_peerMgrHandleHolepunchRendezvous(&tor_, *this, msg->socket_address);
        break;

    case bep55::MsgConnect:
        {
            auto const& target = msg->socket_address;
            logdbg(this, fmt::format("got ut_holepunch connect from {} -> {}", io_->display_name(), target.display_name()));

            // a peer on our network would reach a public relay from our public address
            if (is_public(io_->address()) && !is_public(target.address())) {
                logdbg(this, "ignoring ut_holepunch connect to a non-public address from a public peer");
                break;
            }

            auto const now = tr_time();
            auto const unsolicited = !take_rendezvous_answer(target, now);
            if (unsolicited && !take_holepunch_connect(now)) {
                logdbg(this, "too many ut_holepunch connects from this peer, ignoring");
                break;
            }

            tr_peerMgrConnectHolepunch(&tor_, target, unsolicited);
            break;
        }

    case bep55::MsgError:
        // Intentionally dropping MsgError instead of failing the peer to prevent
        // spoofing attacks. Failed attempts will naturally clean themselves up via
        // standard connection timeouts. Matches libtorrent behavior.
        logdbg(
            this,
            fmt::format(
                "got ut_holepunch error {} ({}) from {}",
                msg->err_code,
                get_bep55_error_name(msg->err_code),
                io_->display_name()));
        break;

    default:
        logdbg(this, fmt::format("got unknown ut_holepunch message type {:d}", static_cast<int>(msg->msg_type)));
        break;
    }
}

void tr_peerMsgsImpl::parse_upload_only(MessageReader& payload)
{
    if (auto const n_bytes = std::size(payload); n_bytes != sizeof(uint8_t)) {
        logdbg(this, fmt::format("got upload_only message with {:d} bytes, ignoring", n_bytes));
        return;
    }

    set_peer_upload_only(payload.to_uint8() != 0U);
}

void tr_peerMsgsImpl::parse_lt_donthave(MessageReader& payload)
{
    if (auto const n_bytes = std::size(payload); n_bytes != sizeof(uint32_t)) {
        logdbg(this, fmt::format("got lt_donthave message with {:d} bytes, ignoring", n_bytes));
        return;
    }

    auto const piece = payload.to_uint32();
    logtrace(this, fmt::format("got lt_donthave: {:d}", piece));

    // False if the piece doesn't exist or the peer already lacked it.
    // A "have all" from before the metainfo can't lose a piece, but we drop
    // that peer when the metainfo arrives, since the torrent stops to verify.
    if (!have_.set(piece, false)) {
        logdbg(this, fmt::format("ignoring lt_donthave: {:d}", piece));
        return;
    }

    peer_info->set_seed(false);

    // https://www.bittorrent.org/beps/bep_0054.html
    // A peer with BEP 6 support rejects each of our requests for the piece.
    // One without it drops them silently, as when it chokes us.
    if (!io_->supports_fext()) {
        for (auto [block, end] = tor_.block_span_for_piece(piece); block < end; ++block) {
            release_request(block);
        }
    }

    publish(tr_peer_event::GotDontHave(piece));

    // make sure this is after publishing event, so that the wishlist
    // will have the latest info when choosing blocks to request
    maybe_send_block_requests();
}

void tr_peerMsgsImpl::send_ut_pex()
{
    if (!can_ut_pex()) {
        return;
    }

    static auto constexpr MaxPexAdded = size_t{ 50U };
    static auto constexpr MaxPexDropped = size_t{ 50U };

    auto map = tr_variant::Map{ 4U };
    auto tmpbuf = small::vector<std::byte, std::max(MaxPexAdded, MaxPexDropped) * tr_socket_address::CompactSockAddrMaxBytes>{};
    for (uint8_t i = 0; i < NUM_TR_AF_INET_TYPES; ++i) {
        static auto constexpr AddedMap = std::array{ TR_KEY_added, TR_KEY_added6 };
        static auto constexpr AddedFMap = std::array{ TR_KEY_added_f, TR_KEY_added6_f };
        static auto constexpr DroppedMap = std::array{ TR_KEY_dropped, TR_KEY_dropped6 };
        auto const ip_type = static_cast<tr_address_type>(i);

        auto& old_pex = pex_[i];
        auto new_pex = tr_peerMgrGetPeers(&tor_, ip_type, TR_PEERS_CONNECTED, MaxPexPeerCount);
        auto added = std::vector<tr_pex>{};
        added.reserve(std::size(new_pex));
        std::ranges::set_difference(new_pex, old_pex, std::back_inserter(added));
        auto dropped = std::vector<tr_pex>{};
        dropped.reserve(std::size(old_pex));
        std::ranges::set_difference(old_pex, new_pex, std::back_inserter(dropped));

        // Some peers give us error messages if we send
        // more than this many peers in a single pex message.
        // https://wiki.theory.org/BitTorrentPeerExchangeConventions
        added.resize(std::min(std::size(added), MaxPexAdded));
        dropped.resize(std::min(std::size(dropped), MaxPexDropped));

        logtrace(
            this,
            fmt::format(
                "pex: old {:s} peer count {:d}, new peer count {:d}, added {:d}, dropped {:d}",
                tr_ip_protocol_to_sv(ip_type),
                std::size(old_pex),
                std::size(new_pex),
                std::size(added),
                std::size(dropped)));

        // if there's nothing to send, then we're done
        if (std::empty(added) && std::empty(dropped)) {
            continue;
        }

        // update msgs
        std::swap(old_pex, new_pex);

        // build the pex payload
        if (!std::empty(added)) {
            // "added"
            tmpbuf.clear();
            tmpbuf.reserve(std::size(added) * tr_socket_address::CompactSockAddrBytes[i]);
            tr_pex::to_compact(std::back_inserter(tmpbuf), added);
            TR_ASSERT(std::size(tmpbuf) == std::size(added) * tr_socket_address::CompactSockAddrBytes[i]);
            map.try_emplace(AddedMap[i], std::string_view{ reinterpret_cast<char*>(std::data(tmpbuf)), std::size(tmpbuf) });

            // "added.f"
            tmpbuf.resize(std::size(added));
            auto* begin = std::data(tmpbuf);
            auto* walk = begin; // NOLINT(misc-const-correctness): TODO https://github.com/llvm/llvm-project/pull/215285
            for (auto const& p : added) {
                *walk++ = std::byte{ p.flags };
            }

            auto const f_len = static_cast<size_t>(walk - begin);
            TR_ASSERT(f_len == std::size(added));
            map.try_emplace(AddedFMap[i], std::string_view{ reinterpret_cast<char*>(begin), f_len });
        }

        if (!std::empty(dropped)) {
            // "dropped"
            tmpbuf.clear();
            tmpbuf.reserve(std::size(dropped) * tr_socket_address::CompactSockAddrBytes[i]);
            tr_pex::to_compact(std::back_inserter(tmpbuf), dropped);
            TR_ASSERT(std::size(tmpbuf) == std::size(dropped) * tr_socket_address::CompactSockAddrBytes[i]);
            map.try_emplace(DroppedMap[i], std::string_view{ reinterpret_cast<char*>(std::data(tmpbuf)), std::size(tmpbuf) });
        }
    }

    protocol_send_message(BtPeerMsgs::Ltep, ut_pex_id_, tr_variant_serde::benc().to_string(tr_variant{ std::move(map) }));
}

void tr_peerMsgsImpl::send_ltep_handshake()
{
    if (client_sent_ltep_handshake_) {
        return;
    }

    logtrace(this, "sending an ltep handshake");
    client_sent_ltep_handshake_ = true;

    /* decide if we want to advertise metadata xfer support (BEP 9) */
    bool const allow_metadata_xfer = tor_.is_public();

    /* decide if we want to advertise pex support */
    bool const allow_pex = tor_.allows_pex();

    /* decide if we want to advertise holepunch support (bep 55) */
    bool const allow_holepunch = tor_.allows_holepunch();

    auto val = tr_variant::Map{ 8U };
    val.try_emplace(TR_KEY_e, session->encryptionMode() != TR_CLEAR_PREFERRED);

    // If connecting to global peer, then use global address
    // Otherwise we are connecting to local peer, use bind address directly
    if (auto const addr = io_->address().is_global_unicast() ? session->global_address(TR_AF_INET) :
                                                               session->bind_address(TR_AF_INET);
        addr && !addr->is_any()) {
        TR_ASSERT(addr->is_ipv4());
        val.try_emplace(
            TR_KEY_ipv4,
            std::string_view{ reinterpret_cast<char const*>(&addr->addr.addr4), sizeof(addr->addr.addr4) });
    }
    if (auto const addr = io_->address().is_global_unicast() ? session->global_address(TR_AF_INET6) :
                                                               session->bind_address(TR_AF_INET6);
        addr && !addr->is_any()) {
        TR_ASSERT(addr->is_ipv6());
        val.try_emplace(
            TR_KEY_ipv6,
            std::string_view{ reinterpret_cast<char const*>(&addr->addr.addr6), sizeof(addr->addr.addr6) });
    }

    // https://www.bittorrent.org/beps/bep_0009.html
    // It also adds "metadata_size" to the handshake message (not the
    // "m" dictionary) specifying an integer value of the number of
    // bytes of the metadata.
    if (auto const info_dict_size = tor_.info_dict_size(); allow_metadata_xfer && tor_.has_metainfo() && info_dict_size > 0) {
        val.try_emplace(TR_KEY_metadata_size, info_dict_size);
    }

    // https://www.bittorrent.org/beps/bep_0010.html
    // Local TCP listen port. Allows each side to learn about the TCP
    // port number of the other side. Note that there is no need for the
    // receiving side of the connection to send this extension message,
    // since its port number is already known.
    val.try_emplace(TR_KEY_p, session->advertisedPeerPort().host());

    // https://www.bittorrent.org/beps/bep_0010.html
    // An integer, the number of outstanding request messages this
    // client supports without dropping any.
    val.try_emplace(TR_KEY_reqq, client_reqq());

    // https://www.bittorrent.org/beps/bep_0010.html
    // A string containing the compact representation of the ip address this peer sees
    // you as. i.e. this is the receiver's external ip address (no port is included).
    // This may be either an IPv4 (4 bytes) or an IPv6 (16 bytes) address.
    {
        auto buf = std::array<std::byte, TrAddrStrlen>{};
        auto const begin = std::data(buf);
        auto const end = io_->address().to_compact(begin);
        auto const len = static_cast<size_t>(end - begin);
        TR_ASSERT(len == tr_address::CompactAddrBytes[0] || len == tr_address::CompactAddrBytes[1]);
        val.try_emplace(TR_KEY_yourip, std::string_view{ reinterpret_cast<char*>(begin), len });
    }

    // https://www.bittorrent.org/beps/bep_0010.html
    // Client name and version (as a utf-8 string). This is a much more
    // reliable way of identifying the client than relying on the
    // peer id encoding.
    val.try_emplace(TR_KEY_v, tr_variant::unmanaged_string(TR_USER_AGENT_NAME " " TR_USER_AGENT_VERSION));

    // https://www.bittorrent.org/beps/bep_0021.html
    // A peer that is a partial seed SHOULD include an extra header in
    // the extension handshake 'upload_only'. Setting the value of this
    // key to 1 indicates that this peer is not interested in downloading
    // anything.
    client_sent_upload_only_ = tor_.is_done();
    val.try_emplace(TR_KEY_upload_only, client_sent_upload_only_);

    auto m = tr_variant::Map{ 5U };
    m.try_emplace(TR_KEY_upload_only, UPLOAD_ONLY_ID);
    m.try_emplace(TR_KEY_lt_donthave, LT_DONTHAVE_ID);

    if (allow_metadata_xfer) {
        m.try_emplace(TR_KEY_ut_metadata, UT_METADATA_ID);
    }

    if (allow_pex) {
        m.try_emplace(TR_KEY_ut_pex, UT_PEX_ID);
    }

    if (allow_holepunch) {
        m.try_emplace(TR_KEY_ut_holepunch, UT_HOLEPUNCH_ID);
    }

    val.try_emplace(TR_KEY_m, std::move(m));

    protocol_send_message(BtPeerMsgs::Ltep, LtepMessages::Handshake, tr_variant_serde::benc().to_string(std::move(val)));
}

void tr_peerMsgsImpl::parse_ltep_handshake(MessageReader& payload)
{
    auto const handshake_sv = payload.to_string_view();

    auto var = tr_variant_serde::benc().inplace().parse(handshake_sv);
    if (!var || !var->holds_alternative<tr_variant::Map>()) {
        logtrace(this, "got ltep handshake, couldn't get dictionary");
        return;
    }

    logtrace(this, fmt::format("got ltep handshake, base64-encoded body: [{:s}]", tr_base64_encode(handshake_sv)));

    if (!io_->supports_ltep()) {
        logwarn(this, "got ltep handshake, but peer did not advertise support in reserved bytes");
    }

    auto const* const map = var->get_if<tr_variant::Map>();
    TR_ASSERT(map != nullptr);

    // does the peer prefer encrypted connections?
    if (auto const e = map->value_if<int64_t>(TR_KEY_e)) {
        peer_info->set_encryption_preferred(*e != 0);
    }

    // check supported messages for utorrent pex
    auto holepunch_supported = false;
    if (auto const* const sub = map->find_if<tr_variant::Map>(TR_KEY_m)) {
        if (tor_.is_public()) {
            if (auto const ut_pex = sub->value_if<uint8_t>(TR_KEY_ut_pex)) {
                ut_pex_id_ = *ut_pex;
                logtrace(this, fmt::format("msgs->ut_pex is {:d}", ut_pex_id_));
            }

            if (auto const ut_metadata = sub->value_if<uint8_t>(TR_KEY_ut_metadata)) {
                ut_metadata_id_ = *ut_metadata;
                logtrace(this, fmt::format("msgs->ut_metadata_id_ is {:d}", ut_metadata_id_));
            }
        }

        if (auto const ut_holepunch = sub->value_if<uint8_t>(TR_KEY_ut_holepunch)) {
            ut_holepunch_id_ = *ut_holepunch;
            holepunch_supported = *ut_holepunch != 0;
        }

        if (auto const upload_only = sub->value_if<uint8_t>(TR_KEY_upload_only)) {
            upload_only_id_ = *upload_only;
        }

        if (auto const lt_donthave = sub->value_if<uint8_t>(TR_KEY_lt_donthave)) {
            lt_donthave_id_ = *lt_donthave;
        }
    }

    if (holepunch_supported) {
        peer_info->set_utp_supported();
    }
    peer_info->set_holepunch_supported(holepunch_supported);

    // look for metainfo size (BEP 9)
    if (can_xfer_metadata()) {
        if (auto const metadata_size = map->value_if<int64_t>(TR_KEY_metadata_size)) {
            if (!tr_metadata_download::is_valid_metadata_size(*metadata_size)) {
                ut_metadata_id_ = 0U;
            } else if (metadata_size_ == 0) {
                // the info dict can't change, so neither can its size
                metadata_size_ = *metadata_size;
            }
        }
    }

    // look for upload_only (BEP 21)
    // Some peers send it only when it's true. After the first handshake,
    // a missing key means no change.
    auto const is_first_handshake = !std::exchange(peer_sent_ltep_handshake_, true);
    if (auto const upload_only = map->value_if<int64_t>(TR_KEY_upload_only); upload_only || is_first_handshake) {
        set_peer_upload_only(upload_only.value_or(0) != 0);
    }

    // https://www.bittorrent.org/beps/bep_0010.html
    // Client name and version (as a utf-8 string). This is a much more
    // reliable way of identifying the client than relying on the
    // peer id encoding.
    if (auto const sv = map->value_if<std::string_view>(TR_KEY_v)) {
        set_user_agent(tr::shared_string{ tr_strv_to_utf8_string(*sv) });
    }

    // https://www.bittorrent.org/beps/bep_0010.html
    // A string containing the compact representation of the ip address
    // this peer sees you as. i.e. this is the receiver's external ip
    // address (no port is included). This may be either an IPv4 (4 bytes)
    // or an IPv6 (16 bytes) address.
    if (auto const sv = map->value_if<std::string_view>(TR_KEY_yourip)) {
        auto const* const bytes = reinterpret_cast<std::byte const*>(std::data(*sv));
        switch (std::size(*sv)) {
        case tr_address::CompactAddrBytes[TR_AF_INET]:
            peer_info->maybe_update_canonical_priority(tr_address::from_compact_ipv4(bytes).first);
            break;
        case tr_address::CompactAddrBytes[TR_AF_INET6]:
            peer_info->maybe_update_canonical_priority(tr_address::from_compact_ipv6(bytes).first);
            break;
        default:
            break;
        }
    }

    /* get peer's listening port */
    if (auto const p = map->value_if<uint16_t>(TR_KEY_p); p && p != 0U) {
        publish(tr_peer_event::GotPort(tr_port::from_host(*p)));
        logtrace(this, fmt::format("peer's port is now {:d}", *p));
    }

    // Like PEX, these give us an address on a peer's say-so.
    // One set per connection is enough.
    if (is_first_handshake && io_->is_incoming() && tor_.allows_pex()) {
        if (auto const addr_compact = map->value_if<std::string_view>(TR_KEY_ipv4);
            addr_compact && std::size(*addr_compact) == tr_address::CompactAddrBytes[TR_AF_INET]) {
            auto pex = tr_pex{ peer_info->listen_socket_address(), peer_info->pex_flags() };
            auto const* const bytes = reinterpret_cast<std::byte const*>(std::data(*addr_compact));
            pex.socket_address.address_ = tr_address::from_compact_ipv4(bytes).first;
            tr_peerMgrAddPex(&tor_, TR_PEER_FROM_LTEP, { &pex, 1 });
        }

        if (auto const addr_compact = map->value_if<std::string_view>(TR_KEY_ipv6);
            addr_compact && std::size(*addr_compact) == tr_address::CompactAddrBytes[TR_AF_INET6]) {
            auto pex = tr_pex{ peer_info->listen_socket_address(), peer_info->pex_flags() };
            auto const* const bytes = reinterpret_cast<std::byte const*>(std::data(*addr_compact));
            pex.socket_address.address_ = tr_address::from_compact_ipv6(bytes).first;
            tr_peerMgrAddPex(&tor_, TR_PEER_FROM_LTEP, { &pex, 1 });
        }
    }

    /* get peer's maximum request queue size */
    if (auto const reqq = map->value_if<size_t>(TR_KEY_reqq); reqq && reqq != 0U) {
        peer_reqq_ = reqq;
    }
}

void tr_peerMsgsImpl::parse_ut_metadata(MessageReader& payload_in)
{
    auto const tmp = payload_in.to_string_view();
    auto const* const msg_end = std::data(tmp) + std::size(tmp);

    auto serde = tr_variant_serde::benc();
    auto const var = serde.inplace().parse(tmp);
    if (!var) {
        auto const base64 = tr_base64_encode(tmp);
        logdbg(this, fmt::format("failed to parse ut_metadata msg: {}", base64));
        return;
    }

    auto const* const map = var->get_if<tr_variant::Map>();
    if (map == nullptr) {
        auto const base64 = tr_base64_encode(tmp);
        logdbg(this, fmt::format("got ut_metadata msg that is not a dict: {}", base64));
        return;
    }

    auto const msg_type = map->value_if<int64_t>(TR_KEY_msg_type).value_or(-1);
    auto const piece = map->value_if<int64_t>(TR_KEY_piece).value_or(-1);
    auto const total_size = map->value_if<int64_t>(TR_KEY_total_size).value_or(0);

    logtrace(this, fmt::format("got ut_metadata msg: type {:d}, piece {:d}, total_size {:d}", msg_type, piece, total_size));
    if (tor_.is_private()) {
        logwarn(this, "got ut metadata in private torrent, rejecting");
    }

    switch (msg_type) {
    case MetadataMsgType::Data:
        // only pieces we asked for, of the size the peer announced
        if (forget_client_metadata_request(piece) && total_size == metadata_size_) {
            tor_.set_metadata_piece(metadata_size_, piece, serde.end(), static_cast<size_t>(msg_end - serde.end()));
        }
        break;

    case MetadataMsgType::Request:
        if (auto& reqs = peer_requested_metadata_pieces_;
            piece >= 0 && tor_.has_metainfo() && can_xfer_metadata() && std::size(reqs) < MetadataReqQ) {
            reqs.push(piece);
        } else {
            // send a rejection message
            auto v = tr_variant::Map{ 2U };
            v.try_emplace(TR_KEY_msg_type, MetadataMsgType::Reject);
            v.try_emplace(TR_KEY_piece, piece);
            protocol_send_message(BtPeerMsgs::Ltep, ut_metadata_id_, serde.to_string(std::move(v)));
        }
        break;

    case MetadataMsgType::Reject:
        forget_client_metadata_request(piece);
        break;

    default:
        break;
    }
}

// ---

ReadResult tr_peerMsgsImpl::process_peer_message(uint8_t const id, MessageReader& payload)
{
    bool const fext = io_->supports_fext();

    logtrace(
        this,
        fmt::format(
            "got peer msg '{:s}' ({:d}) with payload len {:d}",
            BtPeerMsgs::debug_name(id),
            static_cast<int>(id),
            std::size(payload)));

    TR_ASSERT(is_message_length_correct(tor_, id, sizeof(id) + std::size(payload)));

    if (BtPeerMsgs::needs_fext(id) && !fext) {
        logdbg(
            this,
            fmt::format(
                "got a '{:s}' message, but peer did not indicate fast extensions support, disconnecting",
                BtPeerMsgs::debug_name(id)));
        disconnect_soon();
        return { ReadState::Err, {} };
    }

    switch (id) {
    case BtPeerMsgs::Choke:
        set_client_choked(true);

        if (!fext) {
            for (auto const& [block, timeout] : std::exchange(request_timeouts_, {})) {
                release_request(block);
            }
        }

        update_active(tr_direction::PeerToClient);
        update_desired_request_count(); // set desired request count to 0
        break;

    case BtPeerMsgs::Unchoke:
        set_client_choked(false);
        update_active(tr_direction::PeerToClient);
        update_desired_request_count();
        maybe_send_block_requests();
        break;

    case BtPeerMsgs::Interested:
        if (!peer_is_interested()) {
            is_awaiting_interest_ = false;
            if (!peer_is_choked()) {
                // some clients ignore an unchoke that comes before they're interested
                protocol_send_choke(false);
                peer_wanted_data_at_ = tr_time();
            }
            set_peer_interested(true);
            update_active(tr_direction::ClientToPeer);
            if (peer_info->is_seed() && !is_seed()) {
                // It isn't the seed that it was in an earlier connection.
                // A peer that has no pieces may skip its bitfield.
                peer_info->set_seed(false);
                publish(tr_peer_event::GotUploadOnly());
            }
            publish(tr_peer_event::GotInterested());
        }
        break;

    case BtPeerMsgs::NotInterested:
        if (peer_is_interested() || is_awaiting_interest_) {
            is_awaiting_interest_ = false;
            set_peer_interested(false);
            update_active(tr_direction::ClientToPeer);
            publish(tr_peer_event::GotNotInterested());
        }
        break;

    case BtPeerMsgs::Have:
        {
            auto const piece = payload.to_uint32();
            logtrace(this, fmt::format("got Have: {:d}", piece));

            if (tor_.has_metainfo() && piece >= tor_.piece_count()) {
                logdbg(
                    this,
                    fmt::format("got Have: {} but torrent only has {} pieces, disconnecting", piece, tor_.piece_count()));
                disconnect_soon();
                return { ReadState::Err, {} };
            }

            /* a peer can send the same HAVE message twice... */
            if (!have_.test(piece)) {
                have_.set(piece);
                peer_info->set_seed(is_seed());
                publish(tr_peer_event::GotHave(piece));

                // make sure this is after publishing event, so that the wishlist
                // will have the latest info when choosing blocks to request
                maybe_send_block_requests();
            }

            break;
        }

    case BtPeerMsgs::Bitfield:
        publish_stale_bitfield();
        have_ = tr_bitfield{ tor_.has_metainfo() ? tor_.piece_count() : std::size(payload) * 8 };
        {
            [[maybe_unused]] auto const set_raw_res = have_.set_raw(payload);
            TR_ASSERT(set_raw_res);
        }
        peer_info->set_seed(is_seed());
        publish(tr_peer_event::GotBitfield(&have_));

        // make sure these are after publishing event, so that the wishlist
        // will have the latest info when choosing blocks to request
        update_desired_request_count();
        maybe_send_block_requests();
        break;

    case BtPeerMsgs::Request:
        {
            auto const req = peer_request::from_payload(payload);
            logtrace(this, fmt::format("got Request: {:d}:{:d}->{:d}", req.index, req.offset, req.length));
            on_peer_made_request(req);
            break;
        }

    case BtPeerMsgs::Cancel:
        {
            auto const req = peer_request::from_payload(payload);
            logtrace(this, fmt::format("got a Cancel {:d}:{:d}->{:d}", req.index, req.offset, req.length));
            on_peer_cancelled_request(req);
            break;
        }

    case BtPeerMsgs::Piece:
        return read_piece_data(payload);

    case BtPeerMsgs::DhtPort:
        // https://www.bittorrent.org/beps/bep_0005.html
        // Peers supporting the DHT set the last bit of the 8-byte reserved flags
        // exchanged in the BitTorrent protocol handshake. Peer receiving a handshake
        // indicating the remote peer supports the DHT should send a PORT message.
        // It begins with byte 0x09 and has a two byte payload containing the UDP
        // port of the DHT node in network byte order.
        if (auto const dht_port = tr_port::from_host(payload.to_uint16()); !std::empty(dht_port)) {
            session->maybe_add_dht_node(io_->address(), dht_port);
        }
        break;

    case BtPeerMsgs::FextSuggest:
        publish(tr_peer_event::GotSuggest(payload.to_uint32()));
        break;

    case BtPeerMsgs::FextAllowedFast:
        publish(tr_peer_event::GotAllowedFast(payload.to_uint32()));
        break;

    case BtPeerMsgs::FextHaveAll:
        publish_stale_bitfield();
        have_.set_has_all();
        peer_info->set_seed();
        publish(tr_peer_event::GotHaveAll());

        // make sure these are after publishing event, so that the wishlist
        // will have the latest info when choosing blocks to request
        update_desired_request_count();
        maybe_send_block_requests();
        break;

    case BtPeerMsgs::FextHaveNone:
        publish_stale_bitfield();
        have_.set_has_none();
        peer_info->set_seed(false);
        publish(tr_peer_event::GotHaveNone());
        break;

    case BtPeerMsgs::FextReject:
        {
            auto const req = peer_request::from_payload(payload);
            if (auto const block = tor_.piece_loc(req.index, req.offset).block; active_requests().test(block)) {
                unset_active_request(block);

                // Make sure maybe_send_block_requests() is called before removing the request
                // from the wishlist, so that it will choose a block other than the rejected block.
                maybe_send_block_requests();

                publish(tr_peer_event::GotRejected(tor_.block_info(), block));
            }

            break;
        }

    case BtPeerMsgs::Ltep:
        parse_ltep(payload);
        break;

    default:
        logtrace(this, fmt::format("peer sent us an UNKNOWN: {:d}", static_cast<int>(id)));
        break;
    }

    return { ReadState::Now, {} };
}

bool tr_peerMsgsImpl::is_whole_block(MessageReader const& piece_header, size_t const len) const
{
    // as BufferReader::to_uint32(), which would drain the header
    auto const read_uint32 = [&piece_header](size_t const pos) {
        auto val = uint32_t{};
        std::memcpy(&val, std::data(piece_header) + pos, sizeof(val));
        return ntohl(val);
    };

    auto const loc = tor_.piece_loc(read_uint32(0U), read_uint32(sizeof(uint32_t)));
    return loc.block_offset == 0U && len == tor_.block_size(loc.block);
}

ReadResult tr_peerMsgsImpl::read_piece_data(MessageReader& payload, std::unique_ptr<tr::LocalData::BlockData> block_data)
{
    // <index><begin><block>
    auto const piece = payload.to_uint32();
    auto const offset = payload.to_uint32();
    auto const len = block_data ? std::size(*block_data) : std::size(payload);

    auto const loc = tor_.piece_loc(piece, offset);
    auto const block = loc.block;
    auto const block_size = tor_.block_size(block);

    logtrace(this, fmt::format("got {:d} bytes for req {:d}:{:d}->{:d}", len, piece, offset, len));

    // Not a block of this torrent, which has none until its metainfo arrives.
    if (loc.byte >= tor_.total_size()) {
        logwarn(this, fmt::format("got a block past the end of the torrent ({:d}:{:d}->{:d})", piece, offset, len));
        return { ReadState::Err, len };
    }

    if (loc.block_offset + len > block_size) {
        logwarn(this, fmt::format("got unaligned block {:d} ({:d}:{:d}->{:d})", block, piece, offset, len));
        return { ReadState::Err, len };
    }

    // Drop a late copy, e.g. the losing endgame duplicate, but keep reading.
    // ReadState::Err would leave the messages buffered behind it unread until
    // this peer sends more, which one we have stopped asking may never do.
    if (tor_.has_block_or_pending(block)) {
        logtrace(this, fmt::format("got completed block {:d} ({:d}:{:d}->{:d})", block, piece, offset, len));
        return { ReadState::Now, len };
    }

    if (auto const pieces = std::views::iota(tor_.block_loc(block).piece, tor_.block_last_loc(block).piece + 1U);
        std::ranges::none_of(pieces, [this](tr_piece_index_t const p) { return tor_.piece_is_wanted(p); })) {
        logwarn(this, fmt::format("got unwanted block {:d} ({:d}:{:d}->{:d})", block, piece, offset, len));
        // answered, so if the piece is wanted again, the block can be requested again
        unset_active_request(block);
        return { ReadState::Now, len };
    }

    // The disk write budget counts our requests, so a block we didn't
    // request (e.g. one we cancelled) takes budget no request reserved.
    // Accept one only while the budget has room for it. Dropping it
    // is no error, so keep reading this peer's other messages.
    if (!active_requests().test(block)) {
        if (auto const spare = session->spare_request_blocks(); spare && *spare == 0U) {
            logtrace(this, fmt::format("got unrequested block {:d} with the disk write budget spent", block));
            return { ReadState::Now, len };
        }
    }

    auto const now = tr_time();
    peer_info->set_latest_piece_data_time(now);
    bytes_sent_to_client.add(now, len);
    publish(tr_peer_event::GotPieceData(len));

    if (block_data) // simple case: one message has entire block
    {
        auto const ok = client_got_block(std::move(block_data), block);
        return { ok ? ReadState::Now : ReadState::Err, len };
    }

    auto& blocks = incoming_.blocks;
    auto iter = std::ranges::find(blocks, block, &tr_incoming::incoming_piece_data::block);
    if (iter == std::ranges::end(blocks)) {
        if (std::size(blocks) >= tr_incoming::MaxPartialBlocks) {
            blocks.pop_front();
        }
        iter = blocks.emplace(std::end(blocks), block, block_size);
    }
    auto& incoming_block = *iter;
    payload.to_buf(std::span{ incoming_block.buf->data() + loc.block_offset, len });

    if (!incoming_block.add_span(loc.block_offset, loc.block_offset + len)) {
        return { ReadState::Err, len }; // invalid span
    }

    if (!incoming_block.has_all()) {
        return { ReadState::Now, len }; // we don't have the full block yet
    }

    auto block_buf = std::move(incoming_block.buf);
    blocks.erase(iter); // note: invalidates `incoming_block` local
    auto const ok = client_got_block(std::move(block_buf), block);
    return { ok ? ReadState::Now : ReadState::Err, len };
}

// Returns false if the block is the wrong size, stopping the caller from
// draining this peer's input buffer for one pass.
bool tr_peerMsgsImpl::client_got_block(std::unique_ptr<tr::LocalData::BlockData> block_data, tr_block_index_t const block)
{
    auto const n_expected = tor_.block_size(block);
    auto const n_actual = std::size(*block_data);
    if (n_actual != n_expected) {
        logdbg(this, fmt::format("wrong block size: expected {:d}, got {:d}", n_expected, n_actual));
        return false;
    }

    logtrace(this, fmt::format("got block {:d}", block));

    if (!tor_.on_block_received(block)) {
        // The torrent can't take the block now (e.g. a move or rename is pending).
        // Release the request so it doesn't hold write budget until timeout, and
        // so that a missing block is requested again once idle.
        release_request(block);
        return true;
    }

    unset_active_request(block);
    publish(tr_peer_event::GotBlock(tor_.block_info(), block));

    // A failed write can pause the torrent, which destroys `this`.
    // Don't touch any member after this call.
    tor_.save_block(block, std::move(block_data));
    return true;
}

// ---

void tr_peerMsgsImpl::did_write(tr_peerIo* /*io*/, size_t bytes_written, bool was_piece_data, void* vmsgs)
{
    auto const msgs = static_cast<tr_peerMsgsImpl*>(vmsgs)->shared_from_this();
    auto const now = tr_time();
    msgs->client_sent_at_ = now;

    if (was_piece_data) {
        msgs->peer_wanted_data_at_ = now;
        msgs->peer_info->set_latest_piece_data_time(now);
        msgs->publish(tr_peer_event::SentPieceData(bytes_written));
        msgs->bytes_sent_to_peer.add(now, bytes_written);

        // the socket made room for more of the peer's requests
        if (!std::empty(msgs->peer_requested_)) {
            msgs->refill_soon();
        }
    }
}

ReadResult tr_peerMsgsImpl::can_read_impl(tr_peerIo* io)
{
    // https://www.bittorrent.org/beps/bep_0003.html
    // Next comes an alternating stream of length prefixes and messages.
    // Messages of length zero are keepalives, and ignored.
    // All non-keepalive messages start with a single byte which gives their type.
    //
    // https://wiki.theory.org/BitTorrentSpecification
    // All of the remaining messages in the protocol take the form of
    // <length prefix><message ID><payload>. The length prefix is a four byte
    // big-endian value. The message ID is a single decimal byte.
    // The payload is message dependent.

    // read <length prefix>
    auto& current_message_len = incoming_.length; // the full message payload length. Includes the +1 for id length
    if (!current_message_len) {
        auto message_len = uint32_t{};
        if (io->read_buffer_size() < sizeof(message_len)) {
            return { ReadState::Later, {} };
        }

        io->read_uint32(&message_len);

        // The keep-alive message is a message with zero bytes,
        // specified with the length prefix set to zero.
        // There is no message ID and no payload.
        if (message_len == 0U) {
            logtrace(this, "got KeepAlive");
            return { ReadState::Now, {} };
        }

        current_message_len = message_len;
    }

    // read <message ID>
    auto& current_message_type = incoming_.id;
    if (!current_message_type) {
        auto message_type = uint8_t{};
        if (io->read_buffer_size() < sizeof(message_type)) {
            return { ReadState::Later, {} };
        }

        io->read_uint8(&message_type);

        // The header is complete, so the length can be checked
        // before any payload is buffered.
        if (!is_message_length_correct(tor_, message_type, *current_message_len)) {
            logdbg(
                this,
                fmt::format(
                    "bad msg: '{:s}' ({:d}) with len {:d}, disconnecting",
                    BtPeerMsgs::debug_name(message_type),
                    static_cast<int>(message_type),
                    *current_message_len));
            disconnect_soon();
            return { ReadState::Err, {} };
        }

        current_message_type = message_type;
    }

    // read <payload>
    auto& current_payload = incoming_.payload;
    auto& current_block = incoming_.block;
    auto const full_payload_len = *current_message_len - sizeof(*current_message_type);
    auto const read_payload = [&](size_t const payload_len) {
        auto n_left = payload_len - std::size(current_payload);
        auto const [buf, n_this_pass] = current_payload.reserve_space(std::min(n_left, io->read_buffer_size()));
        io->read_bytes(buf, n_this_pass);
        current_payload.commit_space(n_this_pass);
        n_left -= n_this_pass;
        logtrace(this, fmt::format("read {:d} payload bytes; {:d} left to go", n_this_pass, n_left));
        return n_left == 0U;
    };

    // A Piece message that carries a whole block has the block read straight into
    // its own buffer. Its <index><begin> comes first and tells where the block goes.
    static auto constexpr PieceHeaderLen = sizeof(uint32_t /*piece*/) + sizeof(uint32_t /*offset*/);
    if (*current_message_type == BtPeerMsgs::Piece && std::size(current_payload) < PieceHeaderLen) {
        if (!read_payload(PieceHeaderLen)) {
            return { ReadState::Later, {} };
        }

        if (is_whole_block(current_payload, full_payload_len - PieceHeaderLen)) {
            current_block = std::make_unique<tr::LocalData::BlockData>();
        }
    }

    if (current_block) {
        auto const block_len = full_payload_len - PieceHeaderLen;
        auto const n_have = std::size(*current_block);
        auto const n_this_pass = std::min(block_len - n_have, io->read_buffer_size());
        io->read_bytes(current_block->data() + n_have, n_this_pass);
        current_block->resize(n_have + n_this_pass);
        logtrace(
            this,
            fmt::format("read {:d} block bytes; {:d} left to go", n_this_pass, block_len - std::size(*current_block)));

        if (std::size(*current_block) < block_len) {
            return { ReadState::Later, {} };
        }
    } else if (!read_payload(full_payload_len)) {
        return { ReadState::Later, {} };
    }

    // The incoming message is now complete. After processing the message,
    // reset the peerMsgs' incoming field so it's ready to receive the next message.

    auto const ret = current_block ? read_piece_data(current_payload, std::move(current_block)) :
                                     process_peer_message(*current_message_type, current_payload);

    current_message_len.reset();
    current_message_type.reset();
    current_payload.clear();

    return ret;
}

size_t tr_peerMsgsImpl::bytes_left_in_block(tr_peerIo const& io) const noexcept
{
    if (incoming_.id != BtPeerMsgs::Piece || !incoming_.length) {
        return 1U;
    }

    // a whole block is read into `block`, past the <index><begin> in `payload`
    auto const n_read = std::size(incoming_.payload) + (incoming_.block ? std::size(*incoming_.block) : 0U);
    auto const n_wanted = *incoming_.length - sizeof(*incoming_.id) - n_read;
    auto const n_have = io.read_buffer_size();
    return n_wanted > n_have ? n_wanted - n_have : 1U;
}

ReadState tr_peerMsgsImpl::can_read(tr_peerIo* io, void* vmsgs, size_t* piece)
{
    auto const msgs = static_cast<tr_peerMsgsImpl*>(vmsgs);
    if (msgs->is_disconnecting()) {
        io->read_buffer_discard();
        io->set_read_low_watermark(1U);
        return ReadState::Err;
    }

    // Some errors (e.g. disk IO error) can immediately remove this peer from the peer mgr,
    // which will destroy this object if we don't keep it alive
    auto const keep_alive = msgs->shared_from_this();

    auto ret = ReadState::Now;
    *piece = 0U;
    while (ret == ReadState::Now) {
        auto const [read_state, n_piece_bytes_read] = msgs->can_read_impl(io);
        ret = read_state;
        *piece += n_piece_bytes_read;
    }

    // Through a tunnel a block can arrive a packet per wakeup; the socket
    // skips the mark on a network card, where it is usually whole. Waiting
    // for the rest costs no latency, since the block is useless until it's
    // whole. After an error no message is in progress, so wake for anything.
    io->set_read_low_watermark(ret == ReadState::Err ? 1U : msgs->bytes_left_in_block(*io));

    if (*piece > 0U) {
        // the download limits hold for blocks we didn't ask for, too
        io->bandwidth().honor_parent_limits(tr_direction::Down, true);

        // If we received piece data, then we might have quota to request new blocks
        msgs->update_desired_request_count();
        msgs->maybe_send_block_requests();
    }

    return ret;
}

void tr_peerMsgsImpl::got_error(tr_peerIo* /*io*/, tr_error const& error, void* vmsgs)
{
    auto* const msgs = static_cast<tr_peerMsgsImpl*>(vmsgs);
    if (msgs->is_disconnecting()) {
        logdbg(
            msgs,
            fmt::format("ignoring peer I/O error as peer is disconnecting anyway: {} ({})", error.message(), error.code()));
        return;
    }

    logdbg(msgs, fmt::format("peer I/O error, disconnecting: {} ({})", error.message(), error.code()));
    msgs->disconnect_soon();
}

// ---

void tr_peerMsgsImpl::pulse()
{
    TR_PROFILE_SCOPE("peer.msgs_pulse");
    auto const now_sec = tr_time();
    auto const now_msec = tr_time_msec();

    check_request_timeout(now_sec);
    update_desired_request_count();
    maybe_send_block_requests();
    maybe_send_metadata_requests(now_sec);
    check_interest_wait(now_sec);
    fill_output_buffer(now_sec, now_msec);

    // A finished torrent asks for no more blocks. Once none seem to be on their way, read the peer at once.
    if (tor_.is_done() && active_req_count(tr_direction::ClientToPeer) == 0U &&
        get_piece_speed(now_msec, tr_direction::PeerToClient).is_zero()) {
        io_->bandwidth().honor_parent_limits(tr_direction::Down, false);
    }

    // A seed has no use for the peer. It remembers why, to turn the peer away if it comes back soon.
    if (tor_.is_done() && wants_nothing(now_sec)) {
        peer_info->on_wanted_nothing();
        disconnect_soon();
    }
}

void tr_peerMsgsImpl::check_interest_wait(time_t const now)
{
    // `>` because the clock has whole seconds: the peer gets at least MaxInterestWaitSecs
    if (is_awaiting_interest_ && now > choke_changed_at_ + MaxInterestWaitSecs) {
        // as good as a NotInterested: another peer can have the slot
        is_awaiting_interest_ = false;
        publish(tr_peer_event::GotNotInterested());
    }
}

void tr_peerMsgsImpl::maybe_send_metadata_requests(time_t const now)
{
    auto& reqs = client_requested_metadata_pieces_;
    if (!can_xfer_metadata() || metadata_size_ == 0 || std::size(reqs) >= MaxClientMetadataRequests) {
        return;
    }

    if (auto const piece = tor_.get_next_metadata_request(metadata_size_, now); piece) {
        reqs.push_back(*piece);

        auto tmp = tr_variant::Map{ 2U };
        tmp.try_emplace(TR_KEY_msg_type, MetadataMsgType::Request);
        tmp.try_emplace(TR_KEY_piece, *piece);
        protocol_send_message(BtPeerMsgs::Ltep, ut_metadata_id_, tr_variant_serde::benc().to_string(std::move(tmp)));
    }
}

void tr_peerMsgsImpl::maybe_send_block_requests()
{
    if (!tor_.client_can_download() || !client_is_interested() || client_is_choked()) {
        return;
    }

    auto const n_active = active_req_count(tr_direction::ClientToPeer);
    if (n_active >= desired_request_count_) {
        return;
    }

    auto const n_wanted = desired_request_count_ - n_active;
    if (auto const requests = tr_peerMgrGetNextRequests(&tor_, this, n_wanted); !std::empty(requests)) {
        request_blocks(std::data(requests), std::size(requests));
    }
}

void tr_peerMsgsImpl::check_request_timeout(time_t const now)
{
    TR_PROFILE_SCOPE("peer.request_timeouts");
    // Sort newest first so that unique() keeps each block's latest request.
    std::ranges::sort(request_timeouts_, std::greater{});
    auto const [first, last] = std::ranges::unique(request_timeouts_, {}, &std::pair<tr_block_index_t, time_t>::first);
    request_timeouts_.erase(first, last);

    std::erase_if(request_timeouts_, [this, now](auto const& entry) {
        auto const [block, timeout] = entry;

        if (!active_requests().test(block)) {
            // request no longer active, discard
            return true;
        }

        if (now >= timeout) {
            // request timed out, discard
            cancel_block_request(block);
            return true;
        }

        return false;
    });
}

[[nodiscard]] size_t tr_peerMsgsImpl::fill_output_buffer_impl(time_t now_sec, uint64_t now_msec)
{
    auto n_bytes_written = size_t{};

    // fulfill metadata requests
    for (;;) {
        auto const old_len = n_bytes_written;
        n_bytes_written += add_next_metadata_piece();
        if (old_len == n_bytes_written) {
            break;
        }
    }

    // fulfill piece requests. Reads that finish inside this loop free room
    // that it goes on to use, so piece bytes don't call for another pass.
    while (start_next_read(now_msec)) {
    }

    if (now_sec - client_sent_at_ >= KeepaliveIntervalSecs) {
        n_bytes_written += protocol_send_keepalive();
        client_sent_at_ = now_sec; // did_write() stamps it only once flushed
    }

    return n_bytes_written;
}

[[nodiscard]] size_t tr_peerMsgsImpl::add_next_metadata_piece()
{
    auto const piece = pop_next_metadata_request();

    if (!piece.has_value()) // no pending requests
    {
        return {};
    }

    auto const data = tor_.get_metadata_piece(*piece);
    if (!data) {
        // send a reject
        auto tmp = tr_variant::Map{ 2U };
        tmp.try_emplace(TR_KEY_msg_type, MetadataMsgType::Reject);
        tmp.try_emplace(TR_KEY_piece, *piece);
        return protocol_send_message(BtPeerMsgs::Ltep, ut_metadata_id_, tr_variant_serde::benc().to_string(std::move(tmp)));
    }

    // send the metadata
    auto tmp = tr_variant::Map{ 3U };
    tmp.try_emplace(TR_KEY_msg_type, MetadataMsgType::Data);
    tmp.try_emplace(TR_KEY_piece, *piece);
    tmp.try_emplace(TR_KEY_total_size, tor_.info_dict_size());
    return protocol_send_message(BtPeerMsgs::Ltep, ut_metadata_id_, tr_variant_serde::benc().to_string(std::move(tmp)), *data);
}

// Start on the peer's next request, if the reads already in flight leave
// room for it. True if a request was taken off the queue.
//
// Several reads are kept in flight so that a backend that defers them
// can merge and sort them. The output buffer bounds them, and so does
// LocalData's read-ahead budget, so that one peer's backlog doesn't
// crowd out everyone else's at the disk.
[[nodiscard]] bool tr_peerMsgsImpl::start_next_read(uint64_t const now_msec)
{
    if (std::empty(peer_requested_) || n_bytes_reading_ >= tr::LocalData::read_ahead_bytes() ||
        io_->get_write_buffer_space(now_msec) <= n_bytes_reading_) {
        return false;
    }

    auto const req = peer_requested_.front();
    peer_requested_.pop_front();

    if (!is_valid_request(req) || !can_upload_piece(req.index)) {
        if (io_->supports_fext()) {
            protocol_send_reject(req);
        }
        return true;
    }

    reading_.push_back(req);
    n_bytes_reading_ += req.length;
    tor_.read_piece_data(
        req.index,
        req.offset,
        req.length,
        [weak = weak_from_this(), req](tr_torrent_id_t, tr_byte_span_t, tr_error const& error, auto data) {
            if (auto const self = weak.lock(); self) {
                self->on_upload_read(req, error, data);
            }
        });

    return true;
}

void tr_peerMsgsImpl::on_upload_read(peer_request const& req, tr_error const& error, std::span<uint8_t const> const data)
{
    TR_ASSERT(n_bytes_reading_ >= req.length);
    n_bytes_reading_ -= req.length;

    // Look the request up by value, not by position. Reads finish in
    // whatever order the disk answers them, and this one may have been
    // cancelled while we waited.
    //
    // Two identical requests are indistinguishable here. A peer that
    // cancels a request and immediately repeats it gets the first read's
    // data, and the second read's data is dropped. The bytes are the
    // same either way.
    if (auto const iter = std::ranges::find(reading_, req); iter != std::ranges::end(reading_)) {
        reading_.erase(iter);

        // Another read may fail too, so have the peer look elsewhere if it takes lt_donthave.
        // Say so before the reject, or it may ask us for the block again.
        // A canceled read says nothing about the piece, which we may still have.
        auto const failed = error || std::size(data) < req.length;
        if (failed && error.code() != ECANCELED && lt_donthave_id_ != 0U) {
            on_piece_lost(req.index);
        }

        // We may have lost the piece while the read was in flight. A piece
        // loses the block it shares with a neighbor that fails its hash,
        // and that block is then written again, maybe under this read.
        if (failed || !can_upload_piece(req.index)) {
            if (io_->supports_fext()) {
                protocol_send_reject(req);
            }
        } else {
            protocol_send_piece(req, data);
        }
    }

    refill_soon();
}

// ---

bool tr_peerMsgsImpl::is_valid_request(peer_request const& req) const
{
    int err = 0;

    if (req.index >= tor_.piece_count()) {
        err = 1;
    } else if (req.length < 1) {
        err = 2;
    } else if (uint64_t{ req.offset } + req.length > tor_.piece_size(req.index)) {
        err = 3;
    } else if (req.length > TrBlockSize) {
        err = 4;
    } else if (tor_.piece_loc(req.index, req.offset, req.length).byte > tor_.total_size()) {
        err = 5;
    }

    if (err != 0) {
        tr_logAddTraceTor(&tor_, fmt::format("index {} offset {} length {} err {}", req.index, req.offset, req.length, err));
    }

    return err == 0;
}

[[nodiscard]] bool tr_peerMsgsImpl::can_add_request_from_peer(peer_request const& req)
{
    if (peer_is_choked()) {
        logtrace(this, "rejecting request from choked peer");
        return false;
    }

    if (active_req_count(tr_direction::PeerToClient) >= client_reqq()) {
        logtrace(this, "rejecting request ... reqq is full");
        return false;
    }

    if (!is_valid_request(req)) {
        logtrace(this, "rejecting an invalid request.");
        return false;
    }

    if (!can_upload_piece(req.index)) {
        logtrace(this, "rejecting request for a piece we don't have.");
        return false;
    }

    return true;
}

size_t tr_peerMsgsImpl::max_available_reqs() const
{
    if (tor_.is_done() || !tor_.has_metainfo() || !tor_.client_can_download() || client_is_choked() ||
        !client_is_interested()) {
        return 0;
    }

    // Get the rate limit we should use.
    // TODO: this needs to consider all the other peers as well...
    uint64_t const now = tr_time_msec();
    auto rate = get_piece_speed(now, tr_direction::PeerToClient);
    if (tor_.uses_speed_limit(tr_direction::PeerToClient)) {
        rate = std::min(rate, tor_.speed_limit(tr_direction::PeerToClient));
    }

    // honor the session limits, if enabled
    if (tor_.uses_session_limits()) {
        if (auto const limit = session->active_speed_limit(tr_direction::PeerToClient)) {
            rate = std::min(rate, *limit);
        }
    }

    // use this desired rate to figure out how
    // many requests we should send to this peer
    static auto constexpr Floor = size_t{ 32 };
    static size_t constexpr Seconds = RequestBufSecs;
    size_t const estimated_blocks_in_period = (rate.base_quantity() * Seconds) / TrBlockSize;
    auto const ceil = peer_reqq_.value_or(PeerReqQDefault);

    // - Don't use std::clamp as `ceil` can be smaller than `Floor`
    // - Peer-supplied ReqQ should take the highest priority
    return std::min(ceil, std::max(estimated_blocks_in_period, Floor));
}

} // namespace

tr_peerMsgs::tr_peerMsgs(
    tr_torrent const& tor,
    std::shared_ptr<tr_peer_info> peer_info_in,
    tr_peer_id_t peer_id,
    bool connection_is_encrypted,
    bool connection_is_incoming,
    bool connection_is_utp)
    : tr_peer{ tor }
    , peer_info{ std::move(peer_info_in) }
    , peer_id_{ peer_id }
    , connection_is_encrypted_{ connection_is_encrypted }
    , connection_is_incoming_{ connection_is_incoming }
    , connection_is_utp_{ connection_is_utp }
{
    auto client = tr::shared_string{};
    if (peer_id != tr_peer_id_t{}) {
        auto buf = std::array<char, 128>{};
        tr_clientForId(std::data(buf), sizeof(buf), peer_id);
        client = tr::shared_string{ std::data(buf) };
    }
    set_user_agent(std::move(client));
    peer_info->set_connected(tr_time());
    ++n_peers;
}

tr_peerMsgs::~tr_peerMsgs()
{
    peer_info->set_connected(tr_time(), false, is_disconnecting());
    TR_ASSERT(n_peers > 0U);
    --n_peers;
}

std::shared_ptr<tr_peerMsgs> tr_peerMsgs::create(
    tr_torrent& torrent,
    std::shared_ptr<tr_peer_info> peer_info,
    std::shared_ptr<tr_peerIo> io,
    tr_peer_id_t peer_id,
    tr_peer_callback_bt callback,
    void* callback_data)
{
    return std::make_shared<tr_peerMsgsImpl>(torrent, std::move(peer_info), std::move(io), peer_id, callback, callback_data);
}
