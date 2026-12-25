// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility> // std::pair
#include <vector>

#include "libtransmission/blocklist.h"
#include "libtransmission/handshake.h"
#include "libtransmission/net.h" /* tr_address */
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h" /* tr_compare_3way */

/**
 * @addtogroup peers Peers
 * @{
 */

class tr_peerMsgs;
class tr_peer_socket;
struct tr_peer;
struct tr_peerMgr;
struct tr_known_peer_stat;
struct tr_peer_stat;
struct tr_session;
struct tr_torrent;

/* added_f's bitwise-or'ed flags */
enum : uint8_t {
    /* true if the peer supports encryption */
    ADDED_F_ENCRYPTION_FLAG = 1,
    /* true if the peer is a seed or partial seed */
    ADDED_F_UPLOAD_ONLY_FLAG = 2,
    /* true if the peer supports µTP */
    ADDED_F_UTP_FLAGS = 4,
    /* true if the peer has holepunch support */
    ADDED_F_HOLEPUNCH = 8,
    /* true if the peer telling us about this peer
     * initiated the connection (implying that it is connectible) */
    ADDED_F_CONNECTABLE = 16,
};

/**
 * Peer information that should be retained even when not connected,
 * e.g. to help us decide which peers to connect to.
 */
class tr_peer_info
{
public:
    tr_peer_info(
        tr_socket_address socket_address,
        uint8_t pex_flags,
        tr_peer_from from,
        tr_address client_external_address,
        std::function<tr_port()> get_client_advertised_port)
        : listen_socket_address_{ socket_address }
        , client_external_address_{ std::move(client_external_address) }
        , from_first_{ from }
        , from_best_{ from }
        , get_client_advertised_port_{ std::move(get_client_advertised_port) }
    {
        TR_ASSERT(!std::empty(socket_address.port()));
        ++n_known_connectable;
        set_pex_flags(pex_flags);
        update_canonical_priority();
    }

    tr_peer_info(tr_address address, uint8_t pex_flags, tr_peer_from from, std::function<tr_port()> get_client_advertised_port)
        : listen_socket_address_{ address, tr_port{} }
        , from_first_{ from }
        , from_best_{ from }
        , get_client_advertised_port_{ std::move(get_client_advertised_port) }
    {
        set_pex_flags(pex_flags);
    }

    tr_peer_info(tr_peer_info&&) = delete;
    tr_peer_info(tr_peer_info const&) = delete;
    tr_peer_info& operator=(tr_peer_info&&) = delete;
    tr_peer_info& operator=(tr_peer_info const&) = delete;

    ~tr_peer_info()
    {
        if (!std::empty(listen_socket_address_.port())) {
            [[maybe_unused]] auto const n_prev = n_known_connectable--;
            TR_ASSERT(n_prev > 0U);
        }
    }

    [[nodiscard]] static auto known_connectable_count() noexcept
    {
        return n_known_connectable;
    }

    // ---

    [[nodiscard]] constexpr auto const& listen_socket_address() const noexcept
    {
        return listen_socket_address_;
    }

    [[nodiscard]] constexpr auto const& listen_address() const noexcept
    {
        return listen_socket_address_.address();
    }

    [[nodiscard]] constexpr auto listen_port() const noexcept
    {
        return listen_socket_address_.port();
    }

    void set_listen_port(tr_port port_in) noexcept
    {
        if (auto& port = listen_socket_address_.port_; !std::empty(port_in) && port_in != port) {
            if (std::empty(port)) {
                // increment known connectable peers if we did not know the listening port of this peer before
                ++n_known_connectable;
            }
            port = port_in;
            update_canonical_priority();
        }
    }

    [[nodiscard]] auto display_name() const
    {
        return listen_socket_address_.display_name();
    }

    // ---

    [[nodiscard]] constexpr auto from_first() const noexcept
    {
        return from_first_;
    }

    [[nodiscard]] constexpr auto from_best() const noexcept
    {
        return from_best_;
    }

