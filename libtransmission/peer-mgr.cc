// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef> // std::byte
#include <cstdint>
#include <ctime> // time_t
#include <iterator> // std::back_inserter
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple> // std::tie
#include <unordered_map>
#include <utility>
#include <vector>

#include <small/map.hpp>
#include <small/vector.hpp>

#include <sigslot/signal.hpp>

#include <fmt/format.h>

#define LIBTRANSMISSION_PEER_MODULE
#include "libtransmission/announcer.h"
#include "libtransmission/bep55-holepunch.h"
#include "libtransmission/bep55-introducer-store.h"
#include "libtransmission/block-info.h" // tr_block_info
#include "libtransmission/clients.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/handshake.h"
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-common.h"
#include "libtransmission/peer-io.h"
#include "libtransmission/peer-mgr-wishlist.h"
#include "libtransmission/peer-mgr.h"
#include "libtransmission/peer-msgs.h"
#include "libtransmission/peer-socket.h"
#include "libtransmission/profile.h"
#include "libtransmission/session-trace.h"
#include "libtransmission/session.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/timer.h"
#include "libtransmission/torrent-magnet.h"
#include "libtransmission/torrent.h"
#include "libtransmission/torrents.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h"
#include "libtransmission/values.h"
#include "libtransmission/webseed.h"

using namespace std::literals;
using namespace tr::Values;

static auto constexpr CancelHistorySec = 60;

// ---

namespace
{

class HandshakeMediator final : public tr_handshake::Mediator
{
private:
    [[nodiscard]] static std::optional<TorrentInfo> torrent(tr_torrent* tor)
    {
        if (tor == nullptr) {
            return {};
        }

        return TorrentInfo{
            .info_hash = tor->info_hash(),
            .client_peer_id = tor->peer_id(),
            .id = tor->id(),
            .is_done = tor->is_done(),
            .is_running = tor->is_running(),
        };
    }

public:
    explicit HandshakeMediator(tr_session const& session, tr::TimerMaker& timer_maker, tr_torrents& torrents) noexcept
        : session_{ session }
        , timer_maker_{ timer_maker }
        , torrents_{ torrents }
    {
    }

    [[nodiscard]] std::optional<TorrentInfo> torrent(tr_sha1_digest_t const& info_hash) const override
    {
        return torrent(torrents_.get(info_hash));
    }

    [[nodiscard]] std::optional<TorrentInfo> torrent_from_obfuscated(
        tr_sha1_digest_t const& obfuscated_info_hash) const override
    {
        return torrent(torrents_.find_from_obfuscated_hash(obfuscated_info_hash));
    }

    [[nodiscard]] bool allows_dht() const override
    {
        return session_.allowsDHT();
    }

    void set_utp_failed(tr_sha1_digest_t const& info_hash, tr_socket_address const& socket_address) override;

    [[nodiscard]] tr::TimerMaker& timer_maker() override
    {
        return timer_maker_;
    }

    [[nodiscard]] uint16_t pad(void* setme, uint16_t maxlen) const override
    {
        auto const len = tr_rand_int(maxlen);
        tr_rand_buffer(setme, len);
        return len;
    }

private:
    tr_session const& session_;
    tr::TimerMaker& timer_maker_;
    tr_torrents& torrents_;
};

using Handshakes = std::unordered_map<tr_socket_address, tr_handshake>;

} // anonymous namespace

void tr_peer_info::merge(tr_peer_info& that) noexcept
{
    TR_ASSERT(is_connectable_.value_or(true) || !is_connected());
    TR_ASSERT(that.is_connectable_.value_or(true) || !that.is_connected());

    connection_attempted_at_ = std::max(connection_attempted_at_, that.connection_attempted_at_);
    connection_changed_at_ = std::max(connection_changed_at_, that.connection_changed_at_);
    piece_data_at_ = std::max(piece_data_at_, that.piece_data_at_);

    /* no need to merge blocklist since it gets updated elsewhere */

    {
        // This part is frankly convoluted and confusing, but the idea is:
        // 1. If the two peer info objects agree that this peer is connectable/non-connectable,
        //    then the answer is straightforward: We keep the agreed value.
        // 2. If the two peer info objects disagrees as to whether this peer is connectable,
        //    then we reset the flag to an empty value, so that we can try for ourselves when
        //    initiating outgoing connections.
        // 3. If one object has knowledge and the other doesn't, then we take the word of the
        //    peer info object with knowledge with one exception:
        //    - If the object with knowledge says the peer is not connectable, but we are
        //      currently connected to the peer, then we give it the benefit of the doubt.
        //      The connectable flag will be reset to an empty value.
        // 4. In case both objects have no knowledge about whether this peer is connectable,
        //    we shall not make any assumptions: We keep the flag empty.
        //
        // Truth table:
        //   +-----------------+---------------+----------------------+--------------------+---------+
        //   | is_connectable_ | is_connected_ | that.is_connectable_ | that.is_connected_ | Result  |
        //   +=================+===============+======================+====================+=========+
        //   | T               | T             | T                    | T                  | T       |
        //   | T               | T             | T                    | F                  | T       |
        //   | T               | T             | F                    | F                  | ?       |
        //   | T               | T             | ?                    | T                  | T       |
        //   | T               | T             | ?                    | F                  | T       |
        //   | T               | F             | T                    | T                  | T       |
        //   | T               | F             | T                    | F                  | T       |
        //   | T               | F             | F                    | F                  | ?       |
        //   | T               | F             | ?                    | T                  | T       |
        //   | T               | F             | ?                    | F                  | T       |
        //   | F               | F             | T                    | T                  | ?       |
        //   | F               | F             | T                    | F                  | ?       |
        //   | F               | F             | F                    | F                  | F       |
        //   | F               | F             | ?                    | T                  | ?       |
        //   | F               | F             | ?                    | F                  | F       |
        //   | ?               | T             | T                    | T                  | T       |
        //   | ?               | T             | T                    | F                  | T       |
        //   | ?               | T             | F                    | F                  | ?       |
        //   | ?               | T             | ?                    | T                  | ?       |
        //   | ?               | T             | ?                    | F                  | ?       |
        //   | ?               | F             | T                    | T                  | T       |
        //   | ?               | F             | T                    | F                  | T       |
        //   | ?               | F             | F                    | F                  | F       |
        //   | ?               | F             | ?                    | T                  | ?       |
        //   | ?               | F             | ?                    | F                  | ?       |
        //   | N/A             | N/A           | F                    | T                  | Invalid |
        //   | F               | T             | N/A                  | N/A                | Invalid |
        //   +-----------------+---------------+----------------------+--------------------+---------+

        auto const conn_this = is_connectable_ && *is_connectable_;
        auto const conn_that = that.is_connectable_ && *that.is_connectable_;

        if ((!is_connectable_ && !that.is_connectable_) ||
            is_connectable_.value_or(conn_that || is_connected()) !=
                that.is_connectable_.value_or(conn_this || that.is_connected())) {
            is_connectable_.reset();
        } else {
            set_connectable(conn_this || conn_that);
        }
    }

    if (auto const& other = that.supports_utp(); !supports_utp().has_value() && other) {
        set_utp_supported(*other);
    }

    if (auto const& other = that.prefers_encryption(); !prefers_encryption().has_value() && other) {
        set_encryption_preferred(*other);
    }

    if (auto const& other = that.supports_holepunch(); !supports_holepunch().has_value() && other) {
        set_holepunch_supported(*other);
    }

    /* from_first_ should never be modified */
    found_at(that.from_best());

    /* num_consecutive_fruitless_ is already the latest */
    pex_flags_ |= that.pex_flags_;

    if (that.is_banned()) {
        ban();
    }
    /* is_connected_ should already be set */
    /* keep is_seed_ as-is */
    /* the connected peer's upload_only_ replaces any older guess, unknown included */
    if (that.is_connected()) {
        if (that.is_seed()) {
            set_upload_only();
        } else {
            is_upload_only_ = that.is_upload_only_;
        }
    }

    if (that.outgoing_handshake_) {
        if (is_in_use()) {
            that.destroy_handshake();
        } else {
            outgoing_handshake_ = std::move(that.outgoing_handshake_);
            if (that.is_holepunch_attempt()) {
                holepunch_attempts_ = that.holepunch_attempts_;
            }
        }
        that.reset_holepunch_attempts();
    }
}

void tr_peer_info::update_canonical_priority()
{
    if (!client_external_address_.is_valid()) {
        return;
    }

    // https://www.bittorrent.org/beps/bep_0040.html
    // If the IP addresses are the same, the port numbers (16-bit integers) should be used instead:
    //    priority = crc32-c(sort(client_port, peer_port))
    // N.B. Although not specified in BEP-40, in libtorrent's implementation, the port numbers are
    // in network byte order when calculating the crc32-c result.
    if (client_external_address_ == listen_address()) {
        auto buf = std::array{ get_client_advertised_port_().host(), listen_port().host() };
        static_assert(std::is_same_v<std::remove_reference_t<decltype(buf[0])>, uint16_t>);
        std::ranges::sort(buf);
        std::ranges::for_each(buf, [](auto& p) { p = htons(p); });
        canonical_priority_ = tr_crc32c(std::data(buf), std::size(buf) * sizeof(uint16_t));
        return;
    }

    auto const type = client_external_address_.type;

    // https://www.bittorrent.org/beps/bep_0040.html
    // The formula to be used in prioritizing peers is this:
    //    priority = crc32-c(sort(masked_client_ip, masked_peer_ip))
    // N.B. Although not specified in BEP-40, in libtorrent's implementation,
    // smaller IP addresses go first.
    auto const address_size = tr_address::CompactAddrBytes[type];
    auto addresses = std::array{ client_external_address_, listen_address() };
    std::ranges::sort(addresses);

    auto buf = std::array<std::byte, tr_address::CompactAddrMaxBytes * 2U>{};
    auto const first = std::data(buf);
    auto const second = addresses[0].to_compact(first);
    addresses[1].to_compact(second);
    TR_ASSERT(second - first == address_size);

    // https://www.bittorrent.org/beps/bep_0040.html
    // For an IPv4 address, the mask to be used should be FF.FF.55.55
    // unless the IP addresses are in the same /16. In that case, the
    // mask to be used should be FF.FF.FF.55. If the IP addresses are
    // in the same /24, the entire address should be used (mask FF.FF.FF.FF).
    //
    // For an IPv6 address, the mask should be derived in the same way,
    // beginning with FFFF:FFFF:FFFF:5555:5555:5555:5555:5555. If the
    // IP addresses are in the same /48, the mask to be used should be
    // FFFF:FFFF:FFFF:FF55:5555:5555:5555:5555. If the IP addresses are
    // in the same /56, the mask to be used should be
    // FFFF:FFFF:FFFF:FFFF:5555:5555:5555:5555, etc...
    static auto constexpr MaskStartBaseOffset = std::array{ 2U, 6U };
    auto const base_idx = MaskStartBaseOffset[type];
    auto const mismatch_idx = static_cast<size_t>(std::mismatch(first, second, second).first - first);
    for (auto i = mismatch_idx >= base_idx ? mismatch_idx + 1U : base_idx; i < address_size; ++i) {
        first[i] &= std::byte{ 0x55 };
        second[i] &= std::byte{ 0x55 };
    }

    canonical_priority_ = tr_crc32c(std::data(buf), address_size * 2U);
}

#define tr_logAddDebugSwarm(swarm, msg) tr_logAddDebugTor((swarm)->tor, msg)
#define tr_logAddTraceSwarm(swarm, msg) tr_logAddTraceTor((swarm)->tor, msg)

namespace
{

// Whether `tor` has pieces left to get and may get them.
// The peer manager puts such a torrent's dials ahead of any other torrent's.
[[nodiscard]] constexpr bool is_downloading(tr_torrent const& tor) noexcept
{
    return !tor.is_done() && tor.client_can_download();
}

/* better goes first */
constexpr struct {
    [[nodiscard]] constexpr static int compare(tr_peer_info const& a, tr_peer_info const& b) noexcept // <=>
    {
        if (auto const val = a.compare_by_piece_data_time(b); val != 0) {
            return -val;
        }

        // According to libtorrent, larger values has higher priority. Not specified in BEP-40.
        if (auto const val = tr_compare_3way(a.get_canonical_priority(), b.get_canonical_priority()); val != 0) {
            return -val;
        }

        if (auto const val = tr_compare_3way(a.from_best(), b.from_best()); val != 0) {
            return val;
        }

        return a.compare_by_fruitless_count(b);
    }

    [[nodiscard]] constexpr bool operator()(tr_peer_info const& a, tr_peer_info const& b) const noexcept
    {
        return compare(a, b) < 0;
    }

    template<typename T>
    [[nodiscard]] constexpr bool operator()(T const& a, T const& b) const noexcept
    {
        return compare(*a, *b) < 0;
    }
} CompareAtomsByUsefulness{};

} // namespace

/** @brief Opaque, per-torrent data structure for peer connection information */
class tr_swarm
{
public:
    using Peers = std::vector<std::shared_ptr<tr_peerMsgs>>;
    using Pool = small::map<tr_socket_address, std::shared_ptr<tr_peer_info>>;

    class WishlistController final : public Wishlist::Mediator
    {
    public:
        explicit WishlistController(tr_swarm& swarm)
            : tor_{ *swarm.tor }
            , swarm_{ swarm }
            , wishlist_{ *this }
            , signal_tags_{ {
                  tor_.files_wanted_changed_.connect_scoped(
                      [this](tr_torrent*, std::span<tr_file_index_t const>, bool) { wishlist_.on_files_wanted_changed(); }),
                  swarm_.peer_disconnect.connect_scoped(
                      [this](tr_torrent*, tr_bitfield const& have, tr_bitfield const& requests) {
                          wishlist_.on_peer_disconnect(have, requests);
                      }),
                  tor_.got_bad_piece_.connect_scoped(
                      [this](tr_torrent*, tr_piece_index_t piece) { wishlist_.on_got_bad_piece(piece); }),
                  swarm_.got_bitfield.connect_scoped(
                      [this](tr_torrent*, tr_bitfield const& bitfield) { wishlist_.on_got_bitfield(bitfield); }),
                  swarm_.got_block.connect_scoped(
                      [this](tr_torrent*, tr_block_index_t block) { wishlist_.on_got_block(block); }),
                  swarm_.got_choke.connect_scoped(
                      [this](tr_torrent*, tr_bitfield const& bitfield) { wishlist_.on_got_choke(bitfield); }),
                  swarm_.got_have.connect_scoped([this](tr_torrent*, tr_piece_index_t piece) { wishlist_.on_got_have(piece); }),
                  swarm_.got_have_all.connect_scoped([this](tr_torrent*) { wishlist_.on_got_have_all(); }),
                  swarm_.got_reject.connect_scoped(
                      [this](tr_torrent*, tr_peer*, tr_block_index_t block) { wishlist_.on_got_reject(block); }),
                  tor_.piece_completed_.connect_scoped(
                      [this](tr_torrent*, tr_piece_index_t piece) { wishlist_.on_piece_completed(piece); }),
                  tor_.priority_changed_.connect_scoped([this](tr_torrent*, std::span<tr_file_index_t const>, tr_priority_t) {
                      wishlist_.on_priority_changed();
                  }),
                  swarm_.sent_cancel.connect_scoped(
                      [this](tr_torrent*, tr_peer*, tr_block_index_t block) { wishlist_.on_sent_cancel(block); }),
                  swarm_.sent_request.connect_scoped(
                      [this](tr_torrent*, tr_peer*, tr_block_span_t block_span) { wishlist_.on_sent_request(block_span); }),
                  swarm_.stale_bitfield.connect_scoped(
                      [this](tr_torrent*, tr_bitfield const& bitfield) { wishlist_.on_stale_bitfield(bitfield); }),
                  tor_.sequential_download_changed_.connect_scoped(
                      [this](tr_torrent*, bool) { wishlist_.on_sequential_download_changed(); }),
                  tor_.sequential_download_from_piece_changed_.connect_scoped(
                      [this](tr_torrent*, tr_piece_index_t) { wishlist_.on_sequential_download_from_piece_changed(); }),
              } }
        {
        }

        [[nodiscard]] auto next(size_t const n_wanted_blocks, std::function<bool(tr_piece_index_t)> const& peer_has_piece)
        {
            return wishlist_.next(n_wanted_blocks, peer_has_piece);
        }

        [[nodiscard]] bool client_has_block(tr_block_index_t const block) const override
        {
            return tor_.has_block_or_pending(block);
        }

        [[nodiscard]] bool client_has_piece(tr_piece_index_t const piece) const override
        {
            return tor_.has_blocks(block_span(piece));
        }

        [[nodiscard]] bool client_wants_piece(tr_piece_index_t const piece) const override
        {
            return tor_.piece_is_wanted(piece);
        }

        [[nodiscard]] bool client_is_done() const override
        {
            // not tor_.is_done(): files_wanted_changed_ fires before that flag is refreshed
            return tor_.left_until_done() == 0U;
        }

        [[nodiscard]] bool is_sequential_download() const override
        {
            return tor_.is_sequential_download();
        }

        [[nodiscard]] tr_piece_index_t sequential_download_from_piece() const override
        {
            return tor_.sequential_download_from_piece();
        }

