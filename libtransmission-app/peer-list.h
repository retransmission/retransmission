// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <compare>
#include <cstddef> // size_t
#include <cstdint> // int64_t, uint16_t, uint8_t
#include <ctime> // time_t
#include <functional> // std::invoke()
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility> // std::move(), std::pair

#include <small/vector.hpp>

#include <libtransmission/types.h> // tr_peer_from, tr_torrent_id_t
#include <libtransmission/values.h>
#include <libtransmission/web-utils.h> // tr_address_sort_key

#include "libtransmission-app/keyed-rows.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

enum class PeerFlag : uint8_t {
    Utp, // T: connected over µTP
    OptimisticUnchoke, // O
    DownloadingFrom, // D
    WouldDownloadFrom, // d: we would download from the peer if it unchoked us
    UploadingTo, // U
    WouldUploadTo, // u: the peer would download from us if we unchoked it
    UnchokedUsUninterested, // K: the peer unchoked us, but we're not interested
    UnchokedPeerUninterested, // ?: we unchoked the peer, but it's not interested
    Encrypted, // E
    SupportsHolepunch, // h: BEP 55
    FromDht, // H
    FromPex, // X
    Incoming, // I
};

// Each flag and the letter that names it in `Peer::flags`, in the order the session writes them
inline constexpr auto PeerFlagLetters = std::to_array<std::pair<PeerFlag, char>>({
    { PeerFlag::Utp, 'T' },
    { PeerFlag::OptimisticUnchoke, 'O' },
    { PeerFlag::DownloadingFrom, 'D' },
    { PeerFlag::WouldDownloadFrom, 'd' },
    { PeerFlag::UploadingTo, 'U' },
    { PeerFlag::WouldUploadTo, 'u' },
    { PeerFlag::UnchokedUsUninterested, 'K' },
    { PeerFlag::UnchokedPeerUninterested, '?' },
    { PeerFlag::Encrypted, 'E' },
    { PeerFlag::SupportsHolepunch, 'h' },
    { PeerFlag::FromDht, 'H' },
    { PeerFlag::FromPex, 'X' },
    { PeerFlag::Incoming, 'I' },
});

// A peer's place in the swarm, in sort order: the nearest to a connection first
enum class PeerState : uint8_t {
    Connected,
    Connecting,
    Waiting, // can be tried now
    Backoff, // must not be tried until its `next_attempt_time`
    Idle,
    Banned,
    Blocked,
};

[[nodiscard]] PeerState peer_state(Peer const& peer, time_t now) noexcept;

// The source that a peer's `from_first` names, or nullopt if this version does not know it
[[nodiscard]] std::optional<tr_peer_from> peer_source(std::string_view from) noexcept;

// each client maps `phrase` to its own sentence, filled from the fields that phrase names
struct PeerStatusLine {
    enum class Phrase : uint8_t {
        Handshaking,
        CorruptData,
        OnBlocklist,

        // why a peer is in backoff, and until when
        Unreachable,
        Fruitless, // `count` connections in a row exchanged no data
        RecentlyDisconnected,
        NextAttempt, // in `seconds`

        // an idle peer
        Inactive, // for `seconds`
        DroppedFirst, // when the session trims its list of known peers

        // what a waiting peer waits for
        TorrentPaused,
        NothingToExchange, // neither side wants data
        NeedsSlot,
    };

    Phrase phrase = {};
    int64_t seconds = 0;
    int64_t count = 0;

    [[nodiscard]] bool operator==(PeerStatusLine const&) const noexcept = default;
};

using PeerStatusLines = small::max_size_vector<PeerStatusLine, 3>;

// why `peer` is in its `peer_state()`; none for a connected peer
[[nodiscard]] PeerStatusLines peer_status_lines(Peer const& peer, bool torrent_is_paused, bool torrent_is_done, time_t now);

// IPv4, then IPv6, each numerically, then any other address as text, ignoring ASCII case
class PeerAddressKey
{
public:
    PeerAddressKey() = default;
    explicit PeerAddressKey(std::string_view address);

