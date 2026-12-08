// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/filter-counts.h"

#include <algorithm> // std::ranges::all_of(), std::ranges::lower_bound()
#include <cstddef> // size_t
#include <iterator> // std::distance()
#include <optional>
#include <string>
#include <string_view>
#include <utility> // std::exchange()

#include "libtransmission/quark.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/string-utils.h" // tr_strupper()

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-filter.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

namespace
{

// what a site recount reads: the trackers, and the name, which arrives with them
auto constexpr SiteFields = Torrent::fields<TR_KEY_name, TR_KEY_trackers>();

} // namespace

FilterCounts::FilterCounts(TorrentList& torrents, Prefs& prefs)
    : torrents_{ torrents }
    , prefs_{ prefs }
    , connections_{
        // `TorrentList::clear()` sends no `changed` to recount on, but an empty list costs nothing to count
        torrents.rows_removed.connect_scoped([this](size_t /*row*/, size_t /*count*/) {
            if (torrents_.empty()) {
                refresh(true, true);
            }
        }),
        torrents.changed.connect_scoped(&FilterCounts::on_torrents_changed, this),
        prefs.observe_changes([this](tr_quark const key) {
            if (key == TR_KEY_filter_trackers) {
                auto const was_notifying = std::exchange(notifying_, true);
                settle_selected_site(true);
                notifying_ = was_notifying;
            }
        }),
    }
{
    refresh(true, true);
}

std::string FilterCounts::Site::display_name() const
{
    auto const name = sitename.sv();
    return std::empty(name) ? std::string{} : tr_strupper(name.substr(0, 1)) + std::string{ name.substr(1) };
}

std::optional<size_t> FilterCounts::site_row(std::string_view const sitename) const
{
    auto const iter = std::ranges::lower_bound(sites_, sitename, {}, [](Site const& site) { return site.sitename.sv(); });
    if (iter == std::end(sites_) || iter->sitename != sitename) {
        return {};
    }

    return static_cast<size_t>(std::distance(std::begin(sites_), iter));
}

std::optional<size_t> FilterCounts::selected_site() const
{
    auto const sitename = prefs_.get<std::string, TR_KEY_filter_trackers>();
    if (std::empty(sitename)) {
        return {};
    }

    return site_row(sitename);
}

void FilterCounts::select_site(std::optional<size_t> const row)
{
    if (notifying_) {
        return;
    }

    auto sitename = std::string{};
    if (row && *row < std::size(sites_)) {
        sitename = sites_[*row].sitename.sv();
    }

    prefs_.set(TR_KEY_filter_trackers, sitename);
}

void FilterCounts::on_torrents_changed(TorrentList::Changes const& changes)
{
    auto const rows_moved = !std::empty(changes.inserted) || !std::empty(changes.removed);
    auto const& fields = changes.changed_fields;
    refresh(rows_moved || (fields & show_mode_fields()).any(), rows_moved || (fields & SiteFields).any());
}

void FilterCounts::refresh(bool const modes, bool const sites)
{
    auto const was_notifying = std::exchange(notifying_, true);

    if (modes) {
        if (auto const counts = count_torrents_per_mode(torrents_); counts != mode_counts_) {
            mode_counts_ = counts;
            mode_counts_changed();
        }
    }

    if (sites) {
        settle_selected_site(merge_sites());
    }

    notifying_ = was_notifying;
}

bool FilterCounts::merge_sites()
{
    auto const counts = count_torrents_per_sitename(torrents_);
    auto moved = false;
    auto row = size_t{};

    // both are sorted by sitename, so one pass pairs them up
    for (auto iter = std::begin(counts); row < std::size(sites_) || iter != std::end(counts);) {
        if (iter == std::end(counts) || (row < std::size(sites_) && sites_[row].sitename < iter->first)) {
            sites_.erase(std::begin(sites_) + static_cast<std::ptrdiff_t>(row));
            site_removed(row);
            moved = true;
        } else if (row == std::size(sites_) || iter->first < sites_[row].sitename) {
            sites_.emplace(std::begin(sites_) + static_cast<std::ptrdiff_t>(row), iter->first, iter->second);
            site_inserted(row);
            moved = true;
            ++row;
            ++iter;
        } else {
            if (auto& site = sites_[row]; site.count != iter->second) {
                site.count = iter->second;
                site_changed(row);
            }
            ++row;
            ++iter;
        }
    }

    return moved;
}

void FilterCounts::settle_selected_site(bool const moved)
{
    if (filter_site_gone()) {
        prefs_.set(TR_KEY_filter_trackers, std::string{}); // calls back into here
        return;
    }

    if (moved) {
        selected_site_changed();
    }
}

bool FilterCounts::filter_site_gone() const
{
    if (std::empty(prefs_.get<std::string, TR_KEY_filter_trackers>()) || selected_site()) {
        return false;
    }

    // Other sites show the trackers have loaded. Without them, an empty list may not have
    // loaded yet, and a torrent without its info has no trackers yet.
    return !std::empty(sites_) || (!torrents_.empty() && std::ranges::all_of(torrents_.torrents(), &Torrent::has_name));
}

} // namespace tr::app