        [[nodiscard]] size_t count_piece_replication(tr_piece_index_t const piece) const override
        {
            auto const op = [piece](size_t acc, auto const& peer) {
                return acc + (peer->has_piece(piece) ? 1U : 0U);
            };
            return std::accumulate(std::begin(swarm_.peers), std::end(swarm_.peers), size_t{}, op) +
                std::accumulate(std::begin(swarm_.webseeds), std::end(swarm_.webseeds), size_t{}, op);
        }

        [[nodiscard]] tr_block_span_t block_span(tr_piece_index_t const piece) const override
        {
            return tor_.block_span_for_piece(piece);
        }

        [[nodiscard]] tr_piece_index_t piece_count() const override
        {
            return tor_.piece_count();
        }

        [[nodiscard]] tr_priority_t priority(tr_piece_index_t const piece) const override
        {
            return tor_.piece_priority(piece);
        }

    private:
        tr_torrent& tor_;
        tr_swarm& swarm_;
        Wishlist wishlist_;
        std::array<sigslot::scoped_connection, 16U> signal_tags_; // depends-on: wishlist_
    };

    [[nodiscard]] auto unique_lock() const
    {
        return tor->unique_lock();
    }

    tr_swarm(tr_peerMgr* manager_in, tr_torrent* tor_in)
        : manager{ manager_in }
        , tor{ tor_in }
        , tags_{ {
              tor_in->done_.connect_scoped([this](tr_torrent*, bool) { on_torrent_done(); }),
              tor_in->doomed_.connect_scoped([this](tr_torrent*) { on_torrent_doomed(); }),
              tor_in->got_bad_piece_.connect_scoped([this](tr_torrent*, tr_piece_index_t p) { on_got_bad_piece(p); }),
              tor_in->got_metainfo_.connect_scoped([this](tr_torrent*) { on_got_metainfo(); }),
              tor_in->piece_completed_.connect_scoped([this](tr_torrent*, tr_piece_index_t p) { on_piece_completed(p); }),
              tor_in->started_.connect_scoped([this](tr_torrent*) { on_torrent_started(); }),
              tor_in->stopped_.connect_scoped([this](tr_torrent*) { on_torrent_stopped(); }),
              tor_in->swarm_is_all_upload_only_.connect_scoped([this](tr_torrent* /*tor*/) { on_swarm_is_all_upload_only(); }),
          } }
    {
        rebuild_webseeds();
    }

    tr_swarm(tr_swarm&&) = delete;
    tr_swarm(tr_swarm const&) = delete;
    tr_swarm& operator=(tr_swarm&&) = delete;
    tr_swarm& operator=(tr_swarm const&) = delete;

    ~tr_swarm()
    {
        wishlist_controller.reset();

        auto const lock = unique_lock();
        TR_ASSERT(!is_running);
        TR_ASSERT(std::empty(peers));
    }

    [[nodiscard]] uint16_t count_active_webseeds(uint64_t now) const noexcept
    {
        if (!tor->is_running() || tor->is_done()) {
            return {};
        }

        return std::count_if(std::begin(webseeds), std::end(webseeds), [&now](auto const& webseed) {
            return webseed->get_piece_speed(now, tr_direction::Down).base_quantity() != 0U;
        });
    }

    [[nodiscard]] constexpr auto peerCount() const noexcept
    {
        return std::size(peers);
    }

    void remove_peer(std::shared_ptr<tr_peerMsgs> const& peer)
    {
        auto const lock = unique_lock();

        peer_disconnect(tor, peer->has(), peer->active_requests());

        auto const& peer_info = peer->peer_info;
        TR_ASSERT(peer_info);

        --stats.peer_count;
        --stats.peer_from_count[peer_info->from_first()];

        // rechokeUploads() picks a new optimistic peer only when there is none.
        if (optimistic == peer.get()) {
            optimistic = nullptr;
        }

        if (auto const iter = std::ranges::find(peers, peer); iter != std::ranges::end(peers)) {
            peers.erase(iter);
            TR_ASSERT(stats.peer_count == peerCount());
            unchoke_waiting_peer();
        }
    }

    void remove_all_peers()
    {
        auto tmp = Peers{};
        std::swap(tmp, peers);
        for (auto const& peer : tmp) {
            remove_peer(peer);
        }

        TR_ASSERT(stats.peer_count == 0);
    }

    [[nodiscard]] constexpr auto is_all_upload_only() const noexcept
    {
        if (!pool_is_all_upload_only_) {
            pool_is_all_upload_only_ = std::ranges::all_of(connectable_pool, [](auto const& key_val) {
                return key_val.second->is_upload_only();
            });
        }

        return *pool_is_all_upload_only_;
    }

    [[nodiscard]] std::shared_ptr<tr_peer_info> get_existing_peer_info(tr_socket_address const& socket_address) const noexcept
    {
        if (auto const it = connectable_pool.find(socket_address); it != std::end(connectable_pool)) {
            return it->second;
        }

        return {};
    }

    std::shared_ptr<tr_peer_info> ensure_info_exists(
        tr_socket_address const& socket_address,
        uint8_t const flags,
        tr_peer_from const from)
    {
        TR_ASSERT(socket_address.is_valid());
        TR_ASSERT(from < TR_PEER_FROM_N_TYPES);

        auto peer_info = get_existing_peer_info(socket_address);
        if (peer_info) {
            peer_info->found_at(from);
            peer_info->set_pex_flags(flags);
        } else {
            peer_info = connectable_pool
                            .try_emplace(
                                socket_address,
                                std::make_shared<tr_peer_info>(
                                    socket_address,
                                    flags,
                                    from,
                                    tor->session->global_address(socket_address.address().type).value_or(tr_address{}),
                                    get_client_advertised_port))
                            .first->second;
            ++stats.known_peer_from_count[from];
        }

        mark_all_upload_only_flag_dirty();

        return peer_info;
    }

    // Decides interest as soon as the peer says what it has, so a new peer
    // is not left waiting for the periodic rechoke.
    void update_peer_interest(tr_peerMsgs* const msgs) const
    {
        if (tor->is_done() || !tor->client_can_download()) {
            return;
        }

        auto const is_useful = [this, msgs](tr_piece_index_t const piece) {
            return tor->piece_is_wanted(piece) && !tor->has_piece(piece) && msgs->has_piece(piece);
        };
        auto const pieces = std::views::iota(tr_piece_index_t{}, tor->piece_count());
        msgs->set_interested(msgs->is_seed() || std::ranges::any_of(pieces, is_useful));
    }

    // Shows interest as soon as the peer announces a piece we want.
    // A Have only adds to what the peer offers, so the new piece is the only one to check.
    // The piece_count() check covers magnets: until the metainfo arrives, the Have handler accepts any index.
    void update_peer_interest(tr_peerMsgs* const msgs, tr_piece_index_t const piece) const
    {
        if (!msgs->client_is_interested() && piece < tor->piece_count() && !tor->is_done() && tor->client_can_download() &&
            tor->piece_is_wanted(piece) && !tor->has_piece(piece)) {
            msgs->set_interested(true);
        }
    }

    // A slot counts as rechokeUploads() counts it: an interested, unchoked peer other
    // than the optimistic one.
    [[nodiscard]] bool has_free_upload_slot() const;

    // Unchokes a peer that just became interested if the swarm has a free upload slot.
    // The unchoke locks the peer's choke for MinChokePeriodSec, and rechokeUploads()
    // lets a locked peer keep its slot until then.
    void unchoke_if_slot_free(tr_peerMsgs* msgs) const;

    // Gives a free upload slot to the choked, interested peer that rechokeUploads()
    // would rank first, so a slot its holder gave up is not idle until the periodic rechoke.
    void unchoke_waiting_peer() const;

    static void peer_callback_bt(tr_peerMsgs* const msgs, tr_peer_event const& event, void* const vs)
    {
        TR_ASSERT(msgs != nullptr);
        auto* s = static_cast<tr_swarm*>(vs);
        TR_ASSERT(msgs->swarm == s);
        auto const lock = s->unique_lock();

        switch (event.type) {
        case tr_peer_event::Type::ClientSentCancel:
            {
                auto* const tor = s->tor;
                auto const loc = tor->piece_loc(event.pieceIndex, event.offset);
                s->sent_cancel(tor, msgs, loc.block);
            }
            break;

        case tr_peer_event::Type::ClientSentPieceData:
            {
                auto* const tor = s->tor;
                tor->add_uploaded(event.length, tr_time());
                tr_announcerAddBytes(tor, TR_ANN_UP, event.length);
            }

            break;

        case tr_peer_event::Type::ClientGotPieceData:
            s->tor->add_downloaded(event.length, tr_time());
            break;

        case tr_peer_event::Type::ClientGotHave:
            s->got_have(s->tor, event.pieceIndex);
            s->mark_all_upload_only_flag_dirty();
            s->update_peer_interest(msgs, event.pieceIndex);
            break;

        case tr_peer_event::Type::ClientGotHaveAll:
            s->got_have_all(s->tor);
            s->mark_all_upload_only_flag_dirty();
            s->update_peer_interest(msgs);
            break;

        case tr_peer_event::Type::ClientGotHaveNone:
            s->mark_all_upload_only_flag_dirty();
            break;

        case tr_peer_event::Type::ClientGotBitfield:
            s->got_bitfield(s->tor, msgs->has());
            s->mark_all_upload_only_flag_dirty();
            s->update_peer_interest(msgs);
            break;

        case tr_peer_event::Type::ClientGotInterested:
            s->unchoke_if_slot_free(msgs);
            break;

        case tr_peer_event::Type::ClientGotNotInterested:
            s->unchoke_waiting_peer();
            break;

        case tr_peer_event::Type::ClientStaleBitfield:
            s->stale_bitfield(s->tor, msgs->has());
            break;

        case tr_peer_event::Type::ClientGotChoke:
            s->got_choke(s->tor, msgs->active_requests());
            break;

        case tr_peer_event::Type::ClientGotPort:
            // We have 2 cases:
            // 1. We don't know the listening port of this peer (i.e. incoming connection and first time ClientGotPort)
            // 2. We got a new listening port from a known peer
            if (auto const& info = msgs->peer_info;
                !std::empty(event.port) && info && (std::empty(info->listen_port()) || info->listen_port() != event.port)) {
                s->on_got_port(msgs, event);
            }

            break;

        case tr_peer_event::Type::ClientGotSuggest:
        case tr_peer_event::Type::ClientGotAllowedFast:
            // not currently supported
            break;

        default:
            peer_callback_common(msgs, event, s);
            break;
        }
    }

    [[nodiscard]] constexpr auto& introducer_store() noexcept
    {
        return introducer_store_;
    }

    [[nodiscard]] constexpr auto const& introducer_store() const noexcept
    {
        return introducer_store_;
    }

    sigslot::signal<tr_torrent*, tr_bitfield const& /*bitfield*/, tr_bitfield const& /*active requests*/> peer_disconnect;
    sigslot::signal<tr_torrent*, tr_bitfield const&> got_bitfield;
    sigslot::signal<tr_torrent*, tr_block_index_t> got_block;
    sigslot::signal<tr_torrent*, tr_bitfield const&> got_choke;
    sigslot::signal<tr_torrent*, tr_piece_index_t> got_have;
    sigslot::signal<tr_torrent*> got_have_all;
    sigslot::signal<tr_torrent*, tr_peer*, tr_block_index_t> got_reject;
    sigslot::signal<tr_torrent*, tr_peer*, tr_block_index_t> sent_cancel;
    sigslot::signal<tr_torrent*, tr_peer*, tr_block_span_t> sent_request;
    sigslot::signal<tr_torrent*, tr_bitfield const&> stale_bitfield;

    mutable tr_swarm_stats stats = {};

    uint8_t optimistic_unchoke_time_scaler = 0;

    bool is_running = false;

    tr_peerMgr* const manager;

    tr_torrent* const tor;

    std::vector<std::unique_ptr<tr_webseed>> webseeds;

    Peers peers;

    // depends-on: tor
    std::unique_ptr<WishlistController> wishlist_controller;

    Pool connectable_pool;

    tr_peerMsgs* optimistic = nullptr; /* the optimistic peer, or nullptr if none */

    std::function<tr_port()> const get_client_advertised_port = [this] {
        return tor->session->advertisedPeerPort();
    };

private:
    void rebuild_webseeds()
    {
        auto const n = tor->webseed_count();

        webseeds.clear();
        webseeds.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            webseeds.emplace_back(tr_webseed::create(*tor, tor->webseed(i), &tr_swarm::peer_callback_webseed, this));
        }
        webseeds.shrink_to_fit();

        stats.active_webseed_count = 0;
    }

    void add_strike(tr_peer* peer) const
    {
        tr_logAddTraceSwarm(
            this,
            fmt::format("increasing peer {} strike count to {}", peer->display_name(), peer->strikes + 1));

        if (++peer->strikes >= MaxBadPiecesPerPeer) {
            peer->ban();
            tr_logAddTraceSwarm(this, fmt::format("banning peer {}", peer->display_name()));
        }
    }

    void stop()
    {
        auto const lock = unique_lock();

        is_running = false;
        remove_all_peers();
        wishlist_controller.reset();
        introducer_store_ = {}; // frees it; peers' PEX refills it after a restart
        for (auto& [sockaddr, peer_info] : connectable_pool) {
            peer_info->destroy_handshake();
            peer_info->reset_holepunch_attempts();
        }
    }

    static void maybe_send_cancel_request(tr_peer* peer, tr_block_index_t block, tr_peer const* muted)
    {
        if (peer != nullptr && peer != muted) {
            peer->maybe_cancel_block_request(block);
        }
    }

    void cancel_all_requests_for_block(tr_block_index_t block, tr_peer const* no_notify)
    {
        for (auto const& peer : peers) {
            maybe_send_cancel_request(peer.get(), block, no_notify);
        }
    }

    void mark_all_upload_only_flag_dirty() noexcept
    {
        pool_is_all_upload_only_.reset();
    }

    void on_torrent_doomed()
    {
        auto const lock = unique_lock();
        stop();
        tor->swarm = nullptr;
        delete this;
    }

    void on_torrent_done()
    {
        std::ranges::for_each(peers, [](auto const& peer) { peer->set_interested(false); });
        wishlist_controller.reset();
    }

    void on_swarm_is_all_upload_only()
    {
        auto const lock = unique_lock();

        for (auto const& [socket_address, peer_info] : connectable_pool) {
            peer_info->set_upload_only();
        }

        mark_all_upload_only_flag_dirty();
    }

    void on_piece_completed(tr_piece_index_t piece)
    {
        bool piece_came_from_peers = false;

        for (auto const& peer : peers) {
            // notify the peer that we now have this piece
            peer->on_piece_completed(piece);

            if (!piece_came_from_peers) {
                piece_came_from_peers = peer->blame.test(piece);
            }
        }

        if (piece_came_from_peers) /* webseed downloads don't belong in announce totals */
        {
            tr_announcerAddBytes(tor, TR_ANN_DOWN, tor->piece_size(piece));
        }
    }

    void on_got_bad_piece(tr_piece_index_t piece)
    {
        auto const maybe_add_strike = [this, piece](tr_peer* const peer) {
            if (peer->blame.test(piece)) {
                tr_logAddTraceSwarm(
                    this,
                    fmt::format(
                        "peer {} contributed to corrupt piece ({}); now has {} strikes",
                        peer->display_name(),
                        piece,
                        peer->strikes + 1));
                add_strike(peer);
            }
        };

        auto const byte_count = tor->piece_size(piece);

        for (auto const& peer : peers) {
            maybe_add_strike(peer.get());
        }

        for (auto const& webseed : webseeds) {
            maybe_add_strike(webseed.get());
        }

        tr_announcerAddBytes(tor, TR_ANN_CORRUPT, byte_count);
    }

    void on_got_metainfo()
    {
        // the webseed list may have changed...
        rebuild_webseeds();

        for (auto const& peer : peers) {
            peer->on_torrent_got_metainfo();
        }
    }

    void on_torrent_started();
    void on_torrent_stopped();

    // ---

    static void peer_callback_webseed(tr_peer* const peer, tr_peer_event const& event, void* const vs)
    {
        TR_ASSERT(peer != nullptr);
        auto* s = static_cast<tr_swarm*>(vs);
        auto const lock = s->unique_lock();

        // NOLINTBEGIN(readability-trivial-switch)
        switch (event.type) {
        case tr_peer_event::Type::ClientGotPieceData:
            s->tor->add_downloaded(event.length, tr_time());
            break;

        default:
            peer_callback_common(peer, event, s);
            break;
        }
        // NOLINTEND(readability-trivial-switch)
    }

    static void peer_callback_common(tr_peer* const peer, tr_peer_event const& event, tr_swarm* const s)
    {
        switch (event.type) {
        case tr_peer_event::Type::ClientSentRequest:
            {
                auto* const tor = s->tor;
                auto const loc_begin = tor->piece_loc(event.pieceIndex, event.offset);
                auto const loc_end = tor->piece_loc(event.pieceIndex, event.offset, event.length);
                auto const span = tr_block_span_t{ .begin = loc_begin.block, .end = loc_end.block };
                s->sent_request(tor, peer, span);
            }
            break;

        case tr_peer_event::Type::ClientGotRej:
            {
                auto* const tor = s->tor;
                auto const loc = tor->piece_loc(event.pieceIndex, event.offset);
                s->got_reject(tor, peer, loc.block);
            }
            break;

        case tr_peer_event::Type::ClientGotBlock:
            {
                // Stop asking peers for this block. It doesn't count as
                // data we have until tr_torrent::on_block_written() runs.
                auto* const tor = s->tor;
                auto const loc = tor->piece_loc(event.pieceIndex, event.offset);
                s->cancel_all_requests_for_block(loc.block, peer);
                peer->blame.set(loc.piece);
                s->got_block(tor, loc.block);
            }
            break;

        default:
            TR_ASSERT_MSG(false, "This should be unreachable code");
            break;
        }
    }

    void on_got_port(tr_peerMsgs* const msgs, tr_peer_event const& event)
    {
        auto info_this = msgs->peer_info;
        TR_ASSERT(info_this->is_connected());
        TR_ASSERT(info_this->listen_port() != event.port);

        // we already know about this peer
        if (auto const it_that = connectable_pool.find({ info_this->listen_address(), event.port });
            it_that != std::end(connectable_pool)) {
            auto const info_that = it_that->second;
            TR_ASSERT(it_that->first == info_that->listen_socket_address());
            TR_ASSERT(it_that->first.address() == info_this->listen_address());
            TR_ASSERT(it_that->first.port() != info_this->listen_port());

            // if there is an existing connection to this peer, keep the better one
            if (info_that->is_connected() && on_got_port_duplicate_connection(msgs, info_that)) {
                goto EXIT; // NOLINT cppcoreguidelines-avoid-goto
            }

            // merge the peer info objects
            info_this->merge(*info_that);

            // info_that will be replaced by info_this later, so decrement stat
            --stats.known_peer_from_count[info_that->from_first()];
        }

        // erase the old peer info entry
        stats.known_peer_from_count[info_this->from_first()] -= connectable_pool.erase(info_this->listen_socket_address());

        // set new listen port
        info_this->set_listen_port(event.port);

        // insert or replace the peer info ptr at the target location
        ++stats.known_peer_from_count[info_this->from_first()];
        connectable_pool.insert_or_assign(info_this->listen_socket_address(), std::move(info_this));

EXIT:
        mark_all_upload_only_flag_dirty();
    }

    bool on_got_port_duplicate_connection(tr_peerMsgs* const msgs, std::shared_ptr<tr_peer_info> info_that)
    {
        auto const info_this = msgs->peer_info;

        TR_ASSERT(info_that->is_connected());

        if (CompareAtomsByUsefulness(*info_this, *info_that)) {
            auto const it = std::ranges::find_if(peers, [&info_that](auto const& peer) {
                return peer->peer_info == info_that;
            });
            TR_ASSERT(it != std::ranges::end(peers));
            (*it)->disconnect_soon();

            return false;
        }

        info_that->merge(*info_this);
        msgs->disconnect_soon();
        stats.known_peer_from_count[info_this->from_first()] -= connectable_pool.erase(info_this->listen_socket_address());

        return true;
    }

    // ---

    // number of bad pieces a peer is allowed to send before we ban them
    static auto constexpr MaxBadPiecesPerPeer = 5U;

    std::array<sigslot::scoped_connection, 8> const tags_;

    mutable std::optional<bool> pool_is_all_upload_only_;

    bep55::HolepunchIntroducerStore introducer_store_;
};

