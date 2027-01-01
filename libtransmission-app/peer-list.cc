// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/peer-list.h"

#include <compare>
#include <cstddef> // size_t
#include <ctime> // time_t
#include <optional>
#include <string_view>
#include <utility> // std::move()

#include <libtransmission/string-utils.h> // tr_strlower()
#include <libtransmission/types.h> // tr_peer_from, tr_torrent_id_t
#include <libtransmission/values.h>
#include <libtransmission/web-utils.h> // tr_addressSortKey()

#include "libtransmission-app/duration.h" // seconds_between()
#include "libtransmission-app/torrent.h"

namespace tr::app
{

PeerState peer_state(Peer const& peer, time_t const now) noexcept
{
    if (peer.is_connected) {
        return PeerState::Connected;
    }
    if (peer.is_connecting) {
        return PeerState::Connecting;
    }
    if (peer.is_banned) {
        return PeerState::Banned;
    }
    if (peer.is_blocklisted) {
        return PeerState::Blocked;
    }
    if (peer.next_attempt_time > now) {
        return PeerState::Backoff;
    }
    return peer.is_inactive ? PeerState::Idle : PeerState::Waiting;
}

std::optional<tr_peer_from> peer_source(std::string_view const from) noexcept
{
    static constexpr auto Sources = std::to_array<std::pair<std::string_view, tr_peer_from>>({
        { "incoming", TR_PEER_FROM_INCOMING },
        { "lpd", TR_PEER_FROM_LPD },
        { "tracker", TR_PEER_FROM_TRACKER },
        { "dht", TR_PEER_FROM_DHT },
        { "pex", TR_PEER_FROM_PEX },
        { "resume", TR_PEER_FROM_RESUME },
        { "ltep", TR_PEER_FROM_LTEP },
        { "holepunch", TR_PEER_FROM_HOLEPUNCH },
    });
    static_assert(std::size(Sources) == TR_PEER_FROM_N_TYPES);

    for (auto const& [name, source] : Sources) {
        if (name == from) {
            return source;
        }
    }
    return {};
}

PeerStatusLines peer_status_lines(Peer const& peer, bool const torrent_is_paused, bool const torrent_is_done, time_t const now)
{
    using Phrase = PeerStatusLine::Phrase;

    auto lines = PeerStatusLines{};

    switch (peer_state(peer, now)) {
    case PeerState::Connected:
        break;

    case PeerState::Connecting:
        lines.push_back({ .phrase = Phrase::Handshaking });
        break;

    case PeerState::Banned:
        lines.push_back({ .phrase = Phrase::CorruptData });
        break;

    case PeerState::Blocked:
        lines.push_back({ .phrase = Phrase::OnBlocklist });
        break;

    case PeerState::Backoff:
        if (peer.is_connectable == false) {
            lines.push_back({ .phrase = Phrase::Unreachable });
        }
        if (peer.fruitless_count > 0U) {
            lines.push_back({ .phrase = Phrase::Fruitless, .count = peer.fruitless_count });
        }
        if (std::empty(lines)) {
            lines.push_back({ .phrase = Phrase::RecentlyDisconnected });
        }
        if (torrent_is_paused) {
            lines.push_back({ .phrase = Phrase::TorrentPaused });
        } else {
            lines.push_back({ .phrase = Phrase::NextAttempt, .seconds = seconds_between(now, peer.next_attempt_time) });
        }
        break;

    case PeerState::Idle:
        if (peer.connection_changed_time != 0) {
            lines.push_back({ .phrase = Phrase::Inactive, .seconds = seconds_between(peer.connection_changed_time, now) });
        }
        lines.push_back({ .phrase = Phrase::DroppedFirst });
        break;

    case PeerState::Waiting:
        if (torrent_is_paused) {
            lines.push_back({ .phrase = Phrase::TorrentPaused });
        } else if (torrent_is_done && (peer.is_upload_only == true || peer.is_seed == true)) {
            lines.push_back({ .phrase = Phrase::NothingToExchange });
        } else {
            lines.push_back({ .phrase = Phrase::NeedsSlot });
        }
        break;
    }

    return lines;
}

PeerAddressKey::PeerAddressKey(std::string_view const address)
{
    if (auto const ip = tr_addressSortKey(address)) {
        ip_ = *ip;
        return;
    }

    is_text_ = true;
    text_ = tr_strlower(address);
}

PeerListItem::PeerListItem(
    tr_torrent_id_t const torrent_id,
    Peer peer,
    tr::Values::Percent const progress,
    PeerState const state)
    : peer_{ std::move(peer) }
    , address_key_{ peer_.address }
    , progress_{ progress }
    , torrent_id_{ torrent_id }
    , state_{ state }
{
}

PeerListItem::PeerListItem(Torrent const& tor, Peer const& peer, time_t const now)
    : PeerListItem{ tor.id(), peer, tor.peer_progress(peer), peer_state(peer, now) }
{
    // a queued or checking torrent connects to nobody either
    torrent_is_paused_ = !tor.is_ready_to_transfer();
    torrent_is_done_ = tor.has_metadata() && tor.is_done();
}

PeerStatusLines PeerListItem::status_lines(time_t const now) const
{
    return peer_status_lines(peer_, torrent_is_paused_, torrent_is_done_, now);
}

PeerKey PeerListItem::key() const
{
    return { .torrent_id = torrent_id_, .address = peer_.address, .port = peer_.port, .is_connected = peer_.is_connected };
}

PeerListItem::Cells PeerListItem::cells() const
{
    auto const speed = [](tr::Values::Speed const value) {
        return value.is_zero() ? std::nullopt : std::optional{ value };
    };
    auto const count = [](size_t const value) {
        return value == 0U ? std::nullopt : std::optional{ value };
    };

    return {
        .upload_speed = speed(peer_.rate_to_peer),
        .upload_requests = count(peer_.active_reqs_to_client),
        .download_speed = speed(peer_.rate_to_client),
        .download_requests = count(peer_.active_reqs_to_peer),
        .progress = progress_ == tr::Values::Percent{} ? std::nullopt : std::optional{ progress_ },
        .fails = count(peer_.fruitless_count),
    };
}

std::weak_ordering PeerListItem::compare(PeerListItem const& that, PeerColumn const column) const
{
    if (auto const val = compare_column(that, column); val != 0) {
        return val;
    }

    // a stable order for ties, e.g. the many peers sending nothing
    if (auto const val = address_key_ <=> that.address_key_; val != 0) {
        return val;
    }
    if (auto const val = peer_.port <=> that.peer_.port; val != 0) {
        return val;
    }
    return torrent_id_ <=> that.torrent_id_;
}

std::weak_ordering PeerListItem::compare_column(PeerListItem const& that, PeerColumn const column) const
{
    auto const& a = peer_;
    auto const& b = that.peer_;

    switch (column) {
    case PeerColumn::Encrypted:
        return static_cast<int>(b.is_encrypted) <=> static_cast<int>(a.is_encrypted); // encrypted first
    case PeerColumn::UploadSpeed:
        return a.rate_to_peer <=> b.rate_to_peer;
    case PeerColumn::UploadRequests:
        return a.active_reqs_to_client <=> b.active_reqs_to_client;
    case PeerColumn::DownloadSpeed:
        return a.rate_to_client <=> b.rate_to_client;
    case PeerColumn::DownloadRequests:
        return a.active_reqs_to_peer <=> b.active_reqs_to_peer;
    case PeerColumn::Progress:
        return progress_ <=> that.progress_;
    case PeerColumn::Flags:
        return a.flags <=> b.flags;
    case PeerColumn::State:
        return state_ <=> that.state_;
    case PeerColumn::Address:
        return address_key_ <=> that.address_key_;
    case PeerColumn::Client:
        return tr_strlower(a.client_name.sv()) <=> tr_strlower(b.client_name.sv());
    case PeerColumn::Source:
        return peer_source(a.from_first.sv()) <=> peer_source(b.from_first.sv());
    case PeerColumn::Fails:
        return a.fruitless_count <=> b.fruitless_count;
    }

    return std::weak_ordering::equivalent;
}

} // namespace tr::app
