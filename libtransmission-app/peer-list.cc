// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/peer-list.h"

#include <algorithm> // std::lexicographical_compare_three_way(), std::ranges::transform()
#include <compare>
#include <cstddef> // size_t
#include <optional>
#include <iterator> // std::back_inserter(), std::begin(), std::end()
#include <string_view>
#include <utility> // std::move()

#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/values.h>
#include <libtransmission/web-utils.h> // tr_addressSortKey()

#include "libtransmission-app/torrent.h"

namespace tr::app
{
namespace
{

// unlike `std::tolower()`, leaves UTF-8 bytes alone in every locale
[[nodiscard]] constexpr char to_ascii_lower(char const ch) noexcept
{
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] std::weak_ordering compare_ignoring_ascii_case(std::string_view const a, std::string_view const b) noexcept
{
    return std::lexicographical_compare_three_way(
        std::begin(a),
        std::end(a),
        std::begin(b),
        std::end(b),
        [](char const x, char const y) {
            return static_cast<unsigned char>(to_ascii_lower(x)) <=> static_cast<unsigned char>(to_ascii_lower(y));
        });
}

} // namespace

PeerAddressKey::PeerAddressKey(std::string_view const address)
{
    if (auto const ip = tr_addressSortKey(address)) {
        ip_ = *ip;
        return;
    }

    is_text_ = true;
    text_.reserve(std::size(address));
    std::ranges::transform(address, std::back_inserter(text_), to_ascii_lower);
}

// ---

PeerListItem::PeerListItem(tr_torrent_id_t const torrent_id, Peer peer, tr::Values::Percent const progress)
    : peer_{ std::move(peer) }
    , address_key_{ peer_.address }
    , progress_{ progress }
    , torrent_id_{ torrent_id }
{
}

PeerListItem::PeerListItem(Torrent const& tor, Peer const& peer)
    : PeerListItem{ tor.id(), peer, tor.peer_progress(peer) }
{
}

PeerKey PeerListItem::key() const
{
    return { .torrent_id = torrent_id_, .address = peer_.address, .port = peer_.port };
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
    case PeerColumn::Address:
        return address_key_ <=> that.address_key_;
    case PeerColumn::Client:
        return compare_ignoring_ascii_case(a.client_name.sv(), b.client_name.sv());
    }

    return std::weak_ordering::equivalent;
}

} // namespace tr::app