// ---

struct tr_peerMgr {
private:
    static auto constexpr BandwidthTimerPeriod = 500ms;
    static auto constexpr PeerInfoPeriod = 1min;
    static auto constexpr RechokePeriod = 10s;

    // Max number of outbound peer connections to initiate.
    // This throttle is an arbitrary number to avoid overloading routers.
    static auto constexpr MaxConnectionsPerSecond = size_t{ 18U };
    static auto constexpr MaxConnectionsPerPulse = size_t{ MaxConnectionsPerSecond * BandwidthTimerPeriod / 1s };

    // Building a peer candidate list is expensive, so cache it across pulses.
    // We want to cache it long enough to avoid excess CPU cycles,
    // but short enough that the data isn't too stale.
    static auto constexpr OutboundCandidatesListTtl = BandwidthTimerPeriod * 4U;

    // How big the candidate list should be when we create it.
    static auto constexpr OutboundCandidateListCapacity = MaxConnectionsPerPulse * OutboundCandidatesListTtl /
        BandwidthTimerPeriod;

public:
    // The peers we might try connecting to in the next few seconds.
    // This list is cached between pulses so use resilient keys, e.g.
    // a `tr_torrent_id_t` instead of a `tr_torrent*` that can be freed.
    using OutboundCandidates = small::
        max_size_vector<std::pair<tr_torrent_id_t, tr_socket_address>, OutboundCandidateListCapacity>;

    explicit tr_peerMgr(
        tr_session* session_in,
        tr::TimerMaker& timer_maker,
        tr_torrents& torrents,
        tr::Blocklists const& blocklist)
        : session{ session_in }
        , torrents_{ torrents }
        , blocklists_{ blocklist }
        , handshake_mediator_{ *session, timer_maker, torrents }
        , bandwidth_timer_{ timer_maker.create([this] { bandwidth_pulse(); }) }
        , peer_info_timer_{ timer_maker.create([this] { peer_info_pulse(); }) }
        , rechoke_timer_{ timer_maker.create([this] { rechoke_pulse(); }) }
        , blocklists_tag_{ blocklist.observe_changes([this] { on_blocklists_changed(); }) }
    {
        bandwidth_timer_->start_repeating(BandwidthTimerPeriod);
        peer_info_timer_->start_repeating(PeerInfoPeriod);
        rechoke_timer_->start_repeating(RechokePeriod);
    }

    tr_peerMgr(tr_peerMgr&&) = delete;
    tr_peerMgr(tr_peerMgr const&) = delete;
    tr_peerMgr& operator=(tr_peerMgr&&) = delete;
    tr_peerMgr& operator=(tr_peerMgr const&) = delete;

    [[nodiscard]] auto unique_lock() const
    {
        return session->unique_lock();
    }

    ~tr_peerMgr()
    {
        auto const lock = unique_lock();
        incoming_handshakes.clear();
    }

    void stop_bandwidth_timer()
    {
        bandwidth_timer_->stop();
    }

    // The peers and webseeds sending to us over all torrents, and how fast they deliver. Peer
    // rates are averaged over seconds, so the count is kept for a quarter second instead of
    // being taken on every request.
    [[nodiscard]] tr_peerMgrSenders const& senders(uint64_t const now_msec, bool const refresh = false)
    {
        static auto constexpr MaxAgeMsec = uint64_t{ 250U };
        if (refresh || senders_at_msec_ == 0U || now_msec - senders_at_msec_ >= MaxAgeMsec) {
            ++senders_id_;
            senders_ = count_senders(now_msec);
            senders_at_msec_ = now_msec;
        }
        return senders_;
    }

    // How many blocks `peer` may have requested and not yet received, out of `requestable`.
    [[nodiscard]] size_t request_share_blocks(tr_peer const& peer, uint64_t const requestable, uint64_t const now_msec)
    {
        auto all = senders(now_msec);
        auto rate = peer.sender_rate_byps;

        // A peer the count missed, such as one that unchoked us since, adds itself.
        if (peer.sender_count_id != all.id) {
            rate = peer.get_piece_speed(now_msec, tr_direction::PeerToClient).base_quantity();
            ++all.count;
            all.rate_byps += rate;
        }

        return tr_peerMgrRequestShareBlocks(requestable, all, rate);
    }

    [[nodiscard]] tr_swarm* get_existing_swarm(tr_sha1_digest_t const& hash) const
    {
        auto const* const tor = torrents_.get(hash);
        return tor == nullptr ? nullptr : tor->swarm;
    }

    tr_session* const session;
    tr_torrents& torrents_;
    tr::Blocklists const& blocklists_;
    Handshakes incoming_handshakes;

    HandshakeMediator handshake_mediator_;

private:
    void bandwidth_pulse();
    void trace_pulse(std::chrono::steady_clock::time_point pulse_began);
    void make_new_peer_connections();
    void peer_info_pulse();
    void rechoke_pulse() const;
    void reconnect_pulse();

    void on_blocklists_changed() const
    {
        /* we cache whether or not a peer is blocklisted...
           since the blocklist has changed, erase that cached value */
        for (auto const* const tor : torrents_) {
            for (auto const& peer_info : tor->swarm->connectable_pool | std::views::values) {
                peer_info->set_blocklisted_dirty();
            }

            for (auto const& peer : tor->swarm->peers) {
                peer->peer_info->set_blocklisted_dirty();
                if (peer->peer_info->is_blocklisted(blocklists_)) {
                    peer->disconnect_soon();
                    tr_logAddDebugTor(tor, fmt::format("Peer {} blocked in blocklists update", peer->display_name()));
                }
            }
        }
    }

    // A peer sends to us when it unchokes us and we want its pieces; a webseed, when it is
    // delivering or has blocks requested. Only torrents that can request blocks count.
    [[nodiscard]] tr_peerMgrSenders count_senders(uint64_t const now_msec)
    {
        auto senders = tr_peerMgrSenders{ .id = senders_id_ };
        auto const add = [&senders, now_msec](tr_peer& peer) {
            peer.sender_count_id = senders.id;
            peer.sender_rate_byps = peer.get_piece_speed(now_msec, tr_direction::PeerToClient).base_quantity();
            ++senders.count;
            senders.rate_byps += peer.sender_rate_byps;
        };

        for (auto const* const tor : torrents_) {
            if (tor->is_done() || !tor->has_metainfo() || !tor->client_can_download() ||
                session->local_data.admin_op_pending(tor->id())) {
                continue;
            }

            for (auto const& peer : tor->swarm->peers) {
                if (peer->is_active(tr_direction::PeerToClient) && !peer->is_disconnecting()) {
                    add(*peer);
                }
            }

            for (auto const& webseed : tor->swarm->webseeds) {
                if (webseed->active_req_count(tr_direction::ClientToPeer) != 0U ||
                    webseed->get_piece_speed(now_msec, tr_direction::PeerToClient).base_quantity() != 0U) {
                    add(*webseed);
                }
            }
        }

        return senders;
    }

    OutboundCandidates outbound_candidates_;

    tr_peerMgrSenders senders_;
    uint64_t senders_at_msec_ = 0U;
    uint64_t senders_id_ = 0U;

    std::unique_ptr<tr::Timer> const bandwidth_timer_;
    std::unique_ptr<tr::Timer> const peer_info_timer_;
    std::unique_ptr<tr::Timer> const rechoke_timer_;

    sigslot::scoped_connection blocklists_tag_;
};

// --- tr_peer virtual functions

tr_peer::tr_peer(tr_torrent const& tor)
    : session{ tor.session }
    , swarm{ tor.swarm }
    , blame{ tor.piece_count() }
    , active_requests_{ tor.block_count() }
{
}

tr_peer::~tr_peer()
{
    clear_active_requests();
}

void tr_peer::set_active_requests(tr_block_span_t const span, bool const requested)
{
    auto const previous = active_requests_.count();
    active_requests_.set_span(span.begin, span.end, requested);
    session->update_active_request_count(previous, active_requests_.count());
}

void tr_peer::clear_active_requests() noexcept
{
    session->update_active_request_count(active_requests_.count(), 0U);
    active_requests_.set_has_none();
}

// ---

tr_peerMgr* tr_peerMgrNew(tr_session* session)
{
    return new tr_peerMgr{ session, session->timerMaker(), session->torrents(), session->blocklist() };
}

void tr_peerMgrFree(tr_peerMgr const* const manager)
{
    delete manager;
}

// --- Session trace: see session-trace.h. These rows are written once a second:
//   S  the session
//   D  outgoing connection attempts, for unfinished and for finished torrents
//   G  running torrents and their known peers, grouped by finished-or-not
//      and by priority
//   T  each running torrent that is unfinished or has peers
//   P  each peer
// Counts of events are totals since the session started.

namespace
{
namespace trace_helpers
{
using tr::trace::add_row;
using tr::trace::msec;

// Totals of tr_peerMgrGetNextRequests() calls for one torrent.
struct RequestCounts {
    uint64_t calls = 0U;
    // blocks the callers asked for
    uint64_t wanted = 0U;
    // blocks left of those after the disk write budget and the peer's share of it
    uint64_t allowed = 0U;
    // blocks the wishlist then handed out
    uint64_t granted = 0U;
    // calls that found the budget spent
    uint64_t budget_spent = 0U;
    // calls that the peer's share cut short
    uint64_t share_cut = 0U;
};

// Totals of outgoing connection attempts.
struct DialCounts {
    // places taken in the list of peers to dial next
    uint64_t listed = 0U;
    // listed peers that were connected or handshaking when their turn came
    uint64_t stale = 0U;
    // candidates dropped because their torrent had no free slot for them
    uint64_t no_slot = 0U;
    // listed peers not dialed: the session had no socket to spare
    uint64_t skipped_limit = 0U;
    // not dialed: no socket could be made
    uint64_t no_io = 0U;
    // dialed, by the transport tried first
    uint64_t started_utp = 0U;
    uint64_t started_tcp = 0U;
    uint64_t started_holepunch = 0U;
    // handshakes that connected, by the transport they ended on
    uint64_t ok_utp = 0U;
    uint64_t ok_tcp = 0U;
    // handshakes that failed with nothing read from the peer, by the
    // transport they ended on
    uint64_t failed_utp = 0U;
    uint64_t failed_tcp = 0U;
    // handshakes that failed after the peer sent something
    uint64_t failed_talked = 0U;
};

// What a set of known peers is doing.
struct PoolCounts {
    size_t size = 0U;
    size_t handshaking = 0U;
    // never dialed
    size_t never_tried = 0U;
    // connected or dialed at least once since last exchanging piece data, to no use
    size_t fruitless = 0U;
    // the last dial reached nobody
    size_t unreachable = 0U;
    // could be dialed now
    size_t candidates = 0U;

    void add(PoolCounts const& that) noexcept
    {
        size += that.size;
        handshaking += that.handshaking;
        never_tried += that.never_tried;
        fruitless += that.fruitless;
        unreachable += that.unreachable;
        candidates += that.candidates;
    }
};

// Running torrents that are alike in being finished or not and in priority.
struct GroupCounts {
    size_t torrents = 0U;
    size_t with_pool = 0U;
    size_t with_peers = 0U;
    size_t peers = 0U;
    size_t utp_peers = 0U;
    PoolCounts pool;
};

// Session thread only.
struct State {
    using Clock = tr::trace::Clock;

    std::optional<Clock::time_point> last_pulse_began;
    // The longest of each since the last snapshot.
    Clock::duration max_pulse_gap = {};
    Clock::duration max_pulse_duration = {};
    uint64_t pulses = 0U;
    uint64_t refills = 0U;
    std::unordered_map<tr_torrent_id_t, RequestCounts> requests;