    constexpr void found_at(tr_peer_from from) noexcept
    {
        from_best_ = std::min(from_best_, from);
    }

    // ---

    constexpr void set_seed(bool seed = true) noexcept
    {
        is_seed_ = seed;
    }

    [[nodiscard]] constexpr auto is_seed() const noexcept
    {
        return is_seed_.value_or(false);
    }

    // nullopt until a peer's bitfield, HAVE ALL or HAVE NONE says
    [[nodiscard]] constexpr auto const& seed_status() const noexcept
    {
        return is_seed_;
    }

    // The peer's own word. It outranks hints until the peer disconnects.
    constexpr void set_upload_only(bool value = true) noexcept
    {
        is_upload_only_ = value;
        peer_said_upload_only_ = is_connected_;
    }

    // someone else's word that the peer is upload-only
    constexpr void hint_upload_only() noexcept
    {
        if (!peer_said_upload_only_) {
            is_upload_only_ = true;
        }
    }

    [[nodiscard]] constexpr auto is_upload_only() const noexcept
    {
        return is_upload_only_.value_or(false) || is_seed();
    }

    // the peer's own BEP 21 or PEX hint, or a guess from the swarm; says nothing about which pieces it has
    [[nodiscard]] constexpr auto const& upload_only_hint() const noexcept
    {
        return is_upload_only_;
    }

    // ---

    void set_connectable(bool value = true) noexcept
    {
        is_connectable_ = value;
    }

    [[nodiscard]] constexpr auto const& is_connectable() const noexcept
    {
        return is_connectable_;
    }

    // ---

    void set_utp_supported(bool value = true) noexcept
    {
        is_utp_supported_ = value;
    }

    [[nodiscard]] constexpr auto supports_utp() const noexcept
    {
        return is_utp_supported_;
    }

    // ---

    void set_encryption_preferred(bool value = true) noexcept
    {
        is_encryption_preferred_ = value;
    }

    [[nodiscard]] constexpr auto const& prefers_encryption() const noexcept
    {
        return is_encryption_preferred_;
    }

    // ---

    void set_holepunch_supported(bool value = true) noexcept
    {
        is_holepunch_supported_ = value;
    }

    [[nodiscard]] constexpr auto const& supports_holepunch() const noexcept
    {
        return is_holepunch_supported_;
    }

    // ---

    [[nodiscard]] constexpr auto compare_by_fruitless_count(tr_peer_info const& that) const noexcept
    {
        return tr_compare_3way(num_consecutive_fruitless_, that.num_consecutive_fruitless_);
    }

    [[nodiscard]] constexpr auto compare_by_piece_data_time(tr_peer_info const& that) const noexcept
    {
        return tr_compare_3way(piece_data_at_, that.piece_data_at_);
    }

    // ---

    constexpr auto set_connected(time_t now, bool is_connected = true, bool is_disconnecting = false) noexcept
    {
        if (is_connected_ == is_connected) {
            return;
        }

        connection_changed_at_ = now;

        is_connected_ = is_connected;
        peer_said_upload_only_ = false;

        if (is_connected_) {
            piece_data_at_ = {};
            reset_holepunch_attempts();
        } else if (has_transferred_piece_data()) {
            num_consecutive_fruitless_ = {};
        } else if (is_disconnecting) {
            on_fruitless_connection();
        }
    }

    [[nodiscard]] constexpr auto is_connected() const noexcept
    {
        return is_connected_;
    }

    [[nodiscard]] auto has_handshake() const noexcept
    {
        return static_cast<bool>(outgoing_handshake_);
    }

    // whether our dial to this peer still waits for an answer
    [[nodiscard]] auto is_dial_unanswered() const noexcept
    {
        return has_handshake() && !outgoing_handshake_->was_answered();
    }

    template<typename... Args>
    void start_handshake(Args&&... args)
    {
        TR_ASSERT(!outgoing_handshake_);
        if (!outgoing_handshake_) {
            outgoing_handshake_ = std::make_unique<tr_handshake>(std::forward<Args>(args)...);
        }
    }

