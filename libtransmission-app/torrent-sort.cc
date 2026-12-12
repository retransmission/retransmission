// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-sort.h"

#include <compare>
#include <limits>
#include <optional>
#include <utility>

#include "libtransmission/quark.h"
#include "libtransmission/values.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{
namespace
{

// None sorts below every number, Infinite above
[[nodiscard]] constexpr double ratio_sort_key(tr::Values::Ratio const& ratio) noexcept
{
    if (ratio.is_infinite()) {
        return std::numeric_limits<double>::infinity();
    }

    return ratio.to_double().value_or(-1.0);
}

[[nodiscard]] std::partial_ordering compare_ratio(Torrent const& a, Torrent const& b) noexcept
{
    return ratio_sort_key(a.upload_ratio()) <=> ratio_sort_key(b.upload_ratio());
}

// progress toward the seed ratio; a torrent without a ratio to reach sorts after one still working on it
[[nodiscard]] std::partial_ordering compare_seed_progress(Torrent const& a, Torrent const& b)
{
    auto const a_limit = a.effective_seed_ratio();
    auto const b_limit = b.effective_seed_ratio();
    auto const a_ratio = ratio_sort_key(a.upload_ratio());
    auto const b_ratio = ratio_sort_key(b.upload_ratio());

    if (!a_limit && !b_limit) {
        return a_ratio <=> b_ratio;
    }

    if (!a_limit) {
        return b_ratio < *b_limit ? std::partial_ordering::greater : std::partial_ordering::less;
    }

    if (!b_limit) {
        return a_ratio < *a_limit ? std::partial_ordering::less : std::partial_ordering::greater;
    }

    // a limit that isn't positive sorts after one that is
    auto const a_positive = *a_limit > 0;
    auto const b_positive = *b_limit > 0;

    if (a_positive != b_positive) {
        return a_positive ? std::partial_ordering::less : std::partial_ordering::greater;
    }

    return a_positive ? a_ratio / *a_limit <=> b_ratio / *b_limit : a_ratio <=> b_ratio;
}

// a torrent without an ETA sorts before one with one
[[nodiscard]] std::strong_ordering compare_eta(Torrent const& a, Torrent const& b) noexcept
{
    if (a.has_eta() && b.has_eta()) {
        return a.eta() <=> b.eta();
    }

    return static_cast<int>(a.has_eta()) <=> static_cast<int>(b.has_eta());
}

// swapped operands: the head of the queue compares greatest
[[nodiscard]] constexpr std::strong_ordering compare_queue(Torrent const& a, Torrent const& b) noexcept
{
    return b.queue_position() <=> a.queue_position();
}

} // namespace

namespace detail
{

// NB: `sort_mode_fields(mode)` lists every field read here; keep them in sync
std::partial_ordering compare_torrents(Torrent const& a, Torrent const& b, SortMode const mode)
{
    auto val = std::partial_ordering::equivalent;

    switch (mode) {
    case SortMode::SortByQueue:
        val = compare_queue(a, b);
        break;

    case SortMode::SortBySize:
        val = a.size_when_done() <=> b.size_when_done();
        break;

    case SortMode::SortByAge:
        val = a.added_date() <=> b.added_date();
        break;

    case SortMode::SortById:
        val = a.id() <=> b.id();
        break;

    case SortMode::SortByActivity:
        val = a.download_speed() + a.upload_speed() <=> b.download_speed() + b.upload_speed();

        if (val == 0) {
            val = a.peers_getting_from_us() + a.webseeds_sending_to_us() <=>
                b.peers_getting_from_us() + b.webseeds_sending_to_us();
        }

        [[fallthrough]];

    case SortMode::SortByState:
        if (val == 0) {
            val = static_cast<int>(b.is_paused()) <=> static_cast<int>(a.is_paused());
        }

        if (val == 0) {
            val = a.activity() <=> b.activity();
        }

        if (val == 0) {
            val = compare_queue(a, b);
        }

        if (val == 0) {
            val = static_cast<int>(a.has_error()) <=> static_cast<int>(b.has_error());
        }

        [[fallthrough]];

    case SortMode::SortByProgress:
        if (val == 0) {
            val = a.metadata_percent_complete() <=> b.metadata_percent_complete();
        }

        if (val == 0) {
            val = a.percent_complete() <=> b.percent_complete();
        }

        if (val == 0) {
            val = compare_seed_progress(a, b);
        }

        if (val == 0) {
            val = compare_queue(a, b);
        }

        [[fallthrough]];

    case SortMode::SortByRatio:
        if (val == 0) {
            val = compare_ratio(a, b);
        }

        break;

    case SortMode::SortByEta:
        val = compare_eta(a, b);
        break;

    default:
        break;
    }

    return val;
}

} // namespace detail

// ---

TorrentSorter::TorrentSorter(Prefs const& prefs)
    : prefs_{ prefs }
{
    for (auto const key : { TR_KEY_sort_mode, TR_KEY_sort_reversed }) {
        load(key);
    }

    prefs_connection_ = prefs_.observe_changes([this](tr_quark const key) {
        if (auto const change = load(key)) {
            changed(*change);
        }
    });
}

std::optional<TorrentSorter::Change> TorrentSorter::load(tr_quark const key)
{
    switch (key) {
    case TR_KEY_sort_mode:
        if (auto const was = std::exchange(mode_, prefs_.get<SortMode>(key)); was != mode_) {
            return Change::Different;
        }
        return {};

    case TR_KEY_sort_reversed:
        if (auto const was = std::exchange(reversed_, prefs_.get<bool>(key)); was != reversed_) {
            return Change::Inverted;
        }
        return {};

    default:
        return {};
    }
}

std::weak_ordering TorrentSorter::compare_keys(Torrent const& a, Torrent const& b) const
{
    // `compare_torrents()` ranks the torrent listed first greatest, so ask it about `b` first
    auto const val = detail::compare_torrents(b, a, mode_);

    if (val < 0) {
        return std::weak_ordering::less;
    }

    if (val > 0) {
        return std::weak_ordering::greater;
    }

    return std::weak_ordering::equivalent;
}

TorrentFieldSet TorrentSorter::fields() const noexcept
{
    // and the name and hash that break its ties
    return detail::sort_mode_fields(mode_) | Torrent::fields<TR_KEY_hash_string, TR_KEY_name>();
}

} // namespace tr::app