    [[nodiscard]] std::strong_ordering operator<=>(PeerAddressKey const&) const = default;
    [[nodiscard]] bool operator==(PeerAddressKey const&) const = default;

private:
    // declared in sort order
    bool is_text_ = false; // false sorts IP addresses first
    tr_address_sort_key ip_ = {};
    std::string text_; // lowercase
};

// A peer list's columns, in display order
enum class PeerColumn : uint8_t {
    Encrypted,
    UploadSpeed,
    UploadRequests,
    DownloadSpeed,
    DownloadRequests,
    Progress,
    Flags,
    Address,
    Client,
};

inline constexpr auto PeerColumns = std::to_array<PeerColumn>({
    PeerColumn::Encrypted,
    PeerColumn::UploadSpeed,
    PeerColumn::UploadRequests,
    PeerColumn::DownloadSpeed,
    PeerColumn::DownloadRequests,
    PeerColumn::Progress,
    PeerColumn::Flags,
    PeerColumn::Address,
    PeerColumn::Client,
});

// Whether `column` is shown only when `show_extra_peer_details` is set
[[nodiscard]] constexpr bool is_extra_peer_column(PeerColumn const column) noexcept
{
    return column == PeerColumn::UploadRequests || column == PeerColumn::DownloadRequests;
}

// a peer list starts out sorted by this column, ascending
inline constexpr auto DefaultPeerSortColumn = PeerColumn::Address;

// the port matters: peers behind one NAT share an address
struct PeerKey {
    tr_torrent_id_t torrent_id = {};
    std::string address;
    uint16_t port = 0;

    [[nodiscard]] std::strong_ordering operator<=>(PeerKey const&) const = default;
    [[nodiscard]] bool operator==(PeerKey const&) const = default;
};

class PeerListItem
{
public:
    PeerListItem(tr_torrent_id_t torrent_id, Peer peer, tr::Values::Percent progress);
    PeerListItem(Torrent const& tor, Peer const& peer);

    [[nodiscard]] constexpr auto torrent_id() const noexcept
    {
        return torrent_id_;
    }

    [[nodiscard]] constexpr auto const& peer() const noexcept
    {
        return peer_;
    }

    [[nodiscard]] PeerKey key() const;

    // a zero is nullopt, a blank cell, so the busy peers stand out in a long list
    struct Cells {
        std::optional<tr::Values::Speed> upload_speed;
        std::optional<size_t> upload_requests;
        std::optional<tr::Values::Speed> download_speed;
        std::optional<size_t> download_requests;
        std::optional<tr::Values::Percent> progress;
    };

    [[nodiscard]] Cells cells() const;

    // by `column`, then address, port, and torrent; client names ignore ASCII case
    [[nodiscard]] std::weak_ordering compare(PeerListItem const& that, PeerColumn column) const;

private:
    [[nodiscard]] std::weak_ordering compare_column(PeerListItem const& that, PeerColumn column) const;

    Peer peer_;
    PeerAddressKey address_key_;
    tr::Values::Percent progress_; // see `Torrent::peer_progress()`
    tr_torrent_id_t torrent_id_ = {};
};

// `add(item)` returns a new peer's row, `update(row, item)` refreshes a known peer's,
// and `remove(row)` takes the row of each peer that has left.
template<typename Row, typename Add, typename Update, typename Remove>
void refresh_peer_rows(
    KeyedRows<PeerKey, Row>& rows,
    std::span<Torrent const* const> const torrents,
    Add const& add,
    Update const& update,
    Remove const& remove)
{
    for (auto const* const tor : torrents) {
        for (auto const& peer : tor->peers()) {
            auto item = PeerListItem{ *tor, peer };
            auto const key = item.key();
            rows.add_or_update(
                key,
                [&add, &item] { return std::invoke(add, std::move(item)); },
                [&update, &item](Row& row) { std::invoke(update, row, std::move(item)); });
        }
    }

    rows.remove_unseen(remove);
}

} // namespace tr::app
