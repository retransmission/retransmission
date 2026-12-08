// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstddef> // size_t
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/shared-string.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/torrent-list.h"

namespace tr::app
{

class Prefs;

/**
 * What a filter bar lists beside its choices, kept current as `torrents`
 * changes: how many torrents each show mode shows, and each tracker site
 * with how many torrents use it. It recounts after each `TorrentList` update
 * that inserts or removes rows or changes a field the counts read.
 *
 * It also settles the tracker filter (`filter_trackers`), clearing it once its
 * site is known to be gone: other sites are listed without it, or every listed
 * torrent's info has arrived. Until then, e.g. at startup or while reconnecting,
 * a site that isn't listed may only mean the torrents haven't loaded yet.
 */
class FilterCounts
{
public:
    struct Site {
        tr::shared_string sitename;
        int count = 0; // how many torrents have a tracker on this site

        // the sitename as a menu shows it, with its first letter capitalized
        [[nodiscard]] std::string display_name() const;

        [[nodiscard]] bool operator==(Site const&) const noexcept = default;
    };

    FilterCounts(TorrentList& torrents, Prefs& prefs);
    ~FilterCounts() = default;
    FilterCounts(FilterCounts&&) = delete;
    FilterCounts(FilterCounts const&) = delete;
    FilterCounts& operator=(FilterCounts&&) = delete;
    FilterCounts& operator=(FilterCounts const&) = delete;

    // indexed by `ShowMode`; `ShowAll` counts every torrent, as a tracker menu's "All" row does
    [[nodiscard]] std::array<int, ShowModeCount> const& mode_counts() const noexcept
    {
        return mode_counts_;
    }

    // sorted by sitename
    [[nodiscard]] std::vector<Site> const& sites() const noexcept
    {
        return sites_;
    }

    // the row in `sites()` of `sitename`; nullopt if it isn't listed
    [[nodiscard]] std::optional<size_t> site_row(std::string_view sitename) const;

    // the row in `sites()` of the tracker filter's site; nullopt when no site is filtered, or it isn't listed
    [[nodiscard]] std::optional<size_t> selected_site() const;

    // Sets the tracker filter to the site in `row` of `sites()`; nullopt, or a row past the end, clears it.
    // A call from a slot of this object's signals is ignored: it is a view echoing the update, not a choice.
    void select_site(std::optional<size_t> row);

    // `mode_counts()` changed
    sigslot::signal<> mode_counts_changed;

    // Fired row by row as `sites()` changes, so that a view can mirror it.
    // Each names a row of `sites()` as it is when the signal fires.
    sigslot::signal<size_t /*row*/> site_inserted;
    sigslot::signal<size_t /*row*/> site_changed; // its count
    sigslot::signal<size_t /*row*/> site_removed;

    // `selected_site()` may have changed: the sites' rows moved, or the tracker filter changed
    sigslot::signal<> selected_site_changed;

private:
    void on_torrents_changed(TorrentList::Changes const& changes);
    void refresh(bool modes, bool sites);
    [[nodiscard]] bool merge_sites();

    // Clears a tracker filter whose site is gone, which fires `selected_site_changed`
    // through the pref observer, or else fires it if the sites' rows `moved`.
    void settle_selected_site(bool moved);

    // whether the tracker filter names a site that the listed torrents are known not to use
    [[nodiscard]] bool filter_site_gone() const;

    TorrentList const& torrents_;
    Prefs& prefs_;
    std::array<int, ShowModeCount> mode_counts_ = {};
    std::vector<Site> sites_;
    bool notifying_ = false; // firing signals, so a `select_site()` is an echo
    std::array<sigslot::scoped_connection, 3U> connections_;
};

} // namespace tr::app