    void destroy_handshake() noexcept
    {
        outgoing_handshake_.reset();
    }

    [[nodiscard]] auto is_in_use() const noexcept
    {
        return is_connected() || has_handshake();
    }

    // ---

    [[nodiscard]] bool is_blocklisted(tr::Blocklists const& blocklist) const
    {
        if (!blocklisted_.has_value()) {
            blocklisted_ = blocklist.contains(listen_address());
        }

        return *blocklisted_;
    }

    void set_blocklisted_dirty()
    {
        blocklisted_.reset();
    }

    // ---

    constexpr void ban() noexcept
    {
        is_banned_ = true;
    }

    [[nodiscard]] constexpr auto is_banned() const noexcept
    {
        return is_banned_;
    }

    // ---

    [[nodiscard]] constexpr auto connection_attempt_time() const noexcept
    {
        return connection_attempted_at_;
    }

    constexpr void set_connection_attempt_time(time_t value) noexcept
    {
        connection_attempted_at_ = value;
    }

    [[nodiscard]] constexpr auto connection_changed_time() const noexcept
    {
        return connection_changed_at_;
    }

    [[nodiscard]] constexpr auto latest_piece_data_time() const noexcept
    {
        return piece_data_at_;
    }

    constexpr void set_latest_piece_data_time(time_t value) noexcept
    {
        piece_data_at_ = value;
        num_consecutive_wanted_nothing_ = {};
    }

    // the earliest time we would try to connect again, or 0 while in use
    [[nodiscard]] time_t next_connection_attempt_time(time_t const now, bool const downloading) const noexcept
    {
        if (is_in_use()) {
            return {};
        }

        auto const next = std::max(connection_attempted_at_, connection_changed_at_) +
            get_reconnect_interval_secs(now, downloading);

        // only a downloading torrent has a use for a peer that wants nothing
        return downloading ? next : std::max(next, wanted_nothing_until());
    }

    [[nodiscard]] constexpr bool has_transferred_piece_data() const noexcept
    {
        return piece_data_at_ != time_t{};
    }

    // `downloading` is whether the torrent that would dial this peer has pieces left to get and may get them.
    [[nodiscard]] auto reconnect_interval_has_passed(time_t const now, bool const downloading) const noexcept
    {
        return now >= next_connection_attempt_time(now, downloading);
    }

    [[nodiscard]] constexpr std::optional<time_t> idle_secs(time_t now) const noexcept
    {
        if (!is_connected_) {
            return {};
        }

        return now - std::max(piece_data_at_, connection_changed_at_);
    }

    [[nodiscard]] auto is_inactive(time_t const now) const noexcept
    {
        return !is_in_use() && now > 0 && connection_changed_at_ > 0 && now - connection_changed_at_ >= InactiveThresSecs;
    }

    // ---

    constexpr void on_fruitless_connection() noexcept
    {
        if (num_consecutive_fruitless_ != std::numeric_limits<decltype(num_consecutive_fruitless_)>::max()) {
            ++num_consecutive_fruitless_;
        }
    }

    [[nodiscard]] constexpr auto fruitless_connection_count() const noexcept
    {
        return num_consecutive_fruitless_;
    }

    // --- a peer that a seed closed for holding an unchoke without requesting anything

    constexpr void on_wanted_nothing(time_t const now) noexcept
    {
        wanted_nothing_at_ = now;

        if (num_consecutive_wanted_nothing_ != std::numeric_limits<decltype(num_consecutive_wanted_nothing_)>::max()) {
            ++num_consecutive_wanted_nothing_;
        }
    }

    constexpr void on_wanted_something() noexcept
    {
        num_consecutive_wanted_nothing_ = {};
    }

    // whether a seed should still turn the peer away, dialed or incoming
    [[nodiscard]] constexpr bool wanted_nothing_recently(time_t const now) const noexcept
    {
        return now < wanted_nothing_until();
    }

    // ---