    // Indexed by whether the torrent is finished.
    std::array<DialCounts, 2> dial;
    // Rebuilds of the list of peers to dial next, and the candidates they chose from.
    uint64_t candidate_rebuilds = 0U;
    uint64_t candidates_seen = 0U;
    // Rebuilds that could list nobody, or only downloading torrents' peers,
    // because the session was near its peer limit.
    uint64_t rebuilds_at_peer_limit = 0U;
    uint64_t rebuilds_downloads_only = 0U;
    // Incoming handshakes, by how they ended.
    uint64_t incoming_ok_utp = 0U;
    uint64_t incoming_ok_tcp = 0U;
    uint64_t incoming_failed = 0U;
};

[[nodiscard]] State& state()
{
    static auto instance = State{};
    return instance;
}

void write_header()
{
    auto header = std::string{};
    add_row(
        header,
        "#S",
        "t_ms",
        "gap_ms",
        "pulse_ms",
        "thread_user_ms",
        "thread_sys_ms",
        "voluntary_switches",
        "involuntary_switches",
        "major_faults",
        "budget_blk",
        "queued_write_bytes",
        "in_flight",
        "spare_blk",
        "refill_blk",
        "senders",
        "senders_byps",
        "down_limit_byps",
        "down_piece_byps",
        "down_raw_byps",
        "up_limit_byps",
        "up_piece_byps",
        "up_raw_byps",
        "write_runs",
        "blocks_written",
        "hashes_buf",
        "hashes_disk",
        "read_runs",
        "blocks_read",
        "refills",
        "peers",
        "torrents",
        "open_sockets",
        "peer_limit",
        "incoming_handshakes",
        "incoming_ok_utp",
        "incoming_ok_tcp",
        "incoming_failed",
        "candidate_rebuilds",
        "candidates_seen",
        "rebuilds_at_peer_limit",
        "rebuilds_downloads_only",
        "utp_on",
        "tcp_on",
        "snapshot_us");
    add_row(
        header,
        "#D",
        "t_ms",
        "class",
        "listed",
        "stale",
        "no_slot",
        "skipped_limit",
        "no_io",
        "started_utp",
        "started_tcp",
        "started_holepunch",
        "ok_utp",
        "ok_tcp",
        "failed_utp",
        "failed_tcp",
        "failed_talked");
    add_row(
        header,
        "#G",
        "t_ms",
        "class",
        "prio",
        "torrents",
        "with_pool",
        "with_peers",
        "peers",
        "utp_peers",
        "pool",
        "handshaking",
        "never_tried",
        "fruitless",
        "unreachable",
        "candidates");
    add_row(
        header,
        "#T",
        "t_ms",
        "tor",
        "down_piece_byps",
        "down_raw_byps",
        "up_piece_byps",
        "up_raw_byps",
        "left_bytes",
        "can_dl",
        "admin_op",
        "peers",
        "senders",
        "unchoked",
        "interested",
        "utp",
        "seeds",
        "webseeds",
        "in_flight",
        "desired",
        "pool",
        "limit_byps",
        "session_limits",
        "prio",
        "req_calls",
        "req_wanted",
        "req_allowed",
        "req_granted",
        "req_budget_spent",
        "req_share_cut",
        "handshaking",
        "never_tried",
        "fruitless",
        "unreachable",
        "candidates");
    add_row(
        header,
        "#P",
        "t_ms",
        "tor",
        "done",
        "peer",
        "utp",
        "enc",
        "incoming",
        "seed",
        "choked",
        "interested",
        "peer_choked",
        "peer_interested",
        "sender",
        "down_byps",
        "up_byps",
        "in_flight",
        "desired",
        "share",
        "reqq",
        "peer_requests",
        "inbuf",
        "outbuf",
        "read_on",
        "bw_left",
        "blocks",
        "timeouts",
        "rejects",
        "chokes",
        "not_interested",
        "requests_in",
        "requests_refused",
        "has_pieces",
        "n_pieces",
        "rtt_us",
        "cwnd",
        "rexmit",
        "payload",
        "path_mtu",
        "delay_ours_us",
        "delay_theirs_us",
        "mtu_probes",
        "mtu_probes_lost",
        "utp_rcvbuf",
        "utp_mtu_ceiling",
        "utp_cwnd_limited_ms",
        "utp_rwnd_limited_ms",
        "utp_app_limited_ms",
        "utp_loss_cuts",
        "utp_loss_cut_bytes",
        "utp_delay_cut_bytes",
        "utp_duplicates",
        "client");
    tr::trace::write(header);
}

// The torrent's counts, or nullptr if the trace is off.
[[nodiscard]] RequestCounts* request_counts(tr_torrent_id_t const id)
{
    return tr::trace::enabled() ? &state().requests[id] : nullptr;
}

[[nodiscard]] DialCounts& dial_counts(tr_torrent const& tor)
{
    return state().dial[tor.is_done() ? 1U : 0U];
}

[[nodiscard]] constexpr int flag(bool const b) noexcept
{
    return b ? 1 : 0;
}

// -1 for no limit.
[[nodiscard]] int64_t limit_byps(std::optional<tr::Values::Speed> const& limit) noexcept
{
    return limit ? static_cast<int64_t>(limit->base_quantity()) : -1;
}

// A peer names its own client, so keep the name to one short field.
[[nodiscard]] std::string client_field(std::string_view const name)
{
    static auto constexpr MaxLen = size_t{ 40U };
    auto ret = std::string{ name.substr(0U, MaxLen) };
    std::ranges::replace_if(ret, [](unsigned char const ch) { return ch < 0x20U || ch == 0x7FU; }, '?');
    return ret;
}

// -1 for what the transport doesn't report.
template<typename T>
[[nodiscard]] constexpr int64_t or_unknown(std::optional<T> const& val) noexcept
{
    return val ? static_cast<int64_t>(*val) : -1;
}
} // namespace trace_helpers
} // namespace

// ---

/**
 * REQUESTS
 *
 * There are two data structures associated with managing block requests:
 *
 * 1. tr_swarm::active_requests, an opaque class that tracks what requests
 *    we currently have, i.e. which blocks and from which peers.
 *    This is used for cancelling requests that have been waiting
 *    for too long and avoiding duplicate requests.
 *
 * 2. tr_swarm::wishlist, a class that tracks the pieces that we want to
 *    request. It's used to decide which blocks to return next when
 *    tr_peerMgrGetNextRequests() is called.
 */

// NOLINTNEXTLINE(misc-const-correctness)
std::vector<tr_block_span_t> tr_peerMgrGetNextRequests(tr_torrent* torrent, tr_peer const* peer, size_t numwant)
{
    TR_PROFILE_SCOPE("peer.next_requests");
    TR_ASSERT(!torrent->is_done());

    if (torrent->session->local_data.admin_op_pending(torrent->id())) {
        return {};
    }

    auto* const trace = trace_helpers::request_counts(torrent->id());
    if (trace != nullptr) {
        ++trace->calls;
        trace->wanted += numwant;
    }

    // From a refill the budget turned away to the next one it admits.
    // Session thread only.
    static auto budget_full = tr::profile::Interval{ "stall.write_budget_full" };

    // Keep the session's in-flight data under its disk budget. Every
    // requester comes through here, so this is the one place to clamp.
    if (auto const spare = torrent->session->spare_request_blocks(); spare) {
        // Each peer asks for seconds of data, so many peers can want far more than the budget.
        // Capping each peer at its share keeps the first peer in a refill pass from taking every
        // spare block while the others run dry. Queued writes hold part of the budget, so only
        // the rest is shared.
        auto const requestable = uint64_t{ *spare } + torrent->session->active_request_count();
        auto const share = torrent->swarm->manager->request_share_blocks(*peer, requestable, tr_time_msec());
        auto const in_flight = peer->active_req_count(tr_direction::ClientToPeer);
        auto const share_left = share > in_flight ? share - in_flight : size_t{ 0U };
        if (*spare == 0U) {
            budget_full.start();
        } else {
            budget_full.stop();
        }

        // A peer cut short by its share asks again as its blocks arrive. While little is spare, refill
        // it as writes finish too: shares grow as writes drain. With more spare, a refill per finished
        // write would walk its torrent's peers for a few blocks each.
        auto const share_cut = share_left < std::min(numwant, *spare) &&
            *spare < torrent->session->request_refill_threshold_blocks();
        if (share_cut || *spare == 0U) {
            torrent->session->defer_requests(torrent->id());
        }

        if (trace != nullptr) {
            if (*spare == 0U) {
                ++trace->budget_spent;
            } else if (share_left < std::min(numwant, *spare)) {
                ++trace->share_cut;
            }
        }

        numwant = std::min({ numwant, *spare, share_left });
    }

    if (trace != nullptr) {
        trace->allowed += numwant;
    }

    if (auto const& controller = torrent->swarm->wishlist_controller) {
        auto spans = controller->next(numwant, [peer](tr_piece_index_t p) { return peer->has_piece(p); });
        if (trace != nullptr) {
            for (auto const& span : spans) {
                trace->granted += span.end - span.begin;
            }
        }
        return spans;
    }

    return {};
}

// --- BEP 55: Holepunch extension ---

namespace
{

[[nodiscard]] tr_peerMsgs* find_connected_peer(tr_swarm const* const swarm, tr_socket_address const& addr)
{
    for (auto const& peer : swarm->peers) {
        if (peer->socket_address() == addr) {
            return peer.get();
        }

        // Inbound peers are tracked by their ephemeral source port, while
        // rendezvous targets come from PEX and use the advertised listen port.
        if (peer->peer_info && peer->peer_info->listen_socket_address() == addr) {
            return peer.get();
        }
    }
    return nullptr;
}

// BEP 55: Find a connected peer that introduced the given target endpoint via PEX
// and supports holepunch. Returns nullptr if no suitable introducer is found.
[[nodiscard]] tr_peerMsgs* find_holepunch_introducer(tr_torrent const* const tor, tr_socket_address const& target_endpoint)
{
    auto const* const s = tor->swarm;
    if (s == nullptr) {
        return nullptr;
    }

    auto const lock = s->unique_lock();
    auto const& store = s->introducer_store();

    auto introducer_addr = store.find_introducer(target_endpoint);
    if (!introducer_addr) {
        return nullptr;
    }

    auto* peer = find_connected_peer(s, *introducer_addr);
    if (peer == nullptr) {
        tr_logAddTraceTor(
            tor,
            fmt::format(
                "BEP 55: introducer {} for {} not currently connected",
                introducer_addr->display_name(),
                target_endpoint.display_name()));
        return nullptr;
    }

    if (!peer->can_ut_holepunch()) {
        tr_logAddTraceTor(
            tor,
            fmt::format(
                "BEP 55: introducer {} for {} connected but no holepunch support",
                introducer_addr->display_name(),
                target_endpoint.display_name()));
        return nullptr;
    }

    tr_logAddTraceTor(
        tor,
        fmt::format("BEP 55: found introducer {} for {}", introducer_addr->display_name(), target_endpoint.display_name()));
    return peer;
}

} // anonymous namespace

// NOLINTNEXTLINE(misc-const-correctness)
void tr_peerMgrHandleHolepunchRendezvous(tr_torrent* tor, tr_peerMsgs& sender, tr_socket_address const& target_endpoint)
{
    auto const* const s = tor->swarm;
    if (s == nullptr || !s->is_running) {
        return;
    }

    auto const lock = s->unique_lock();

    if (tor->is_private()) {
        tr_logAddDebugTor(tor, "BEP 55: ignoring rendezvous on private torrent");
        return;
    }

    if (!sender.can_ut_holepunch()) {
        tr_logAddTraceTor(
            tor,
            fmt::format("BEP 55: rendezvous sender {} does not support holepunch", sender.socket_address().display_name()));
        return;
    }

    auto* target = find_connected_peer(s, target_endpoint);
    if (target == nullptr) {
        tr_logAddTraceTor(tor, fmt::format("BEP 55: rendezvous target {} not connected", target_endpoint.display_name()));
        sender.send_ut_holepunch(bep55::MsgError, target_endpoint, bep55::ErrNotConnected);
        return;
    }

    if (!target->can_ut_holepunch()) {
        tr_logAddTraceTor(
            tor,
            fmt::format("BEP 55: rendezvous target {} does not support holepunch", target_endpoint.display_name()));
        sender.send_ut_holepunch(bep55::MsgError, target_endpoint, bep55::ErrNoSupport);
        return;
    }

    // Match libtorrent (refuse when target == sender) rather than BEP 55's literal
    // wording ("target belongs to the relay"). The literal reading, an
    // is_local_peer_endpoint(target) check, would be dead code: we never connect to
    // ourselves (handshake.cc), so a self-endpoint target hits ErrNotConnected above
    // before we reach this. Seen real peers in swarms ask us to introduce them to
    // themselves. Not sure why they do it, but libtorrent guards the same case.
    if (target == &sender) {
        tr_logAddDebugTor(
            tor,
            fmt::format(
                "BEP 55: rendezvous sender {} is its own target, sending ErrNoSelf",
                sender.socket_address().display_name()));
        sender.send_ut_holepunch(bep55::MsgError, target_endpoint, bep55::ErrNoSelf);
        return;
    }

    sender.send_ut_holepunch(bep55::MsgConnect, target_endpoint);
    tr_logAddDebugTor(
        tor,
        fmt::format(
            "BEP 55: relay: sent MsgConnect to initiator {} (target={})",
            sender.socket_address().display_name(),
            target_endpoint.display_name()));

    // Use the observed remote endpoint (NAT-external port), not the self-reported
    // listen port. Matches libtorrent's remote().
    target->send_ut_holepunch(bep55::MsgConnect, sender.socket_address());
    tr_logAddDebugTor(
        tor,
        fmt::format(
            "BEP 55: relay: sent MsgConnect to target {} (initiator={})",
            target_endpoint.display_name(),
            sender.socket_address().display_name()));
}

// --- BEP 55: PEX Provenance Store ---

// NOLINTNEXTLINE(misc-const-correctness)
void tr_peerMgrRecordPexIntroducers(
    tr_torrent* const tor,
    tr_socket_address const& sender_socket_address,
    std::span<tr_pex const> const pex)
{
    if (!tor->allows_pex() || tor->is_private()) {
        return;
    }

    tr_swarm* s = tor->swarm;
    if (s == nullptr) {
        return;
    }

    auto const lock = s->unique_lock();
    auto& store = s->introducer_store();

    for (auto const& p : pex) {
        if (p.socket_address.address() == sender_socket_address.address()) {
            tr_logAddTraceTor(
                tor,
                fmt::format("BEP 55: PEX: filtered self-advertisement from {}", sender_socket_address.display_name()));
            continue;
        }

        store.record(p.socket_address, sender_socket_address);
    }
}

// ---

namespace
{
namespace handshake_helpers
{
void create_bit_torrent_peer(
    tr_torrent& tor,
    std::shared_ptr<tr_peerIo> io,
    std::shared_ptr<tr_peer_info> peer_info,
    tr_peer_id_t peer_id)
{
    TR_ASSERT(peer_info);
    TR_ASSERT(tor.swarm != nullptr);

    tr_swarm* swarm = tor.swarm;

    auto const
        msgs = tr_peerMsgs::create(tor, std::move(peer_info), std::move(io), peer_id, &tr_swarm::peer_callback_bt, swarm);
    swarm->peers.emplace_back(msgs);

    ++swarm->stats.peer_count;
    ++swarm->stats.peer_from_count[msgs->peer_info->from_first()];

    TR_ASSERT(swarm->stats.peer_count == swarm->peerCount());
    TR_ASSERT(swarm->stats.peer_from_count[msgs->peer_info->from_first()] <= swarm->stats.peer_count);
}

[[nodiscard]] bool is_local_peer_endpoint(tr_session const& session, tr_socket_address const& endpoint)
{
    auto const& address = endpoint.address();
    // Peer endpoints advertised via tracker/PEX use our externally-visible
    // peer port, which can differ from the local bind port after port mapping.
    if (endpoint.port() != session.advertisedPeerPort()) {
        return false;
    }

    if (auto const global_address = session.global_address(address.type); global_address && address == *global_address) {
        return true;
    }

    // The source address (outbound socket address) is available immediately at
    // startup, whereas the global address is discovered asynchronously via HTTP
    // IP-check services or tracker responses. Check source_address too so we
    // can detect our own address during the startup window before the global
    // address is populated.
    if (auto const source_address = session.source_address(address.type); source_address && address == *source_address) {
        return true;
    }

    auto const bind_address = session.bind_address(address.type);
    return !bind_address.is_any() && address == bind_address;
}

/* FIXME: this is kind of a mess. */
[[nodiscard]] bool on_handshake_done(tr_peerMgr* const manager, tr_handshake::Result const& result)
{
    auto const lock = manager->unique_lock();

    TR_ASSERT(result.io != nullptr);
    auto const& socket_address = result.io->socket_address();
    auto const* const swarm = manager->get_existing_swarm(result.io->torrent_hash());
    auto info = swarm != nullptr ? swarm->get_existing_peer_info(socket_address) : std::shared_ptr<tr_peer_info>{};

    if (result.io->is_incoming()) {
        manager->incoming_handshakes.erase(socket_address);
    } else if (info) {
        info->destroy_handshake();
    }

    if (swarm == nullptr || !swarm->is_running) {
        return false;
    }

    auto* const tor = swarm->tor;

    {
        auto& trace = trace_helpers::state();
        auto const utp = result.io->is_utp();
        if (result.io->is_incoming()) {
            if (!result.is_connected) {
                ++trace.incoming_failed;
            } else {
                ++(utp ? trace.incoming_ok_utp : trace.incoming_ok_tcp);
            }
        } else {
            auto& dial = trace_helpers::dial_counts(*tor);
            if (result.is_connected) {
                ++(utp ? dial.ok_utp : dial.ok_tcp);
            } else if (result.read_anything_from_peer) {
                ++dial.failed_talked;
            } else {
                ++(utp ? dial.failed_utp : dial.failed_tcp);
            }
        }
    }

    if (!result.is_connected) {
        // A connection born from a holepunch (uTP rendezvous) must not itself
        // re-trigger a new rendezvous when it fails, or we get
        // connect->fail->rendezvous->connect loops. Mirrors libtorrent's
        // !m_holepunch_mode guard. Capture before the flag is reset below.
        // An incoming handshake from the peer we are punching shares its pool entry,
        // so only our own dials count as punches.
        auto const was_holepunch_attempt = !result.io->is_incoming() && info && info->is_holepunch_attempt();

        if (info && !info->is_connected()) {
            // Count holepunch failures for retry scheduling (same as libtorrent),
            // but don't mark the peer as unreachable — a NAT traversal failure
            // says nothing about the peer's reachability via other means.
            info->on_fruitless_connection();

            if (!was_holepunch_attempt && !result.read_anything_from_peer) {
                tr_logAddTraceSwarm(
                    swarm,
                    fmt::format(
                        "marking peer {} as unreachable... num_fruitless is {}",
                        info->display_name(),
                        info->fruitless_connection_count()));
                info->set_connectable(false);
            }
        }

        // BEP 55: retry failed punches quickly, before the NAT mapping/timing window is lost.
        // Only exit holepunch mode if the number of retries reached the maximum.
        if (was_holepunch_attempt && info && !info->can_fast_retry_holepunch()) {
            info->reset_holepunch_attempts();
        }

        // BEP 55: Rendezvous trigger — if a *direct* connection fails, try to find
        // a connected peer that introduced this endpoint via PEX and send a
        // rendezvous message through them, prompting the target to connect to us.
        // Skipped for holepunch-originated attempts (see was_holepunch_attempt) so a
        // failed rendezvous result doesn't spawn another rendezvous.
        if (!was_holepunch_attempt && info && !info->is_connected() && !result.io->is_incoming() && tor->allows_pex() &&
            tor->allows_holepunch()) {
            // Don't ask an introducer to relay a connection to ourselves.
            // The tracker/PEX may advertise our own address; the direct
            // connect correctly fails, but sending a rendezvous for our
            // own address wastes a round-trip (introducer returns ErrNoSelf)
            // or worse triggers a spurious holepunch connect back to us.
            if (result.peer_id ? *result.peer_id == tor->peer_id() : is_local_peer_endpoint(*tor->session, socket_address)) {
                tr_logAddTraceSwarm(
                    swarm,
                    fmt::format("BEP 55: skipping rendezvous for {} — it is our own address", info->display_name()));
            } else if (auto* const introducer = find_holepunch_introducer(tor, socket_address)) {
                introducer->send_ut_holepunch(bep55::MsgRendezvous, socket_address);
                tr_logAddDebugSwarm(
                    swarm,
                    fmt::format(
                        "BEP 55: direct connect to {} failed, sent rendezvous via introducer {}",
                        info->display_name(),
                        introducer->display_name()));
            } else {
                tr_logAddTraceSwarm(
                    swarm,
                    fmt::format("BEP 55: direct connect to {} failed, no holepunch introducer found", info->display_name()));
            }
        }

        return false;
    }

    if (result.io->is_incoming()) {
        info = std::make_shared<tr_peer_info>(
            socket_address.address(),
            0U,
            TR_PEER_FROM_INCOMING,
            swarm->get_client_advertised_port);
    }

    if (!info) {
        return false;
    }

    if (!result.io->is_incoming()) {
        info->set_connectable();
    }

    if (info->is_holepunch_attempt()) {
        info->set_utp_supported();
        tr_logAddDebugSwarm(swarm, fmt::format("BEP 55: holepunch connection to {} succeeded", info->display_name()));
    }
    info->reset_holepunch_attempts();

    // If we're connected via µTP, then we know the peer supports µTP...
    if (result.io->is_utp()) {
        info->set_utp_supported();
    }

    if (info->is_banned()) {
        tr_logAddTraceSwarm(swarm, fmt::format("banned peer {} tried to reconnect", info->display_name()));
        return false;
    }

    if (swarm->peerCount() >= tor->peer_limit()) // too many peers already
    {
        return false;
    }

    if (info->is_connected()) // we're already connected to this peer; do nothing
    {
        return false;
    }

    result.io->set_bandwidth(&tor->bandwidth());
    create_bit_torrent_peer(*tor, result.io, std::move(info), result.peer_id.value_or(tr_peer_id_t{}));

    return true;
}
} // namespace handshake_helpers
} // namespace

