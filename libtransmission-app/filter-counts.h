// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/quark.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/timer.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/torrent-list.h"

namespace tr::app
{

class Prefs;

/**
 * A filter bar's model: its two menus, which set the show mode filter
 * (`show_mode`) and the tracker filter (`filter_trackers`), and its search
 * text, which sets the text filter (`filter_text`). A view mirrors it. It
 * follows the show mode and tracker filters wherever they are set, and is
 * the text filter's only writer.
 *
 * It keeps what the menus list beside their choices current as `torrents`
 * changes: how many torrents each show mode shows, and each tracker site
 * with how many torrents use it. It recounts after each `TorrentList` update
 * that inserts or removes rows or changes a field the counts read.
 *
 * It also settles the tracker filter, clearing it once its site is known to
 * be gone: other sites are listed without it, or every listed torrent's info
 * has arrived. Until then, e.g. at startup or while reconnecting, a site that
 * isn't listed may only mean the torrents haven't loaded yet.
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

    // Each menu lists "All", a separator, then its other choices.
    // the show menu's rows: `ShowModes`, with nullopt for the separator
    static constexpr auto ModeRows = [] {
        auto rows = std::array<std::optional<ShowMode>, ShowModeCount + 1U>{};
        rows[0] = ShowModes[0];
        for (size_t i = 1U; i < ShowModeCount; ++i) {
            rows[i + 1U] = ShowModes[i];
        }
        return rows;
    }();
    // the tracker menu's rows: "All", a separator, then `sites()`
    static constexpr int AllRow = 0;
    static constexpr int FirstSiteRow = 2;

    // how long the search text waits for more typing before the text filter takes it
    static constexpr auto TextDelay = std::chrono::milliseconds{ 500 };

    // `timer_maker` makes the search text's timer here and is not kept.
    FilterCounts(TorrentList& torrents, Prefs& prefs, tr::TimerMaker& timer_maker);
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

    // the tracker menu's row of `sites()[site]`
    [[nodiscard]] static constexpr int tracker_row(size_t const site) noexcept
    {
        return FirstSiteRow + static_cast<int>(site);
    }

    // A call to a `select_*()` from a slot of this object's signals is ignored:
    // it is a view echoing the update, not a choice.

    // the show menu's row of the show mode filter
    [[nodiscard]] int selected_mode_row() const;

    // Sets the show mode filter to the mode in the show menu's `row`.
    // Any other row, e.g. the separator or -1 for none, changes nothing.
    void select_mode_row(int row);

    // the tracker menu's row of the tracker filter's site; "All" when no site is filtered, or it isn't listed yet
    [[nodiscard]] int selected_tracker_row() const;

    // Sets the tracker filter to the site in the tracker menu's `row`.
    // Any other row, e.g. "All" or -1 for none, clears it.
    void select_tracker_row(int row);

    // the search text, which the text filter may not have taken yet
    [[nodiscard]] std::string text() const;

    // Takes the search text as the user types it. The text filter takes it `TextDelay`
    // after the first change of a burst, so that typing doesn't refilter at every key,
    // or at once when it's blank, e.g. when the user clears it.
    void set_text(std::string_view text);

    // Sets every filter to show everything, dropping search text the text filter hasn't taken yet.
    void clear_filters();

    // `mode_counts()` changed
    sigslot::signal<> mode_counts_changed;

    // Fired row by row as `sites()` changes, so that a view can mirror it.
    // Each names a row of `sites()` as it is when the signal fires.
    sigslot::signal<size_t /*row*/> site_inserted;
    sigslot::signal<size_t /*row*/> site_changed; // its count
    sigslot::signal<size_t /*row*/> site_removed;

    // `selected_tracker_row()` may have changed: the sites' rows moved, or the tracker filter changed
    sigslot::signal<> selected_site_changed;

    // the show mode filter changed
    sigslot::signal<> selected_mode_changed;

    // `text()` changed other than by a view's `set_text()`, i.e. by `clear_filters()`
    sigslot::signal<> text_changed;

private:
    void on_pref_changed(tr_quark key);
    void on_torrents_changed(TorrentList::Changes const& changes);
    void refresh(bool modes, bool sites);
    [[nodiscard]] bool merge_sites();

    // Clears a tracker filter whose site is gone, which fires `selected_site_changed`
    // through the pref observer, or else fires it if the sites' rows `moved`.
    void settle_selected_site(bool moved);

    // whether the tracker filter names a site that the listed torrents are known not to use
    [[nodiscard]] bool filter_site_gone() const;

    // the row in `sites()` of the tracker filter's site; nullopt when no site is filtered, or it isn't listed
    [[nodiscard]] std::optional<size_t> selected_site() const;

    // gives the text filter the search text it hasn't taken yet
    void apply_text();

    TorrentList const& torrents_;
    Prefs& prefs_;
    std::array<int, ShowModeCount> mode_counts_ = {};
    std::vector<Site> sites_;
    std::optional<std::string> pending_text_; // the search text, until the text filter takes it
    std::unique_ptr<tr::Timer> const text_timer_;
    bool notifying_ = false; // firing signals, so a `select_*()` is an echo
    std::array<sigslot::scoped_connection, 3U> connections_;
};

} // namespace tr::app