    constexpr void set_pex_flags(uint8_t pex_flags) noexcept
    {
        pex_flags_ = pex_flags;

        if ((pex_flags & ADDED_F_CONNECTABLE) != 0U) {
            set_connectable();
        }

        if ((pex_flags & ADDED_F_UTP_FLAGS) != 0U) {
            set_utp_supported();
        }

        if ((pex_flags & ADDED_F_ENCRYPTION_FLAG) != 0U) {
            set_encryption_preferred();
        }

        if ((pex_flags & ADDED_F_HOLEPUNCH) != 0U) {
            set_holepunch_supported();
        }

        if ((pex_flags & ADDED_F_UPLOAD_ONLY_FLAG) != 0U) {
            hint_upload_only();
        }
    }

    // ---

    [[nodiscard]] constexpr auto is_holepunch_attempt() const noexcept
    {
        return holepunch_attempts_ > 0;
    }

    [[nodiscard]] constexpr auto can_fast_retry_holepunch() const noexcept
    {
        return holepunch_attempts_ < MaxHolepunchFastRetries;
    }

    constexpr void on_holepunch_attempt(bool const unsolicited) noexcept
    {
        ++holepunch_attempts_;
        is_unsolicited_holepunch_ = unsolicited;
    }

    constexpr void reset_holepunch_attempts() noexcept
    {
        holepunch_attempts_ = {};
        is_unsolicited_holepunch_ = false;
    }

    // whether a peer asked for the punch, or for the punch that this one retries,
    // without answering a rendezvous of ours
    [[nodiscard]] constexpr auto is_unsolicited_holepunch() const noexcept
    {
        return is_unsolicited_holepunch_;
    }

    [[nodiscard]] constexpr auto holepunch_attempt_count() const noexcept
    {
        return holepunch_attempts_;
    }

    [[nodiscard]] constexpr uint8_t pex_flags() const noexcept
    {
        auto ret = pex_flags_;

        if (is_connectable_) {
            if (*is_connectable_) {
                ret |= ADDED_F_CONNECTABLE;
            } else {
                ret &= ~ADDED_F_CONNECTABLE;
            }
        }

        if (is_utp_supported_) {
            if (*is_utp_supported_) {
                ret |= ADDED_F_UTP_FLAGS;
            } else {
                ret &= ~ADDED_F_UTP_FLAGS;
            }
        }

        if (is_encryption_preferred_) {
            if (*is_encryption_preferred_) {
                ret |= ADDED_F_ENCRYPTION_FLAG;
            } else {
                ret &= ~ADDED_F_ENCRYPTION_FLAG;
            }
        }

        if (is_holepunch_supported_) {
            if (*is_holepunch_supported_) {
                ret |= ADDED_F_HOLEPUNCH;
            } else {
                ret &= ~ADDED_F_HOLEPUNCH;
            }
        }

        if (is_upload_only()) {
            ret |= ADDED_F_UPLOAD_ONLY_FLAG;
        } else {
            ret &= ~ADDED_F_UPLOAD_ONLY_FLAG;
        }

        return ret;
    }

    // ---

    void maybe_update_canonical_priority(tr_address client_external_address)
    {
        if (!client_external_address.is_valid() || client_external_address.type != listen_address().type) {
            return;
        }

        if (client_external_address == client_external_address_) {
            return;
        }

        client_external_address_ = client_external_address;

        update_canonical_priority();
    }

    [[nodiscard]] constexpr auto get_canonical_priority() const noexcept
    {
        return canonical_priority_;
    }

    // ---

    // merge two peer info objects that supposedly describes the same peer
    void merge(tr_peer_info& that) noexcept;

private:
    [[nodiscard]] constexpr time_t wanted_nothing_until() const noexcept
    {
        if (num_consecutive_wanted_nothing_ == 0U) {
            return {};
        }

        // one step up the ladder, since a first wait of 10 seconds would refuse nothing
        return wanted_nothing_at_ + backoff_secs(size_t{ num_consecutive_wanted_nothing_ } + 1U);
    }