void tr_peerMgrAddIncoming(tr_peerMgr* manager, std::shared_ptr<tr_peer_socket> socket)
{
    using namespace handshake_helpers;

    auto const lock = manager->unique_lock();

    if (manager->blocklists_.contains(socket->address())) {
        tr_logAddTrace(fmt::format("Banned IP address '{}' tried to connect to us", socket->display_name()));
    } else if (!manager->incoming_handshakes.contains(socket->socket_address())) // we don't have a connection to them yet...
    {
        auto const& socket_address = socket->socket_address();
        auto* const session = manager->session;
        manager->incoming_handshakes.try_emplace(
            socket_address,
            &manager->handshake_mediator_,
            tr_peerIo::new_incoming(session, &session->top_bandwidth_, std::move(socket)),
            session->encryptionMode(),
            [manager](tr_handshake::Result const& result) { return on_handshake_done(manager, result); });
    }
}

// NOLINTNEXTLINE(misc-const-correctness)
size_t tr_peerMgrAddPex(tr_torrent* tor, tr_peer_from from, std::span<tr_pex const> const pex)
{
    size_t n_used = 0;
    tr_swarm* s = tor->swarm;
    auto const lock = s->manager->unique_lock();

    for (auto const& p : pex) {
        if (p.is_valid() && // safeguard against corrupt data
            !s->manager->blocklists_.contains(p.socket_address.address()) && p.is_valid_for_peers(from) &&
            from != TR_PEER_FROM_INCOMING) {
            s->ensure_info_exists(p.socket_address, p.flags, from);
            ++n_used;
        }
    }

    return n_used;
}

std::vector<tr_pex> tr_pex::from_compact_ipv4(std::span<std::byte const> const compact, std::span<uint8_t const> const added_f)
{
    size_t const n = compact.size() / tr_socket_address::CompactSockAddrBytes[TR_AF_INET];
    auto const* walk = compact.data();
    auto pex = std::vector<tr_pex>(n);

    for (size_t i = 0; i < n; ++i) {
        std::tie(pex[i].socket_address, walk) = tr_socket_address::from_compact_ipv4(walk);

        if (n == added_f.size()) {
            pex[i].flags = added_f[i];
        }
    }

    return pex;
}

std::vector<tr_pex> tr_pex::from_compact_ipv6(std::span<std::byte const> const compact, std::span<uint8_t const> const added_f)
{
    size_t const n = compact.size() / tr_socket_address::CompactSockAddrBytes[TR_AF_INET6];
    auto const* walk = compact.data();
    auto pex = std::vector<tr_pex>(n);

    for (size_t i = 0; i < n; ++i) {
        std::tie(pex[i].socket_address, walk) = tr_socket_address::from_compact_ipv6(walk);

        if (n == added_f.size()) {
            pex[i].flags = added_f[i];
        }
    }

    return pex;
}

// ---

namespace
{
namespace get_peers_helpers
{

[[nodiscard]] bool is_peer_interesting(tr_torrent const* tor, tr_peer_info const& info)
{
    TR_ASSERT(!std::empty(info.listen_port()));
    if (std::empty(info.listen_port())) {
        return false;
    }

    if (tor->is_done() && info.is_upload_only()) {
        return false;
    }

    if (info.is_blocklisted(tor->session->blocklist())) {
        return false;
    }

    if (info.is_banned()) {
        return false;
    }

    return true;
}

} // namespace get_peers_helpers
} // namespace

std::vector<tr_pex> tr_peerMgrGetPeers(tr_torrent const* tor, uint8_t address_type, uint8_t list_mode, size_t max_peer_count)
{
    using namespace get_peers_helpers;

    TR_ASSERT(tr_isTorrent(tor));
    auto const lock = tor->unique_lock();

    TR_ASSERT(address_type == TR_AF_INET || address_type == TR_AF_INET6);
    TR_ASSERT(list_mode == TR_PEERS_CONNECTED || list_mode == TR_PEERS_INTERESTING);

    tr_swarm const* s = tor->swarm;

    // build a list of peer info objects

    auto infos = std::vector<tr_peer_info const*>{};
    if (list_mode == TR_PEERS_CONNECTED) /* connected peers only */
    {
        auto const& peers = s->peers;
        infos.reserve(std::size(peers));
        for (auto const& peer : peers) {
            if (peer->socket_address().address().type == address_type) {
                infos.emplace_back(peer->peer_info.get());
            }
        }
    } else /* TR_PEERS_INTERESTING */
    {
        auto const& pool = s->connectable_pool;
        infos.reserve(std::size(pool));
        for (auto const& [socket_address, peer_info] : pool) {
            TR_ASSERT(socket_address == peer_info->listen_socket_address());
            if (socket_address.address().type == address_type && is_peer_interesting(tor, *peer_info)) {
                infos.emplace_back(peer_info.get());
            }
        }
    }

    // add the N most useful peers into our return list

    auto const n = std::min(std::size(infos), max_peer_count);
    auto pex = std::vector<tr_pex>{};
    pex.reserve(n);

    std::ranges::partial_sort(
        infos,
        infos.begin() + static_cast<decltype(infos)::difference_type>(n),
        CompareAtomsByUsefulness);
    infos.resize(n);

    for (auto const* const info : infos) {
        auto const& socket_address = info->listen_socket_address();
        [[maybe_unused]] auto const& addr = socket_address.address();

        TR_ASSERT(addr.is_valid());
        TR_ASSERT(addr.type == address_type);
        pex.emplace_back(socket_address, info->pex_flags());
    }

    std::ranges::sort(pex);
    return pex;
}

bool tr_swarm::has_free_upload_slot() const
{
    if (!tor->client_can_upload() || tor->bandwidth().is_maxed_out(tr_direction::Up, tr_time_msec())) {
        return false;
    }

    auto const holds_slot = [this](auto const& peer) {
        return peer.get() != optimistic && peer->peer_is_interested() && !peer->peer_is_choked();
    };
    return std::cmp_less(std::ranges::count_if(peers, holds_slot), manager->session->uploadSlotsPerTorrent());
}

void tr_swarm::unchoke_if_slot_free(tr_peerMsgs* const msgs) const
{
    if (msgs->peer_is_choked() && !msgs->peer_info->is_upload_only() && has_free_upload_slot()) {
        msgs->set_choke(false);
    }
}

void tr_swarm::on_torrent_started()
{
    auto const lock = unique_lock();
    is_running = true;
    wishlist_controller = std::make_unique<WishlistController>(*this);
}

void tr_swarm::on_torrent_stopped()
{
    stop();
}

void tr_peerMgrAddTorrent(tr_peerMgr* manager, tr_torrent* tor)
{
    TR_ASSERT(tr_isTorrent(tor));
    auto const lock = tor->unique_lock();
    TR_ASSERT(tor->swarm == nullptr);

    tor->swarm = new tr_swarm{ manager, tor };
}

int8_t tr_peerMgrPieceAvailability(tr_torrent const* tor, tr_piece_index_t piece)
{
    if (!tor->has_metainfo()) {
        return 0;
    }

    if (tor->is_seed() || tor->has_piece(piece)) {
        return -1;
    }

    auto const& peers = tor->swarm->peers;
    return static_cast<int8_t>(std::ranges::count_if(peers, [piece](auto const& peer) { return peer->has_piece(piece); }));
}

void tr_peerMgrTorrentAvailability(tr_torrent const* tor, std::span<int8_t> const tab)
{
    TR_ASSERT(tr_isTorrent(tor));
    TR_ASSERT(!tab.empty());

    std::ranges::fill(tab, int8_t{});

    auto const interval = static_cast<double>(tor->piece_count()) / static_cast<double>(tab.size());
    for (size_t i = 0; i < tab.size(); ++i) {
        auto const piece = static_cast<tr_piece_index_t>(static_cast<double>(i) * interval);
        tab[i] = tr_peerMgrPieceAvailability(tor, piece);
    }
}

tr_swarm_stats tr_swarmGetStats(tr_swarm const* const swarm)
{
    TR_ASSERT(swarm != nullptr);

    auto const count_active_peers = [&swarm](tr_direction dir) {
        return std::ranges::count_if(swarm->peers, [dir](auto const& peer) { return peer->is_active(dir); });
    };

    auto& stats = swarm->stats;
    stats.active_peer_count[std::to_underlying(tr_direction::Up)] = count_active_peers(tr_direction::Up);
    stats.active_peer_count[std::to_underlying(tr_direction::Down)] = count_active_peers(tr_direction::Down);
    stats.active_webseed_count = swarm->count_active_webseeds(tr_time_msec());
    return stats;
}

/* count how many bytes we want that connected peers have */
uint64_t tr_peerMgrGetDesiredAvailable(tr_torrent const* tor)
{
    TR_ASSERT(tr_isTorrent(tor));

    // common shortcuts...

    if (!tor->is_running() || tor->is_stopping() || tor->is_done() || !tor->has_metainfo()) {
        return 0;
    }

    tr_swarm const* const swarm = tor->swarm;
    if (swarm == nullptr || std::empty(swarm->peers)) {
        return 0;
    }

    auto available = tr_bitfield{ tor->piece_count() };
    for (auto const& peer : swarm->peers) {
        available |= peer->has();
    }

    if (available.has_all()) {
        return tor->left_until_done();
    }

    auto desired_available = uint64_t{};

    for (tr_piece_index_t i = 0, n = tor->piece_count(); i < n; ++i) {
        if (tor->piece_is_wanted(i) && available.test(i)) {
            desired_available += tor->count_missing_bytes_in_piece(i);
        }
    }

    TR_ASSERT(desired_available <= tor->total_size());
    return desired_available;
}

tr_webseed_view tr_peerMgrWebseed(tr_torrent const* tor, size_t i)
{
    TR_ASSERT(tr_isTorrent(tor));
    TR_ASSERT(tor->swarm != nullptr);
    size_t const n = std::size(tor->swarm->webseeds);
    TR_ASSERT(i < n);

    return i >= n ? tr_webseed_view{} : tor->swarm->webseeds[i]->get_view();
}

namespace
{
namespace peer_stat_helpers
{

[[nodiscard]] auto get_known_peer_stats(tr_torrent const& tor, tr_peer_info const& info, time_t now)
{
    return tr_known_peer_stat{
        .addr = info.listen_address().display_name(),
        .port = info.listen_port().host(),
        .from_first = info.from_first(),
        .from_best = info.from_best(),
        .is_connectable = info.is_connectable(),
        .supports_utp = info.supports_utp(),
        .prefers_encryption = info.prefers_encryption(),
        .supports_holepunch = info.supports_holepunch(),
        .is_seed = info.seed_status(),
        .is_upload_only = info.upload_only_hint(),
        .last_attempt_time = info.connection_attempt_time(),
        .connection_changed_time = info.connection_changed_time(),
        .last_piece_data_time = info.latest_piece_data_time(),
        .next_attempt_time = info.next_connection_attempt_time(now, is_downloading(tor)),
        .canonical_priority = info.get_canonical_priority(),
        .fruitless_count = info.fruitless_connection_count(),
        .holepunch_attempts = info.holepunch_attempt_count(),
        .is_connected = info.is_connected(),
        .is_connecting = info.has_handshake(),
        .is_banned = info.is_banned(),
        .is_blocklisted = info.is_blocklisted(tor.session->blocklist()),
        .is_inactive = info.is_inactive(now),
    };
}

[[nodiscard]] auto get_peer_stats(tr_peerMsgs const* peer, time_t now, uint64_t now_msec)
{
    auto stats = tr_peer_stat{};

    stats.known = get_known_peer_stats(*peer->swarm->tor, *peer->peer_info, now);

    auto const [addr, port] = peer->socket_address();

    stats.addr = addr.display_name();
    stats.user_agent = peer->user_agent().sv();
    stats.peer_id = peer->peer_id();
    stats.port = port.host();
    stats.from = peer->peer_info->from_first();
    auto const* const tor = peer->swarm->tor;
    stats.have_total = tor->size_of_pieces(peer->has());
    if (tor->has_metainfo()) {
        stats.progress = Percent{ stats.have_total, tor->total_size() };
    } else if (peer->is_seed()) {
        stats.progress = Percent{ 0U, 0U }; // all of a size nobody has reported yet
    } else if (auto const& have = peer->has(); have.is_size_known()) {
        // the bitfield's byte-padded size stands in for the unknown piece count
        stats.progress = Percent{ have.count(), have.size() };
    }
    stats.is_utp = peer->is_utp_connection();
    stats.transport = peer->transport_stats();
    stats.is_encrypted = peer->is_encrypted();
    stats.rate_to_peer = peer->get_piece_speed(now_msec, tr_direction::ClientToPeer);
    stats.rate_to_client = peer->get_piece_speed(now_msec, tr_direction::PeerToClient);
    stats.peer_is_choked = peer->peer_is_choked();
    stats.peer_is_interested = peer->peer_is_interested();
    stats.client_is_choked = peer->client_is_choked();
    stats.client_is_interested = peer->client_is_interested();
    stats.is_incoming = peer->is_incoming_connection();
    stats.is_downloading_from = peer->is_active(tr_direction::PeerToClient);
    stats.is_uploading_to = peer->is_active(tr_direction::ClientToPeer);
    stats.is_seed = peer->is_seed();
    stats.supports_holepunch = peer->can_ut_holepunch();
    stats.supports_pex = peer->can_ut_pex();

    stats.bytes_to_peer = peer->bytes_sent_to_peer.count(now, CancelHistorySec);
    stats.bytes_to_client = peer->bytes_sent_to_client.count(now, CancelHistorySec);

    stats.active_reqs_to_peer = peer->active_req_count(tr_direction::ClientToPeer);
    stats.active_reqs_to_client = peer->active_req_count(tr_direction::PeerToClient);

    stats.flag_str.clear();
    stats.flag_str.reserve(9);

    if (stats.is_utp) {
        stats.flag_str.push_back('T');
    }

    if (peer->swarm->optimistic == peer) {
        stats.flag_str.push_back('O');
    }

    if (stats.is_downloading_from) {
        stats.flag_str.push_back('D');
    } else if (stats.client_is_interested) {
        stats.flag_str.push_back('d');
    }

    if (stats.is_uploading_to) {
        stats.flag_str.push_back('U');
    } else if (stats.peer_is_interested) {
        stats.flag_str.push_back('u');
    }

    if (!stats.client_is_choked && !stats.client_is_interested) {
        stats.flag_str.push_back('K');
    }

    if (!stats.peer_is_choked && !stats.peer_is_interested) {
        stats.flag_str.push_back('?');
    }

    if (stats.is_encrypted) {
        stats.flag_str.push_back('E');
    }

    if (stats.supports_holepunch) {
        stats.flag_str.push_back('h');
    }

    if (stats.from == TR_PEER_FROM_DHT) {
        stats.flag_str.push_back('H');
    } else if (stats.from == TR_PEER_FROM_PEX) {
        stats.flag_str.push_back('X');
    }

    if (stats.is_incoming) {
        stats.flag_str.push_back('I');
    }

    return stats;
}

} // namespace peer_stat_helpers
} // namespace

