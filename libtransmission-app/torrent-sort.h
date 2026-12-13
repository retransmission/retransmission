// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <type_traits>

#include <sigslot/signal.hpp>

#include "libtransmission/quark.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

class Prefs;

namespace detail
{

// Orders two torrents by `mode`'s keys, the torrent listed first greatest.
// Equivalent when those keys tie, and always for `SortByName`.
[[nodiscard]] std::partial_ordering compare_torrents(Torrent const& a, Torrent const& b, SortMode mode);

// The fields `compare_torrents()` reads for `mode`, so a change to one of them may move a torrent.
[[nodiscard]] constexpr TorrentFieldSet sort_mode_fields(SortMode const mode) noexcept
{
    auto constexpr Ratio = Torrent::fields<TR_KEY_upload_ratio>();
    auto constexpr Progress = Torrent::percent_complete_fields() |
        Torrent::effective_seed_ratio_fields() |
        Torrent::fields<TR_KEY_queue_position>() |
        Ratio;
    auto constexpr State = Torrent::fields<TR_KEY_error, TR_KEY_queue_position, TR_KEY_status>() | Progress;

    switch (mode) {
    case SortMode::SortByActivity:
        return Torrent::fields<
                   TR_KEY_peers_getting_from_us,
                   TR_KEY_rate_download,
                   TR_KEY_rate_upload,
                   TR_KEY_webseeds_sending_to_us>() |
            State;

    case SortMode::SortByAge:
        return Torrent::fields<TR_KEY_added_date>();

    case SortMode::SortByEta:
        return Torrent::fields<TR_KEY_eta>();

    case SortMode::SortByProgress:
        return Progress;

    case SortMode::SortByQueue:
        return Torrent::fields<TR_KEY_queue_position>();

    case SortMode::SortByRatio:
        return Ratio;

    case SortMode::SortBySize:
        return Torrent::fields<TR_KEY_size_when_done>();

    case SortMode::SortByState:
        return State;

    default:
        return {};
    }
}

} // namespace detail

/**
 * The main window's torrent order as the prefs hold it: a sort mode
 * (`sort_mode`) and a direction (`sort_reversed`). A view sorts by
 * `compare()`, sorts every row again when `changed` fires, and places a
 * torrent again when its change bits meet `fields()`.
 */
class TorrentSorter
{
public:
    // How the order compares with before a change. A view that can reuse its
    // order uses this, e.g. `Gtk::Sorter::Change`: `Inverted` reverses it.
    enum class Change : uint8_t {
        Different,
        Inverted,
    };

    explicit TorrentSorter(Prefs const& prefs);
    ~TorrentSorter() = default;
    TorrentSorter(TorrentSorter&&) = delete;
    TorrentSorter(TorrentSorter const&) = delete;
    TorrentSorter& operator=(TorrentSorter&&) = delete;
    TorrentSorter& operator=(TorrentSorter const&) = delete;

    // Less when `a` is listed before `b`: by the sort mode's keys, then by
    // name, then by info hash, the whole order reversed if the prefs say so.
    //
    // `compare_names()` compares the two names as the user's locale collates
    // them, ignoring case, e.g. with `g_utf8_collate_key()` or a `QCollator`.
    // The toolkit supplies it: libtransmission has no collation tables of its
    // own. It runs only when the sort keys tie.
    template<typename CompareNames>
        requires std::is_invocable_r_v<std::weak_ordering, CompareNames const&>
    [[nodiscard]] std::weak_ordering compare(Torrent const& a, Torrent const& b, CompareNames const& compare_names) const
    {
        auto val = compare_keys(a, b);

        if (val == 0) {
            val = compare_names();
        }

        if (val == 0) {
            val = a.hash() <=> b.hash();
        }

        return reversed_ ? 0 <=> val : val;
    }

    // the fields to watch: a change to any other can't move a torrent, given the sort mode set now
    [[nodiscard]] TorrentFieldSet fields() const noexcept;

    // `compare()` may answer differently
    sigslot::signal<Change> changed;

private:
    // the sort mode's keys alone, in list order; equivalent if they can't order the two
    [[nodiscard]] std::weak_ordering compare_keys(Torrent const& a, Torrent const& b) const;

    // reads `key` from the prefs; returns how the order changed, if it did
    std::optional<Change> load(tr_quark key);

    Prefs const& prefs_;
    SortMode mode_ = DefaultSortMode;
    bool reversed_ = false;
    sigslot::scoped_connection prefs_connection_;
};

} // namespace tr::app