    [[nodiscard]] constexpr time_t get_reconnect_interval_secs(time_t const now, bool const downloading) const noexcept
    {
        // BEP 55: fast-retry in holepunch mode.
        if (is_holepunch_attempt()) {
            return 0U;
        }

        // if we were recently connected to this peer and transferring piece
        // data, try to reconnect to them sooner rather that later -- we don't
        // want network troubles to get in the way of a good peer.
        auto const unreachable = is_connectable_ && !*is_connectable_;
        if (!unreachable && now - piece_data_at_ <= MinimumReconnectIntervalSecs * 2) {
            return MinimumReconnectIntervalSecs;
        }

        // otherwise, the interval depends on how many times we've tried
        // and failed to connect to the peer. Penalize peers that were
        // unreachable the last time we tried: less so for a downloading
        // torrent, which may have few peers and loses more by waiting
        // for one that was only busy.
        auto step = size_t{ num_consecutive_fruitless_ }; // wider than the count, so adding the penalty can't wrap
        if (unreachable) {
            step += downloading ? 1 : 2;
        }

        return backoff_secs(step);
    }

    // how long to leave a peer alone; callers climb a step each time it lets us down
    [[nodiscard]] static constexpr time_t backoff_secs(size_t const step) noexcept
    {
        switch (step) {
        case 0:
            return 0U;
        case 1:
            return 10U;
        case 2:
            return 60U * 2U;
        case 3:
            return 60U * 15U;
        case 4:
            return 60U * 30U;
        case 5:
            return 60U * 60U;
        default:
            return 60U * 120U;
        }
    }

    void update_canonical_priority();

    // the minimum we'll wait before attempting to reconnect to a peer
    static auto constexpr MinimumReconnectIntervalSecs = time_t{ 5U };
    static auto constexpr InactiveThresSecs = time_t{ 60 * 60 };

    // BEP 55: how many times we fast-retry a uTP holepunch before giving up and
    // falling back to normal backoff. Matches libtorrent's effective fast_reconnect
    // budget, which becomes a no-op once fast_reconnects > 1.
    static auto constexpr MaxHolepunchFastRetries = uint8_t{ 2 };

    static auto inline n_known_connectable = size_t{};

    // if the port is 0, it SHOULD mean we don't know this peer's listen socket address
    tr_socket_address listen_socket_address_;
    tr_address client_external_address_;

    time_t connection_attempted_at_ = {};
    time_t connection_changed_at_ = {};
    time_t piece_data_at_ = {};
    time_t wanted_nothing_at_ = {};

    mutable std::optional<bool> blocklisted_;
    std::optional<bool> is_connectable_;
    std::optional<bool> is_utp_supported_;
    std::optional<bool> is_encryption_preferred_;
    std::optional<bool> is_holepunch_supported_;
    std::optional<bool> is_seed_;
    std::optional<bool> is_upload_only_;

    tr_peer_from const from_first_; // where the peer was first found
    tr_peer_from from_best_; // the "best" place where this peer was found

    uint8_t num_consecutive_fruitless_ = {};
    uint8_t num_consecutive_wanted_nothing_ = {};
    uint8_t holepunch_attempts_ = {};
    bool is_unsolicited_holepunch_ = false;
    uint8_t pex_flags_ = {};

    // https://www.bittorrent.org/beps/bep_0040.html
    uint32_t canonical_priority_ = {};

    bool is_banned_ = false;
    bool is_connected_ = false;
    bool peer_said_upload_only_ = false; // whether is_upload_only_ is the connected peer's own word

    std::unique_ptr<tr_handshake> outgoing_handshake_;

    std::function<tr_port()> const get_client_advertised_port_;
};

struct tr_pex {
    tr_pex() = default;

    explicit tr_pex(tr_socket_address socket_address_in, uint8_t flags_in = {})
        : socket_address{ std::move(socket_address_in) }
        , flags{ flags_in }
    {
    }