std::vector<tr_peer_stat> tr_peerMgrPeerStats(tr_torrent const* tor)
{
    TR_ASSERT(tr_isTorrent(tor));
    TR_ASSERT(tor->swarm->manager != nullptr);

    auto const lock = tor->unique_lock();
    auto const& peers = tor->swarm->peers;
    auto const now = tr_time();
    auto const now_msec = tr_time_msec();

    auto ret = std::vector<tr_peer_stat>(std::size(peers));
    std::ranges::transform(peers, std::data(ret), [now, now_msec](auto const& peer) {
        return peer_stat_helpers::get_peer_stats(peer.get(), now, now_msec);
    });
    return ret;
}

std::vector<tr_known_peer_stat> tr_peerMgrKnownPeerStats(tr_torrent const* tor)
{
    TR_ASSERT(tr_isTorrent(tor));
    TR_ASSERT(tor->swarm->manager != nullptr);

    auto const lock = tor->unique_lock();
    auto const now = tr_time();
    auto ret = std::vector<tr_known_peer_stat>{};
    for (auto const& peer : tor->swarm->peers) {
        ret.emplace_back(peer_stat_helpers::get_known_peer_stats(*tor, *peer->peer_info, now));
    }
    for (auto const& peer_info : std::views::values(tor->swarm->connectable_pool)) {
        if (!peer_info->is_connected()) {
            ret.emplace_back(peer_stat_helpers::get_known_peer_stats(*tor, *peer_info, now));
        }
    }

    return ret;
}

namespace
{
namespace update_interest_helpers
{
// determine which peers to show interest in
void updateInterest(tr_swarm const* const swarm)
{
    for (auto const& peer : swarm->peers) {
        swarm->update_peer_interest(peer.get());
    }
}
} // namespace update_interest_helpers
} // namespace

// ---

namespace
{
namespace rechoke_uploads_helpers
{
struct ChokeData {
    ChokeData(tr_peerMsgs* msgs, Speed rate, uint8_t salt, bool is_interested, bool was_choked, bool is_locked)
        : msgs_{ msgs }
        , rate_{ rate }
        , salt_{ salt }
        , is_interested_{ is_interested }
        , was_choked_{ was_choked }
        , is_locked_{ is_locked }
        , is_choked_{ is_locked ? was_choked : true }
    {
    }

    tr_peerMsgs* msgs_;
    Speed rate_;
    uint8_t salt_;
    bool is_interested_;
    bool was_choked_;
    bool is_locked_; // set_choke() would ignore a change, so the peer keeps its choke state
    bool is_choked_;

    [[nodiscard]] constexpr auto operator<=>(ChokeData const& that) const noexcept
    {
        // prefer higher overall speeds
        if (auto const val = that.rate_ <=> rate_; val != 0) {
            return val;
        }

        // prefer unchoked
        if (auto const val = static_cast<int>(was_choked_) <=> static_cast<int>(that.was_choked_); val != 0) {
            return val;
        }

        return salt_ <=> that.salt_;
    }

    [[nodiscard]] constexpr auto operator==(ChokeData const& that) const noexcept
    {
        return (*this <=> that) == 0;
    }
};

/* get a rate for deciding which peers to choke and unchoke. */
[[nodiscard]] auto get_rate(tr_torrent const* tor, tr_peer const* peer, uint64_t now)
{
    if (tor->is_done()) {
        return peer->get_piece_speed(now, tr_direction::ClientToPeer);
    }

    // downloading a private torrent... take upload speed into account
    // because there may only be a small window of opportunity to share
    if (tor->is_private()) {
        return peer->get_piece_speed(now, tr_direction::PeerToClient) + peer->get_piece_speed(now, tr_direction::ClientToPeer);
    }

    // downloading a public torrent
    return peer->get_piece_speed(now, tr_direction::PeerToClient);
}

// an optimistically unchoked peer is immune from rechoking
// for this many calls to rechokeUploads().
auto constexpr OptimisticUnchokeMultiplier = uint8_t{ 4 };

void rechokeUploads(tr_swarm* s, uint64_t const now)
{
    auto const lock = s->unique_lock();

    auto const& peers = s->peers;
    auto const peer_count = std::size(peers);
    auto choked = std::vector<ChokeData>{};
    choked.reserve(peer_count);
    auto const* const session = s->manager->session;
    bool const choke_all = !s->tor->client_can_upload();
    bool const is_maxed_out = s->tor->bandwidth().is_maxed_out(tr_direction::Up, now);

    /* an optimistic unchoke peer's "optimistic"
     * state lasts for N calls to rechokeUploads(). */
    if (s->optimistic_unchoke_time_scaler > 0) {
        --s->optimistic_unchoke_time_scaler;
    } else {
        s->optimistic = nullptr;
    }

    /* sort the peers by preference and rate */
    auto salter = tr_salt_shaker{};
    for (auto const& peer : peers) {
        if (peer->peer_info->is_upload_only()) {
            /* choke seeds and partial seeds */
            peer->set_choke(true);
        } else if (choke_all) {
            /* choke everyone if we're not uploading */
            peer->set_choke(true);
        } else if (peer.get() != s->optimistic) {
            choked.emplace_back(
                peer.get(),
                get_rate(s->tor, peer.get(), now),
                salter(),
                peer->peer_is_interested(),
                peer->peer_is_choked(),
                peer->is_choke_locked());
        }
    }

    std::ranges::sort(choked);

    /**
     * Reciprocation and number of uploads capping is managed by unchoking
     * the N peers which have the best upload rate and are interested.
     * This maximizes the client's download rate. These N peers are
     * referred to as downloaders, because they are interested in downloading
     * from the client.
     *
     * Peers which have a better upload rate (as compared to the downloaders)
     * but aren't interested get unchoked. If they become interested, the
     * downloader with the worst upload rate gets choked. If a client has
     * a complete file, it uses its upload rate rather than its download
     * rate to decide which peers to unchoke.
     *
     * If our bandwidth is maxed out, don't unchoke any more peers.
     */
    // A locked peer that stays unchoked holds its slot whatever its rank.
    auto unchoked_interested = static_cast<size_t>(std::ranges::count_if(choked, [](ChokeData const& item) {
        return item.is_locked_ && !item.is_choked_ && item.is_interested_;
    }));

    auto checked_choke_count = size_t{ 0U };
    for (auto const n = std::size(choked); checked_choke_count < n; ++checked_choke_count) {
        auto& item = choked[checked_choke_count];
        if (item.is_locked_) {
            continue;
        }

        if (unchoked_interested >= session->uploadSlotsPerTorrent()) {
            break;
        }

        item.is_choked_ = is_maxed_out ? item.was_choked_ : false;

        if (item.is_interested_) {
            ++unchoked_interested;
        }
    }

    /* optimistic unchoke */
    if (s->optimistic == nullptr && !is_maxed_out && checked_choke_count < std::size(choked)) {
        auto rand_pool = std::vector<ChokeData*>{};

        for (auto i = checked_choke_count, n = std::size(choked); i < n; ++i) {
            if (choked[i].is_interested_ && !choked[i].is_locked_) {
                rand_pool.push_back(&choked[i]);
            }
        }

        if (auto const n = std::size(rand_pool); n != 0) {
            auto* c = rand_pool[tr_rand_int(n)];
            c->is_choked_ = false;
            s->optimistic = c->msgs_;
            s->optimistic_unchoke_time_scaler = OptimisticUnchokeMultiplier;
        }
    }

    for (auto const& item : choked) {
        item.msgs_->set_choke(item.is_choked_);
    }
}
} // namespace rechoke_uploads_helpers
} // namespace

void tr_swarm::unchoke_waiting_peer() const
{
    using namespace rechoke_uploads_helpers;

    if (!has_free_upload_slot()) {
        return;
    }

    // A choke-locked peer is not waiting: set_choke() would ignore the unchoke.
    // A disconnecting peer is not waiting: it would hold the slot until the reconnect pulse removes it.
    auto const is_waiting = [this](auto const& peer) {
        return peer.get() != optimistic && peer->peer_is_interested() && peer->peer_is_choked() && !peer->is_choke_locked() &&
            !peer->is_disconnecting() && !peer->peer_info->is_upload_only();
    };

    auto const now = tr_time_msec();
    auto salter = tr_salt_shaker{};
    auto waiting = std::vector<ChokeData>{};
    for (auto const& peer : peers | std::views::filter(is_waiting)) {
        waiting.emplace_back(
            peer.get(),
            get_rate(tor, peer.get(), now),
            salter(),
            peer->peer_is_interested(),
            peer->peer_is_choked(),
            peer->is_choke_locked());
    }

    if (auto const best = std::ranges::min_element(waiting); best != std::ranges::end(waiting)) {
        best->msgs_->set_choke(false);
    }
}

void tr_peerMgr::rechoke_pulse() const
{
    using namespace update_interest_helpers;
    using namespace rechoke_uploads_helpers;

    auto const lock = unique_lock();
    auto const now = tr_time_msec();

    for (auto* const tor : torrents_) {
        if (tor->is_running()) {
            // possibly stop torrents that have seeded enough
            tor->stop_if_seed_limit_reached();
        }

        if (tor->is_running()) {
            if (auto* const swarm = tor->swarm; swarm->stats.peer_count > 0) {
                rechokeUploads(swarm, now);
                updateInterest(swarm);
            }
        }
    }
}

// --- Life and Death

namespace
{
namespace disconnect_helpers
{
// when many peers are available, keep idle ones this long
auto constexpr MinUploadIdleSecs = time_t{ 60 };

// when few peers are available, keep idle ones this long
auto constexpr MaxUploadIdleSecs = time_t{ 60 * 5 };

[[nodiscard]] bool shouldPeerBeClosed(tr_swarm const* s, tr_peerMsgs const* peer, size_t peer_count, time_t const now)
{
    /* if it's marked for purging, close it */
    if (peer->is_disconnecting()) {
        tr_logAddTraceSwarm(s, fmt::format("purging peer {} because its is_disconnecting_ flag is set", peer->display_name()));
        return true;
    }

    auto const* tor = s->tor;
    auto const& info = peer->peer_info;

    /* disconnect if we're both seeds or partial seeds and enough time has passed for PEX */
    if (tor->is_done() && info->is_upload_only()) {
        return !tor->allows_pex() || info->idle_secs(now).value_or(0U) >= 30U;
    }

    /* disconnect if it's been too long since piece data has been transferred.
     * this is on a sliding scale based on number of available peers... */
    {
        auto const relax_strictness_if_fewer_than_n = std::lround(tor->peer_limit() * 0.9);
        /* if we have >= relaxIfFewerThan, strictness is 100%.
         * if we have zero connections, strictness is 0% */
        auto const strictness = std::cmp_greater_equal(peer_count, relax_strictness_if_fewer_than_n) ?
            1.0 :
            static_cast<double>(peer_count) / static_cast<double>(relax_strictness_if_fewer_than_n);
        static constexpr auto Lo = MinUploadIdleSecs;
        static constexpr auto Hi = MaxUploadIdleSecs;
        auto const limit = Hi - static_cast<time_t>(static_cast<double>(Hi - Lo) * strictness);

        if (auto const idle_secs = info->idle_secs(now); idle_secs && *idle_secs > limit) {
            tr_logAddTraceSwarm(
                s,
                fmt::format(
                    "purging peer {} because it's been {} secs since we shared anything",
                    peer->display_name(),
                    *idle_secs));
            return true;
        }
    }

    return false;
}

void close_peer(std::shared_ptr<tr_peerMsgs> const& peer)
{
    TR_ASSERT(peer);
    peer->swarm->remove_peer(peer);
}

constexpr struct {
    [[nodiscard]] static int compare(std::shared_ptr<tr_peerMsgs> const& a, std::shared_ptr<tr_peerMsgs> const& b) // <=>
    {
        if (a->is_disconnecting() != b->is_disconnecting()) {
            return a->is_disconnecting() ? 1 : -1;
        }

        // get_peer_candidates() lets a downloading torrent dial into a session that other
        // torrents have filled, so the peer closed to make room has to be one of theirs.
        if (auto const val = tr_compare_3way(!is_downloading(*a->swarm->tor), !is_downloading(*b->swarm->tor)); val != 0) {
            return val;
        }

        return -a->peer_info->compare_by_piece_data_time(*b->peer_info);
    }

    [[nodiscard]] bool operator()(
        std::shared_ptr<tr_peerMsgs> const& a,
        std::shared_ptr<tr_peerMsgs> const& b) const // less than
    {
        return compare(a, b) < 0;
    }
} ComparePeerByMostActive{};

constexpr auto ComparePeerByLeastActive = [](std::shared_ptr<tr_peerMsgs> const& a, std::shared_ptr<tr_peerMsgs> const& b) {
    return ComparePeerByMostActive(b, a);
};

using bad_peers_t = small::vector<std::shared_ptr<tr_peerMsgs>, 512U>;

// NOLINTNEXTLINE(misc-const-correctness)
bad_peers_t& get_peers_to_close(tr_swarm* const swarm, time_t const now_sec, bad_peers_t& bad_peers_buf)
{
    auto const& peers = swarm->peers;
    auto const peer_count = std::size(peers);

    bad_peers_buf.clear();
    bad_peers_buf.reserve(peer_count);
    for (auto const& peer : swarm->peers) {
        if (shouldPeerBeClosed(swarm, peer.get(), peer_count, now_sec)) {
            bad_peers_buf.emplace_back(peer);
        }
    }

    return bad_peers_buf;
}

void close_bad_peers(tr_swarm* const s, time_t const now_sec, bad_peers_t& bad_peers_buf)
{
    for (auto const& peer : get_peers_to_close(s, now_sec, bad_peers_buf)) {
        tr_logAddTraceSwarm(peer->swarm, fmt::format("removing bad peer {}", peer->display_name()));
        close_peer(peer);
    }
    bad_peers_buf.clear();
}

// NOLINTNEXTLINE(misc-const-correctness)
void enforceSwarmPeerLimit(tr_swarm* const swarm, size_t const max)
{
    // do we have too many peers?
    auto const n = swarm->peerCount();
    if (n <= max) {
        return;
    }

    // close all but the `max` most active
    auto peers = std::vector<std::shared_ptr<tr_peerMsgs>>(n - max);
    std::ranges::partial_sort_copy(swarm->peers, peers, ComparePeerByLeastActive);
    std::ranges::for_each(peers, close_peer);
}

void enforceSessionPeerLimit(size_t global_peer_limit, tr_torrents& torrents)
{
    // if we're under the limit, then no action needed
    auto const current_size = tr_peerMsgs::size();
    if (current_size <= global_peer_limit) {
        return;
    }

    // make a list of all the peers
    auto peers = std::vector<std::shared_ptr<tr_peerMsgs>>{};
    peers.reserve(current_size);
    for (auto const* const tor : torrents) {
        peers.insert(std::end(peers), std::begin(tor->swarm->peers), std::end(tor->swarm->peers));
    }

    TR_ASSERT(current_size == std::size(peers));
    if (std::size(peers) > global_peer_limit) {
        using diff_type = decltype(peers)::difference_type;
        std::ranges::partial_sort(
            peers,
            std::begin(peers) + static_cast<diff_type>(global_peer_limit),
            ComparePeerByMostActive);
        std::ranges::for_each(std::views::drop(peers, static_cast<diff_type>(global_peer_limit)), close_peer);
    }
}
} // namespace disconnect_helpers
} // namespace

void tr_peerMgr::reconnect_pulse()
{
    using namespace disconnect_helpers;

    auto const lock = unique_lock();
    auto const now_sec = tr_time();

    // remove crappy peers
    auto bad_peers_buf = bad_peers_t{};
    for (auto const* const tor : torrents_) {
        auto* const swarm = tor->swarm;

        if (!swarm->is_running) {
            swarm->remove_all_peers();
        } else {
            close_bad_peers(swarm, now_sec, bad_peers_buf);
        }
    }

    // if we're over the per-torrent peer limits, cull some peers
    for (auto const* const tor : torrents_) {
        if (tor->is_running()) {
            enforceSwarmPeerLimit(tor->swarm, tor->peer_limit());
        }
    }

    // if we're over the per-session peer limits, cull some peers
    enforceSessionPeerLimit(session->peerLimit(), torrents_);

    // try to make new peer connections
    make_new_peer_connections();
}

// --- Peer Pool Size

namespace
{
namespace peer_info_pulse_helpers
{
[[nodiscard]] auto get_max_peer_info_count(tr_torrent const& tor)
{
    return tor.is_done() ? tor.peer_limit() : tor.peer_limit() * 3U;
}

struct ComparePeerInfo {
    [[nodiscard]] int compare(tr_peer_info const& a, tr_peer_info const& b) const noexcept
    {
        auto const is_a_inactive = a.is_inactive(now_);
        auto const is_b_inactive = b.is_inactive(now_);
        if (is_a_inactive != is_b_inactive) {
            return is_a_inactive ? 1 : -1;
        }

        return CompareAtomsByUsefulness.compare(a, b);
    }

    template<typename T>
    // Suppress STL-instantiation noise from MSVC xutility noexcept(bool(...)).
    // NOLINTBEGIN(readability-redundant-casting)
    [[nodiscard]] bool operator()(T const& a, T const& b) const noexcept
    {
        return compare(*a, *b) < 0;
    }
    // NOLINTEND(readability-redundant-casting)

    time_t const now_ = tr_time();
};
} // namespace peer_info_pulse_helpers
} // namespace

void tr_peerMgr::peer_info_pulse()
{
    using namespace peer_info_pulse_helpers;

    auto const lock = unique_lock();
    for (auto const* tor : torrents_) {
        auto& pool = tor->swarm->connectable_pool;
        auto const max = get_max_peer_info_count(*tor);
        auto const pool_size = std::size(pool);
        if (pool_size <= max) {
            continue;
        }

        auto infos = std::vector<std::shared_ptr<tr_peer_info>>{};
        infos.reserve(pool_size);
        std::ranges::copy(std::views::values(pool), std::back_inserter(infos));
        pool.clear();

        // Keep all peer info objects before test_begin unconditionally
        auto const test_begin = std::ranges::partition(infos, [](auto const& info) { return info->is_in_use(); }).begin();

        auto const iter_max = std::begin(infos) + max;
        if (iter_max > test_begin) {
            std::partial_sort(test_begin, iter_max, std::end(infos), ComparePeerInfo{});
        }
        infos.erase(std::max(test_begin, iter_max), std::end(infos));

        pool.reserve(std::size(infos));
        for (auto& info : infos) {
            pool.try_emplace(info->listen_socket_address(), std::move(info));
        }

        tr_logAddTraceSwarm(
            tor->swarm,
            fmt::format("max peer info count is {}... pruned from {} to {}", max, pool_size, std::size(pool)));
    }
}

// --- Bandwidth Allocation

namespace
{
namespace bandwidth_helpers
{
// Shuffled, so no peer is always first to claim the bandwidth or the
// disk write budget.
template<typename Peer>
void shuffle(small::vector<Peer*, TrDefaultPeerLimitGlobal>& peers)
{
    thread_local auto urbg = tr_urbg<size_t>{};
    std::ranges::shuffle(peers, urbg);
}

[[nodiscard]] auto shuffled_peers(tr_peerMgr const* const mgr)
{
    auto peers = small::vector<tr_peerMsgs*, TrDefaultPeerLimitGlobal>{};
    for (auto* const tor : mgr->torrents_) {
        std::ranges::transform(tor->swarm->peers, std::back_inserter(peers), [](auto const& p) { return p.get(); });
    }

    shuffle(peers);
    return peers;
}

// The peers and webseeds of `torrents` that may request blocks.
[[nodiscard]] auto shuffled_requesters(tr_peerMgr const* const mgr, std::span<tr_torrent_id_t const> const torrents)
{
    auto requesters = small::vector<tr_peer*, TrDefaultPeerLimitGlobal>{};
    auto const get = [](auto const& p) -> tr_peer* {
        return p.get();
    };
    for (auto const id : torrents) {
        // A removed torrent has no peers, and a finished torrent's can never request.
        auto const* const tor = mgr->torrents_.get(id);
        if (tor == nullptr || tor->is_done()) {
            continue;
        }

        std::ranges::transform(tor->swarm->peers, std::back_inserter(requesters), get);
        std::ranges::transform(tor->swarm->webseeds, std::back_inserter(requesters), get);
    }

    shuffle(requesters);
    return requesters;
}
} // namespace bandwidth_helpers
} // namespace

void tr_peerMgrRefillRequests(tr_peerMgr* const manager, std::span<tr_torrent_id_t const> const torrents)
{
    using namespace bandwidth_helpers;

    ++trace_helpers::state().refills;

    // Clients wait on the session lock during this pass.
    for (auto* const requester : shuffled_requesters(manager, torrents)) {
        requester->request_more_blocks();
    }
}

void tr::detail::tr_peerMgrStopBandwidthTimer(tr_peerMgr* const manager)
{
    manager->stop_bandwidth_timer();
}

size_t tr_peerMgrRequestShareBlocks(uint64_t const requestable, tr_peerMgrSenders const& senders, uint64_t const rate_byps)
{
    TR_ASSERT(rate_byps <= senders.rate_byps);

    auto const equal_part = requestable / std::max(uint64_t{ 1U }, uint64_t{ senders.count });
    auto const by_rate = senders.rate_byps == 0U ? equal_part :
                                                   std::max(equal_part / 2U, requestable * rate_byps / senders.rate_byps);
    return static_cast<size_t>(std::max(uint64_t{ 1U }, by_rate));
}

tr_peerMgrSenders tr::detail::tr_peerMgrCountSenders(tr_peerMgr* const manager)
{
    return manager->senders(tr_time_msec(), true);
}

void tr_peerMgr::bandwidth_pulse()
{
    TR_PROFILE_SCOPE("peer.bandwidth_pulse");
    using namespace bandwidth_helpers;

    // Taken before the lock, so that a wait for it shows in the trace.
    auto const began = std::chrono::steady_clock::now();
    auto const lock = unique_lock();

    for (auto* const peer : shuffled_peers(this)) {
        peer->pulse();
    }

    // allocate bandwidth to the peers
    static auto constexpr Msec = std::chrono::duration_cast<std::chrono::milliseconds>(BandwidthTimerPeriod).count();
    session->top_bandwidth_.allocate(Msec);

    // torrent upkeep
    for (auto* const tor : torrents_) {
        tor->do_idle_work();
    }

    reconnect_pulse();

    trace_pulse(began);
}

// ---

namespace
{
namespace connect_helpers
{
/* is this atom someone that we'd want to initiate a connection to? */
[[nodiscard]] bool is_peer_candidate(tr_torrent const* tor, tr_peer_info const& peer_info, time_t const now)
{
    // not if we're both upload only and pex is disabled
    if (tor->is_done() && peer_info.is_upload_only() && !tor->allows_pex()) {
        return false;
    }

    // not if we've already got a connection to them...
    if (peer_info.is_in_use()) {
        return false;
    }

    // not if we just tried them already
    if (!peer_info.reconnect_interval_has_passed(now, is_downloading(*tor))) {
        return false;
    }

    // not if they're blocklisted
    if (peer_info.is_blocklisted(tor->session->blocklist())) {
        return false;
    }

    // not if they're banned...
    if (peer_info.is_banned()) {
        return false;
    }

    return true;
}

[[nodiscard]] constexpr uint64_t addValToKey(uint64_t value, unsigned int width, uint64_t addme)
{
    value <<= width;
    value |= addme;
    return value;
}

/* smaller value is better */
[[nodiscard]] uint64_t getPeerCandidateScore(
    tr_torrent const* tor,
    tr_peer_info const& peer_info,
    uint8_t salt,
    time_t const now)
{
    auto i = uint64_t{};
    auto score = uint64_t{};

    // Prefer downloading torrents. This is the first key so that no number of
    // other torrents' peers can hold back a download's.
    i = is_downloading(*tor) ? 0U : 1U;
    score = addValToKey(score, 1U, i);

    // BEP 55: a failed hole punch is retried while the NAT mapping it opened still stands,
    // so among downloading torrents' peers, and among the others', the retry goes first.
    i = peer_info.is_holepunch_attempt() ? 0U : 1U;
    score = addValToKey(score, 1U, i);

    /* prefer peers we've exchanged piece data with, or never tried, over other peers. */
    i = peer_info.fruitless_connection_count() != 0U ? 1U : 0U;
    score = addValToKey(score, 1U, i);

    /* prefer the one we attempted least recently (to cycle through all peers) */
    i = peer_info.connection_attempt_time();
    score = addValToKey(score, 32U, i);

    /* prefer peers belonging to a torrent of a higher priority */
    switch (tor->get_priority()) {
    case TR_PRI_HIGH:
        i = 0;
        break;

    case TR_PRI_NORMAL:
        i = 1;
        break;

    case TR_PRI_LOW:
        i = 2;
        break;

    default:
        TR_ASSERT_MSG(false, "invalid priority");
        break;
    }

    score = addValToKey(score, 2U, i);

    // prefer recently-started torrents
    i = tor->started_recently(now) ? 0 : 1;
    score = addValToKey(score, 1U, i);

    /* prefer peers that are known to be connectible */
    i = peer_info.is_connectable().value_or(false) ? 0 : 1;
    score = addValToKey(score, 1U, i);

    /* prefer peers that we might be able to upload to */
    i = peer_info.is_upload_only() ? 1 : 0;
    score = addValToKey(score, 1U, i);

    /* Prefer peers that we got from more trusted sources.
     * lower `fromBest` values indicate more trusted sources */
    score = addValToKey(score, 4U, peer_info.from_best()); // TODO(tearfur): use std::bit_width(TR_PEER_FROM_N_TYPES - 1)

    /* salt */
    score = addValToKey(score, 8U, salt);

    return score;
}

// 95% of the peer limit, where dials stop to leave the rest for incoming peers -- ticket #2609:
// downloading torrents' once their own peers reach it, other torrents' once the session's sockets do.
[[nodiscard]] constexpr size_t dial_limit(tr_session const& session) noexcept
{
    return static_cast<size_t>(static_cast<double>(session.peerLimit()) * 0.95);
}

[[nodiscard]] bool other_torrents_can_dial(tr_session const& session) noexcept
{
    // Counted in sockets because incoming peers are refused once the sockets reach the peer limit,
    // whether those sockets hold peers or handshakes.
    return tr_peer_socket::open_count() < dial_limit(session);
}

void get_peer_candidates(tr_session const& session, tr_torrents& torrents, tr_peerMgr::OutboundCandidates& setme)
{
    struct peer_candidate {
        peer_candidate() = default;

        peer_candidate(uint64_t score_in, tr_torrent const* const tor_in, tr_peer_info const* const peer_info_in)
            : score{ score_in }
            , tor{ tor_in }
            , peer_info{ peer_info_in }
        {
        }

        uint64_t score;
        tr_torrent const* tor;
        tr_peer_info const* peer_info;
    };

    setme.clear();

    auto const now = tr_time();
    auto const now_msec = tr_time_msec();

    // make_new_peer_connections() doesn't dial for a torrent that isn't downloading while such
    // torrents can't dial, so its candidates would only hold up the next list.
    auto const others_can_dial = other_torrents_can_dial(session);

    // A downloading torrent also dials into a session that other torrents have filled:
    // enforceSessionPeerLimit() makes room by closing one of their peers.
    auto n_downloading_peers = size_t{};
    for (auto const* const tor : torrents) {
        if (is_downloading(*tor)) {
            n_downloading_peers += tor->swarm->peerCount();
        }
    }
    auto const downloading_can_dial = n_downloading_peers < dial_limit(session);

    auto& trace = trace_helpers::state();
    ++trace.candidate_rebuilds;

    if (!downloading_can_dial && !others_can_dial) {
        ++trace.rebuilds_at_peer_limit;
        return;
    }
    trace.rebuilds_downloads_only += others_can_dial ? 0U : 1U;

    auto candidates = std::vector<peer_candidate>{};
    candidates.reserve(tr_peer_info::known_connectable_count());

    /* populate the candidate array */
    auto salter = tr_salt_shaker{};
    for (auto* const tor : torrents) {
        auto* const swarm = tor->swarm;

        if (!swarm->is_running) {
            continue;
        }

        if (!(is_downloading(*tor) ? downloading_can_dial : others_can_dial)) {
            continue;
        }

        /* if everyone in the swarm is upload only and pex is disabled,
         * then don't initiate connections */
        bool const seeding = tor->is_done();
        if (seeding && swarm->is_all_upload_only() && !tor->allows_pex()) {
            continue;
        }

        /* if we've already got enough peers in this torrent... */
        if (tor->peer_limit() <= swarm->peerCount()) {
            continue;
        }

        /* if we've already got enough speed in this torrent... */
        if (seeding && tor->bandwidth().is_maxed_out(tr_direction::Up, now_msec)) {
            continue;
        }

        auto const n_before = std::size(candidates);
        auto n_dialing = size_t{};
        for (auto const& peer_info : std::views::values(swarm->connectable_pool)) {
            if (peer_info->has_handshake()) {
                ++n_dialing;
            } else if (is_peer_candidate(tor, *peer_info, now)) {
                candidates.emplace_back(getPeerCandidateScore(tor, *peer_info, salter(), now), tor, peer_info.get());
            }
        }

        // A dial that connects needs one of the torrent's free slots, or on_handshake_done()
        // drops the peer. So keep no more candidates than there are free slots, and count
        // those the dials in flight will need as taken.
        auto const n_slots = size_t{ tor->peer_limit() };
        auto const n_free = n_slots - std::min(n_slots, swarm->peerCount() + n_dialing);
        if (std::size(candidates) - n_before > n_free) {
            using diff_type = decltype(candidates)::difference_type;
            auto const first = std::begin(candidates) + static_cast<diff_type>(n_before);
            std::ranges::partial_sort(
                first,
                first + static_cast<diff_type>(n_free),
                std::end(candidates),
                {},
                &peer_candidate::score);
            trace_helpers::dial_counts(*tor).no_slot += std::size(candidates) - n_before - n_free;
            candidates.resize(n_before + n_free);
        }
    }

    // only keep the best `max` candidates
    auto const n_keep = std::min(tr_peerMgr::OutboundCandidates::requested_inline_size, std::size(candidates));
    std::ranges::partial_sort(
        candidates,
        std::begin(candidates) + static_cast<decltype(candidates)::difference_type>(n_keep),
        [](auto const& a, auto const& b) { return a.score < b.score; });
    trace.candidates_seen += std::size(candidates);
    candidates.resize(n_keep);
    for (auto const& candidate : candidates) {
        ++trace_helpers::dial_counts(*candidate.tor).listed;
    }

    // put the best candidates at the end of the list
    for (auto const& candidate : std::ranges::reverse_view(candidates)) {
        setme.emplace_back(candidate.tor->id(), candidate.peer_info->listen_socket_address());
    }
}

void initiate_connection(tr_peerMgr* mgr, tr_swarm* s, tr_peer_info& peer_info)
{
    using namespace handshake_helpers;

    auto const now = tr_time();
    auto* const session = mgr->session;
    auto const peer_supports_utp = peer_info.supports_utp().value_or(true);

    peer_info.reset_holepunch_attempts();

    auto& dial = trace_helpers::dial_counts(*s->tor);

    auto peer_io = tr_peerIo::new_outgoing(
        session,
        &session->top_bandwidth_,
        peer_info.listen_socket_address(),
        s->tor->info_hash(),
        s->tor->is_seed(),
        peer_supports_utp);

    if (!peer_io) {
        tr_logAddTraceSwarm(s, fmt::format("peerIo not created; marking peer {} as unreachable", peer_info.display_name()));
        peer_info.set_connectable(false);
        peer_info.on_fruitless_connection();
        ++dial.no_io;
    } else {
        ++(peer_io->is_utp() ? dial.started_utp : dial.started_tcp);
        peer_info.start_handshake(
            &mgr->handshake_mediator_,
            peer_io,
            session->encryptionMode(),
            [mgr](tr_handshake::Result const& result) { return on_handshake_done(mgr, result); });
    }

    peer_info.set_connection_attempt_time(now);
}
} // namespace connect_helpers

// Returns whether a punch was dialled.
bool connect_holepunch(tr_torrent* tor, tr_socket_address const& endpoint)
{
    using namespace handshake_helpers;

    auto* s = tor->swarm;
    if (s == nullptr || !s->is_running) {
        return false;
    }

    auto const lock = s->unique_lock();

    auto peer_info = s->get_existing_peer_info(endpoint);

    // The holepunch flag decides how a failed handshake is treated, so it must not change
    // while a dial is in flight.
    if (peer_info && peer_info->has_handshake()) {
        tr_logAddDebugTor(tor, fmt::format("BEP 55: handshake already in progress for {}, skipping", endpoint.display_name()));
        return false;
    }

    if (!endpoint.is_valid_for_peers(TR_PEER_FROM_HOLEPUNCH)) {
        tr_logAddDebugTor(tor, fmt::format("BEP 55: invalid peer {}, skipping holepunch connect", endpoint.display_name()));
        return false;
    }

    auto* const session = tor->session;

    if (!tor->allows_holepunch()) {
        return false;
    }

    if (s->peerCount() >= tor->peer_limit()) {
        tr_logAddTraceTor(
            tor,
            fmt::format("BEP 55: peer limit reached, skipping holepunch connect to {}", endpoint.display_name()));
        return false;
    }

    // A punch that a BEP 55 connect message asks for can answer a peer that wants to reach us, so
    // a torrent that isn't downloading refuses it only where incoming peers are refused: at the
    // session's limit. make_new_peer_connections() holds such a torrent's punch retries to
    // other_torrents_can_dial().
    if (tr_peer_socket::limit_reached(session) && !is_downloading(*tor)) {
        tr_logAddTraceTor(
            tor,
            fmt::format("BEP 55: session peer limit reached, skipping holepunch connect to {}", endpoint.display_name()));
        return false;
    }

    if (s->manager->blocklists_.contains(endpoint.address())) {
        tr_logAddDebugTor(
            tor,
            fmt::format("BEP 55: peer {} is blocklisted, skipping holepunch connect", endpoint.display_name()));
        return false;
    }

    if (is_local_peer_endpoint(*session, endpoint)) {
        tr_logAddDebugTor(tor, fmt::format("BEP 55: peer {} is local, skipping holepunch connect", endpoint.display_name()));
        return false;
    }

    if (auto const* existing = find_connected_peer(s, endpoint); existing != nullptr) {
        tr_logAddTraceTor(
            tor,
            fmt::format("BEP 55: already connected to {}, skipping holepunch connect", endpoint.display_name()));
        return false;
    }

    if (peer_info && peer_info->is_banned()) {
        tr_logAddDebugTor(tor, fmt::format("BEP 55: peer {} is banned, skipping holepunch connect", endpoint.display_name()));
        return false;
    }

    if (!peer_info) {
        peer_info = s->ensure_info_exists(endpoint, ADDED_F_HOLEPUNCH | ADDED_F_UTP_FLAGS, TR_PEER_FROM_HOLEPUNCH);
    }

    // Note: We bypass normal outbound candidate pacing here because BEP 55 connect
    // timing matters; admission is still bounded by existing handshake, socket,
    // blocklist, and peer-limit checks.
    tr_logAddDebugTor(tor, fmt::format("BEP 55: initiating uTP holepunch connect to {}", endpoint.display_name()));

    auto peer_io = tr_peerIo::new_outgoing_utp(session, &session->top_bandwidth_, endpoint, tor->info_hash(), tor->is_seed());

    if (!peer_io) {
        tr_logAddDebugTor(tor, fmt::format("BEP 55: peerIo not created for {}, skipping", endpoint.display_name()));
        return false;
    }

    // Count the attempt only once its dial starts.
    peer_info->on_holepunch_attempt();
    ++trace_helpers::dial_counts(*tor).started_holepunch;
    peer_info->start_handshake(
        &s->manager->handshake_mediator_,
        peer_io,
        session->encryptionMode(),
        [mgr = s->manager](tr_handshake::Result const& result) { return on_handshake_done(mgr, result); });

    peer_info->set_connection_attempt_time(tr_time());
    return true;
}
} // namespace