    template<typename OutputIt>
    OutputIt to_compact(OutputIt out) const // NOLINT(modernize-use-nodiscard)
    {
        return socket_address.to_compact(out);
    }

    template<typename OutputIt>
    static OutputIt to_compact(OutputIt out, std::span<tr_pex const> const pex)
    {
        for (auto const& p : pex) {
            out = p.to_compact(out);
        }
        return out;
    }

    [[nodiscard]] static std::vector<tr_pex> from_compact_ipv4(
        std::span<std::byte const> compact,
        std::span<uint8_t const> added_f);

    template<typename Compact, typename AddedF = std::span<uint8_t const>>
        requires(!requires(Compact const& compact, AddedF const& added_f) {
            std::span<std::byte const>{ compact };
            std::span<uint8_t const>{ added_f };
        })
    [[nodiscard]] static std::vector<tr_pex> from_compact_ipv4(Compact const& compact, AddedF const& added_f)
    {
        auto const added_f_span = std::span{ added_f };
        return from_compact_ipv4(
            std::as_bytes(std::span<typename Compact::value_type const>{ compact }),
            std::span{ reinterpret_cast<uint8_t const*>(added_f_span.data()), added_f_span.size_bytes() });
    }

    [[nodiscard]] static std::vector<tr_pex> from_compact_ipv6(
        std::span<std::byte const> compact,
        std::span<uint8_t const> added_f);

    template<typename Compact, typename AddedF = std::span<uint8_t const>>
        requires(!requires(Compact const& compact, AddedF const& added_f) {
            std::span<std::byte const>{ compact };
            std::span<uint8_t const>{ added_f };
        })
    [[nodiscard]] static std::vector<tr_pex> from_compact_ipv6(Compact const& compact, AddedF const& added_f)
    {
        auto const added_f_span = std::span{ added_f };
        return from_compact_ipv6(
            std::as_bytes(std::span<typename Compact::value_type const>{ compact }),
            std::span{ reinterpret_cast<uint8_t const*>(added_f_span.data()), added_f_span.size_bytes() });
    }

    [[nodiscard]] std::string display_name() const
    {
        return socket_address.display_name();
    }

    [[nodiscard]] auto operator<=>(tr_pex const& that) const noexcept
    {
        return socket_address <=> that.socket_address;
    }

    [[nodiscard]] bool operator==(tr_pex const& that) const noexcept
    {
        return (*this <=> that) == 0;
    }

    [[nodiscard]] bool is_valid() const noexcept
    {
        return socket_address.is_valid();
    }

    [[nodiscard]] bool is_valid_for_peers(tr_peer_from from) const noexcept
    {
        return socket_address.is_valid_for_peers(from);
    }

    tr_socket_address socket_address;

    uint8_t flags = 0;
};

[[nodiscard]] tr_peerMgr* tr_peerMgrNew(tr_session* session);

void tr_peerMgrFree(tr_peerMgr const* manager);

[[nodiscard]] std::vector<tr_block_span_t> tr_peerMgrGetNextRequests(tr_torrent* torrent, tr_peer const* peer, size_t numwant);

// Give the peers and webseeds of `torrents` a chance to request more blocks.
void tr_peerMgrRefillRequests(tr_peerMgr* manager, std::span<tr_torrent_id_t const> torrents);

// The peers and webseeds sending to us over all torrents, and how fast they deliver.
struct tr_peerMgrSenders {
    size_t count = 0U;
    uint64_t rate_byps = 0U;
    // Which count this is. Each counted sender keeps it in tr_peer::sender_count_id.
    uint64_t id = 0U;
};

// How many blocks a sender delivering at `rate_byps` may have requested and not yet received, out of
// `requestable`, when `senders`, which include it, share them.
//
// The share is the sender's part of the rate at which all senders deliver, so every sender holds the
// same seconds of data in flight and a fast one isn't held to a slow one's share. Half an equal part
// is the floor, so a sender can start before it has a rate.
[[nodiscard]] size_t tr_peerMgrRequestShareBlocks(uint64_t requestable, tr_peerMgrSenders const& senders, uint64_t rate_byps);