void tr_peerMgrConnectHolepunch(tr_torrent* tor, tr_socket_address const& endpoint)
{
    connect_holepunch(tor, endpoint);
}

void tr_peerMgr::make_new_peer_connections()
{
    using namespace connect_helpers;

    auto const lock = unique_lock();

    // get the candidates if we need to
    auto& candidates = outbound_candidates_;
    if (std::empty(candidates)) {
        get_peer_candidates(*session, torrents_, candidates);
    }

    // initiate connections to the last N candidates
    auto const n_this_pass = std::min(std::size(candidates), MaxConnectionsPerPulse);
    for (auto const& [tor_id, sock_addr] : candidates | std::views::reverse | std::views::take(n_this_pass)) {
        if (auto* const tor = torrents_.get(tor_id); tor != nullptr) {
            // A queued candidate can become connected or start a handshake before it is consumed.
            if (auto const& peer_info = tor->swarm->get_existing_peer_info(sock_addr); peer_info && !peer_info->is_in_use()) {
                // A torrent that isn't downloading dials only while other_torrents_can_dial(), checked
                // again here because a list of candidates outlives the moment it was made. Downloading
                // torrents aren't held to it, as get_peer_candidates() explains.
                if (!is_downloading(*tor) && !other_torrents_can_dial(*session)) {
                    ++trace_helpers::dial_counts(*tor).skipped_limit;
                    continue;
                }

                // BEP 55: a candidate still flagged as a holepunch attempt is in sticky
                // fast-retry mode. Re-issue the punch instead of a normal connect: a punch
                // dials µTP first, while a normal connect follows the session's transport
                // preference and skips µTP for a peer marked as not supporting it.
                // A flagged peer has no reconnect delay, so it is a candidate whenever its torrent is
                // listed. A punch that connect_holepunch() refuses leaves the mode, or it would be
                // retried on every list. One skipped above keeps it: its torrent isn't listed while it
                // may not dial.
                if (!peer_info->is_holepunch_attempt()) {
                    initiate_connection(this, tor->swarm, *peer_info);
                } else if (!connect_holepunch(tor, sock_addr)) {
                    peer_info->reset_holepunch_attempts();
                }
            } else {
                ++trace_helpers::dial_counts(*tor).stale;
            }
        }
    }

    // remove the N candidates that we just consumed
    candidates.resize(std::size(candidates) - n_this_pass);
}

std::vector<std::pair<tr_torrent_id_t, tr_socket_address>> tr::detail::tr_peerMgrOutboundCandidates(tr_peerMgr* const manager)
{
    using namespace connect_helpers;

    auto const lock = manager->unique_lock();
    auto candidates = tr_peerMgr::OutboundCandidates{};
    get_peer_candidates(*manager->session, manager->torrents_, candidates);
    return { std::rbegin(candidates), std::rend(candidates) };
}

std::shared_ptr<tr_peer_info> tr::detail::tr_peerMgrKnownPeer(tr_torrent const* const tor, tr_socket_address const& address)
{
    auto const lock = tor->swarm->unique_lock();
    return tor->swarm->get_existing_peer_info(address);
}

void HandshakeMediator::set_utp_failed(tr_sha1_digest_t const& info_hash, tr_socket_address const& socket_address)
{
    if (auto* const tor = torrents_.get(info_hash); tor != nullptr) {
        if (auto const& peer_info = tor->swarm->get_existing_peer_info(socket_address)) {
            // Holepunch attempts should not mark uTP as unsupported.
            if (!peer_info->is_holepunch_attempt()) {
                peer_info->set_utp_supported(false);
            }
        }
    }
}

void tr_peerMgr::trace_pulse(std::chrono::steady_clock::time_point const pulse_began)
{
    using namespace trace_helpers;

    if (!tr::trace::enabled()) {
        return;
    }

    auto& trace = state();
    if (trace.pulses == 0U) {
        write_header();
    }

    // The timer fires every BandwidthTimerPeriod, so a longer gap between
    // pulses means the session thread was busy or waiting for its lock.
    if (trace.last_pulse_began) {
        trace.max_pulse_gap = std::max(trace.max_pulse_gap, pulse_began - *trace.last_pulse_began);
    }
    trace.last_pulse_began = pulse_began;
    trace.max_pulse_duration = std::max(trace.max_pulse_duration, State::Clock::now() - pulse_began);

    static auto constexpr PulsesPerSnapshot = uint64_t{ 1s / BandwidthTimerPeriod };
    if (++trace.pulses % PulsesPerSnapshot != 0U) {
        return;
    }

    static auto constexpr Down = tr_direction::Down;
    static auto constexpr Up = tr_direction::Up;
    static auto constexpr ClassNames = std::array<std::string_view, 2>{ "dl", "seed" };
    auto const now = tr_time_msec();
    auto const now_sec = tr_time();
    auto const snapshot_began = State::Clock::now();
    auto const t_ms = msec(snapshot_began.time_since_epoch());
    auto const spare = session->spare_request_blocks();
    auto const requestable = uint64_t{ spare.value_or(0U) } + session->active_request_count();
    auto out = std::string{};

    // Indexed by whether the torrent is finished, then by priority: low, normal, high.
    auto groups = std::array<std::array<GroupCounts, 3>, 2>{};
    auto n_peers = size_t{};
    auto n_torrents = size_t{};
    for (auto const* const tor : torrents_) {
        if (!tor->is_running()) {
            continue;
        }

        ++n_torrents;
        auto const& swarm = *tor->swarm;
        auto const is_done = tor->is_done();
        n_peers += std::size(swarm.peers);

        auto pool = PoolCounts{ .size = std::size(swarm.connectable_pool) };
        for (auto const& info : std::views::values(swarm.connectable_pool)) {
            pool.handshaking += info->has_handshake() ? 1U : 0U;
            pool.never_tried += info->connection_attempt_time() == time_t{} ? 1U : 0U;
            pool.fruitless += info->fruitless_connection_count() != 0U ? 1U : 0U;
            pool.unreachable += info->is_connectable().value_or(true) ? 0U : 1U;
            pool.candidates += connect_helpers::is_peer_candidate(tor, *info, now_sec) ? 1U : 0U;
        }

        auto n_senders = size_t{};
        auto n_unchoked = size_t{};
        auto n_interested = size_t{};
        auto n_utp = size_t{};
        auto n_seeds = size_t{};
        auto n_in_flight = size_t{};
        auto n_desired = size_t{};
        for (auto const& peer : swarm.peers) {
            auto const peer_trace = peer->trace();
            auto const is_sender = peer->is_active(tr_direction::PeerToClient);
            auto const in_flight = peer->active_req_count(tr_direction::ClientToPeer);
            n_senders += is_sender ? 1U : 0U;
            n_unchoked += peer->client_is_choked() ? 0U : 1U;
            n_interested += peer->client_is_interested() ? 1U : 0U;
            n_utp += peer->is_utp_connection() ? 1U : 0U;
            n_seeds += peer->is_seed() ? 1U : 0U;
            n_in_flight += in_flight;
            n_desired += peer_trace.desired_requests;

            auto const transport = peer->transport_stats();
            auto const& utp = peer_trace.utp;
            add_row(
                out,
                'P',
                t_ms,
                tor->id(),
                flag(is_done),
                peer_trace.id,
                flag(peer->is_utp_connection()),
                flag(peer->is_encrypted()),
                flag(peer->is_incoming_connection()),
                flag(peer->is_seed()),
                flag(peer->client_is_choked()),
                flag(peer->client_is_interested()),
                flag(peer->peer_is_choked()),
                flag(peer->peer_is_interested()),
                flag(is_sender),
                peer->get_piece_speed(now, tr_direction::PeerToClient).base_quantity(),
                peer->get_piece_speed(now, tr_direction::ClientToPeer).base_quantity(),
                in_flight,
                peer_trace.desired_requests,
                spare && !is_done ? static_cast<int64_t>(request_share_blocks(*peer, requestable, now)) : -1,
                peer_trace.peer_reqq,
                peer->active_req_count(tr_direction::PeerToClient),
                peer_trace.inbuf_bytes,
                peer_trace.outbuf_bytes,
                flag(peer_trace.read_enabled),
                flag(peer_trace.has_down_bandwidth),
                peer_trace.blocks_received,
                peer_trace.request_timeouts,
                peer_trace.rejects_received,
                peer_trace.chokes_received,
                peer_trace.not_interested_received,
                peer_trace.requests_received,
                peer_trace.requests_refused,
                peer->has().count(),
                tor->piece_count(),
                or_unknown(transport.rtt_usec),
                or_unknown(transport.congestion_window),
                or_unknown(transport.retransmit_count),
                or_unknown(transport.max_payload_per_packet),
                or_unknown(transport.path_mtu),
                or_unknown(transport.queue_delay_ours_usec),
                or_unknown(transport.queue_delay_theirs_usec),
                or_unknown(transport.mtu_probes),
                or_unknown(transport.mtu_probes_lost),
                utp.rcvbuf,
                utp.mtu_ceiling,
                utp.cwnd_limited_ms,
                utp.rwnd_limited_ms,
                utp.app_limited_ms,
                utp.loss_cuts,
                utp.loss_cut_bytes,
                utp.delay_cut_bytes,
                utp.duplicates_received,
                client_field(peer->user_agent().sv()));
        }

        auto const priority = static_cast<int>(tor->get_priority());
        auto& group = groups[is_done ? 1U : 0U][static_cast<size_t>(std::clamp(priority, -1, 1) + 1)];
        ++group.torrents;
        group.with_pool += pool.size != 0U ? 1U : 0U;
        group.with_peers += std::empty(swarm.peers) ? 0U : 1U;
        group.peers += std::size(swarm.peers);
        group.utp_peers += n_utp;
        group.pool.add(pool);

        // A session can seed tens of thousands of idle torrents.
        if (is_done && std::empty(swarm.peers)) {
            continue;
        }

        for (auto const& webseed : swarm.webseeds) {
            n_in_flight += webseed->active_req_count(tr_direction::ClientToPeer);
        }

        auto const iter = trace.requests.find(tor->id());
        auto const requests = iter != std::end(trace.requests) ? iter->second : RequestCounts{};
        add_row(
            out,
            'T',
            t_ms,
            tor->id(),
            tor->bandwidth().get_piece_speed(now, Down).base_quantity(),
            tor->bandwidth().get_raw_speed(now, Down).base_quantity(),
            tor->bandwidth().get_piece_speed(now, Up).base_quantity(),
            tor->bandwidth().get_raw_speed(now, Up).base_quantity(),
            tor->left_until_done(),
            flag(tor->client_can_download()),
            flag(session->local_data.admin_op_pending(tor->id())),
            std::size(swarm.peers),
            n_senders,
            n_unchoked,
            n_interested,
            n_utp,
            n_seeds,
            std::size(swarm.webseeds),
            n_in_flight,
            n_desired,
            pool.size,
            limit_byps(tor->uses_speed_limit(Down) ? std::optional{ tor->speed_limit(Down) } : std::nullopt),
            flag(tor->uses_session_limits()),
            priority,
            requests.calls,
            requests.wanted,
            requests.allowed,
            requests.granted,
            requests.budget_spent,
            requests.share_cut,
            pool.handshaking,
            pool.never_tried,
            pool.fruitless,
            pool.unreachable,
            pool.candidates);
    }

    auto const all_senders = senders(now);
    auto const disk = session->local_data.stats();
    auto const usage = tr::trace::thread_usage();
    auto head = std::string{};
    add_row(
        head,
        'S',
        t_ms,
        msec(trace.max_pulse_gap),
        msec(trace.max_pulse_duration),
        usage.user_us / 1000,
        usage.sys_us / 1000,
        usage.voluntary_switches,
        usage.involuntary_switches,
        usage.major_faults,
        session->effective_write_budget_bytes() / TrBlockSize,
        session->local_data.enqueued_write_bytes(),
        session->active_request_count(),
        spare ? static_cast<int64_t>(*spare) : -1,
        session->request_refill_threshold_blocks(),
        all_senders.count,
        all_senders.rate_byps,
        limit_byps(session->active_speed_limit(Down)),
        session->top_bandwidth_.get_piece_speed(now, Down).base_quantity(),
        session->top_bandwidth_.get_raw_speed(now, Down).base_quantity(),
        limit_byps(session->active_speed_limit(Up)),
        session->top_bandwidth_.get_piece_speed(now, Up).base_quantity(),
        session->top_bandwidth_.get_raw_speed(now, Up).base_quantity(),
        disk.write_runs,
        disk.blocks_written,
        disk.hashes_from_buffers,
        disk.hashes_from_disk,
        disk.read_runs,
        disk.blocks_read,
        trace.refills,
        n_peers,
        n_torrents,
        tr_peer_socket::open_count(),
        session->peerLimit(),
        std::size(incoming_handshakes),
        trace.incoming_ok_utp,
        trace.incoming_ok_tcp,
        trace.incoming_failed,
        trace.candidate_rebuilds,
        trace.candidates_seen,
        trace.rebuilds_at_peer_limit,
        trace.rebuilds_downloads_only,
        flag(session->allowsUTP()),
        flag(session->allowsTCP()),
        std::chrono::duration_cast<std::chrono::microseconds>(State::Clock::now() - snapshot_began).count());

    for (auto is_done = size_t{}; is_done < std::size(trace.dial); ++is_done) {
        auto const& dial = trace.dial[is_done];
        add_row(
            head,
            'D',
            t_ms,
            ClassNames[is_done],
            dial.listed,
            dial.stale,
            dial.no_slot,
            dial.skipped_limit,
            dial.no_io,
            dial.started_utp,
            dial.started_tcp,
            dial.started_holepunch,
            dial.ok_utp,
            dial.ok_tcp,
            dial.failed_utp,
            dial.failed_tcp,
            dial.failed_talked);
    }

    for (auto is_done = size_t{}; is_done < std::size(groups); ++is_done) {
        for (auto priority = size_t{}; priority < std::size(groups[is_done]); ++priority) {
            auto const& group = groups[is_done][priority];
            if (group.torrents == 0U) {
                continue;
            }

            add_row(
                head,
                'G',
                t_ms,
                ClassNames[is_done],
                static_cast<int>(priority) - 1,
                group.torrents,
                group.with_pool,
                group.with_peers,
                group.peers,
                group.utp_peers,
                group.pool.size,
                group.pool.handshaking,
                group.pool.never_tried,
                group.pool.fruitless,
                group.pool.unreachable,
                group.pool.candidates);
        }
    }

    tr::trace::write(head);
    tr::trace::write(out);
    tr::trace::write_process_rows();

    trace.max_pulse_gap = {};
    trace.max_pulse_duration = {};
}