namespace tr::detail
{
// For tests. Without the periodic peer pulse, only a request refill
// sends new requests.
void tr_peerMgrStopBandwidthTimer(tr_peerMgr* manager);

// For tests. Does now what the periodic rechoke does.
void tr_peerMgrRechoke(tr_peerMgr* manager);

// For tests. Counts the senders now, instead of within the last quarter second, and keeps the
// count for the requests that follow.
[[nodiscard]] tr_peerMgrSenders tr_peerMgrCountSenders(tr_peerMgr* manager);

// For tests. The peers a new list of outbound dials would hold, the first to be dialed first.
[[nodiscard]] std::vector<std::pair<tr_torrent_id_t, tr_socket_address>> tr_peerMgrOutboundCandidates(tr_peerMgr* manager);

// For tests. Runs the periodic choke and connection upkeep now.
void tr_peerMgrPulse(tr_peerMgr* manager);

// For tests. What `tor` knows about the peer at `address`, or nullptr if it doesn't know the peer.
[[nodiscard]] std::shared_ptr<tr_peer_info> tr_peerMgrKnownPeer(tr_torrent const* tor, tr_socket_address const& address);

// For tests. Whether `tor` holds a wishlist, which its first block request builds.
[[nodiscard]] bool tr_peerMgrHasWishlist(tr_torrent const* tor);
} // namespace tr::detail

void tr_peerMgrAddIncoming(tr_peerMgr* manager, std::shared_ptr<tr_peer_socket> socket);

size_t tr_peerMgrAddPex(tr_torrent* tor, tr_peer_from from, std::span<tr_pex const> pex);

// BEP 55: Record that a connected peer introduced the given endpoints via PEX.
// The sender_socket_address is the relay's socket address (the peer who sent us the PEX message).
void tr_peerMgrRecordPexIntroducers(
    tr_torrent* tor,
    tr_socket_address const& sender_socket_address,
    std::span<tr_pex const> pex);

enum : uint8_t { TR_PEERS_CONNECTED, TR_PEERS_INTERESTING };

[[nodiscard]] std::vector<tr_pex> tr_peerMgrGetPeers(
    tr_torrent const* tor,
    uint8_t address_type,
    uint8_t peer_list_mode,
    size_t max_peer_count);

void tr_peerMgrAddTorrent(tr_peerMgr* manager, struct tr_torrent* tor);

// return the number of connected peers that have `piece`, or -1 if we already have it
[[nodiscard]] int8_t tr_peerMgrPieceAvailability(tr_torrent const* tor, tr_piece_index_t piece);

void tr_peerMgrTorrentAvailability(tr_torrent const* tor, std::span<int8_t> tab);

[[nodiscard]] uint64_t tr_peerMgrGetDesiredAvailable(tr_torrent const* tor);

[[nodiscard]] std::vector<tr_peer_stat> tr_peerMgrPeerStats(tr_torrent const* tor);

[[nodiscard]] std::vector<tr_known_peer_stat> tr_peerMgrKnownPeerStats(tr_torrent const* tor);

[[nodiscard]] tr_webseed_view tr_peerMgrWebseed(tr_torrent const* tor, size_t i);

// BEP 55: Holepunch extension relay.
// Called when a connected peer sends us a rendezvous message.
// Finds the target among connected peers and sends connect to both sides.
void tr_peerMgrHandleHolepunchRendezvous(tr_torrent* tor, tr_peerMsgs& sender, tr_socket_address const& target_endpoint);

// BEP 55: Initiate an outgoing uTP-only connection to an endpoint in response
// to a received connect message. The normal handshake, socket, blocklist, and
// peer-limit checks still apply. A connect that doesn't answer one of our
// rendezvous is unsolicited, and is held to tighter limits.
void tr_peerMgrConnectHolepunch(tr_torrent* tor, tr_socket_address const& endpoint, bool unsolicited);

/* @} */
