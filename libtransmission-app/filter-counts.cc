// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/filter-counts.h"

#include <algorithm> // std::ranges::all_of(), std::ranges::find(), std::ranges::lower_bound(), std::ranges::sort()
#include <array>
#include <cstddef> // size_t
#include <iterator> // std::distance()
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility> // std::cmp_greater_equal(), std::cmp_less(), std::exchange()
#include <vector>

#include "libtransmission/quark.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/string-utils.h" // tr_strupper(), tr_strv_is_empty_or_blank()
#include "libtransmission/timer.h"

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

[[nodiscard]] std::array<int, ShowModeCount> count_per_mode(TorrentList const& torrents) noexcept
{
    auto counts = std::array<int, ShowModeCount>{};

    for (auto const& tor : torrents.torrents()) {
        for (auto mode = 0U; mode < ShowModeCount; ++mode) {
            if (should_show_torrent(tor, static_cast<ShowMode>(mode))) {
                ++counts[mode];
            }
        }
    }

    return counts;
}

struct SharedStringPoolHash {
    [[nodiscard]] size_t operator()(tr::shared_string const& str) const noexcept
    {
        return static_cast<size_t>(str.pool_hash());
    }
};

[[nodiscard]] std::vector<FilterCounts::Site> count_per_sitename(TorrentList const& torrents)
{
    auto counts = std::unordered_map<tr::shared_string, int, SharedStringPoolHash>{};

    for (auto const& tor : torrents.torrents()) {
        for (auto const& sitename : tor.sitenames()) {
            ++counts[sitename];
        }
    }

    auto sites = std::vector<FilterCounts::Site>{};
    sites.reserve(std::size(counts));
    for (auto const& [sitename, count] : counts) {
        sites.push_back({ .sitename = sitename, .count = count });
    }
    std::ranges::sort(sites, {}, &FilterCounts::Site::sitename);
    return sites;
}

} // namespace

FilterCounts::FilterCounts(TorrentList& torrents, Prefs& prefs, tr::TimerMaker& timer_maker)
    : torrents_{ torrents }
    , prefs_{ prefs }
    , text_timer_{ timer_maker.create([this] { apply_text(); }) }
    , connections_{
        torrents.changed.connect_scoped(&FilterCounts::on_torrents_changed, this),
        prefs.observe_changes([this](tr_quark const key) { on_pref_changed(key); }),
    }
{
    refresh(true, true);
}

void FilterCounts::on_pref_changed(tr_quark const key)
{
    auto const was_notifying = std::exchange(notifying_, true);

    switch (key) {
    case TR_KEY_show_mode:
        selected_mode_changed();
        break;

    case TR_KEY_filter_trackers:
        settle_selected_site(true);
        break;

    default:
        break;
    }

    notifying_ = was_notifying;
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

int FilterCounts::selected_mode_row() const
{
    auto const iter = std::ranges::find(ModeRows, std::optional{ prefs_.get<ShowMode>(TR_KEY_show_mode) });
    return iter != std::end(ModeRows) ? static_cast<int>(std::distance(std::begin(ModeRows), iter)) : AllRow;
}

void FilterCounts::select_mode_row(int const row)
{
    if (notifying_ || row < 0 || std::cmp_greater_equal(row, std::size(ModeRows))) {
        return;
    }

    if (auto const mode = ModeRows[static_cast<size_t>(row)]) {
        prefs_.set(TR_KEY_show_mode, *mode);
    }
}

int FilterCounts::selected_tracker_row() const
{
    auto const site = site_row(prefs_.get<std::string, TR_KEY_filter_trackers>());
    return site ? tracker_row(*site) : AllRow;
}

void FilterCounts::select_tracker_row(int const row)
{
    if (notifying_) {
        return;
    }

    auto sitename = std::string{};
    if (row >= FirstSiteRow && std::cmp_less(row - FirstSiteRow, std::size(sites_))) {
        sitename = sites_[static_cast<size_t>(row - FirstSiteRow)].sitename.sv();
    }

    prefs_.set(TR_KEY_filter_trackers, sitename);
}

std::string FilterCounts::text() const
{
    return pending_text_.value_or(prefs_.get<std::string>(TR_KEY_filter_text));
}

void FilterCounts::set_text(std::string_view const text)
{
    if (text == this->text()) {
        return;
    }

    auto const burst_started = !pending_text_;
    pending_text_ = text;

    if (tr_strv_is_empty_or_blank(text)) {
        text_timer_->stop();
        apply_text();
    } else if (burst_started) {
        text_timer_->start_single_shot(TextDelay);
    }
}

void FilterCounts::apply_text()
{
    if (auto const text = std::exchange(pending_text_, std::nullopt)) {
        prefs_.set(TR_KEY_filter_text, *text);
    }
}

void FilterCounts::clear_filters()
{
    prefs_.set(TR_KEY_show_mode, ShowMode::ShowAll);
    prefs_.set(TR_KEY_filter_trackers, std::string{});

    if (!std::empty(text())) {
        set_text({}); // blank, so the text filter takes it at once
        text_changed();
    }
}

void FilterCounts::on_torrents_changed(TorrentList::Changes const& changes)
{
    auto const rows_moved = changes.cleared || !std::empty(changes.inserted) || !std::empty(changes.removed);
    auto const& fields = changes.changed_fields;
    refresh(rows_moved || (fields & show_mode_fields()).any(), rows_moved || (fields & SiteFields).any());
}

void FilterCounts::refresh(bool const modes, bool const sites)
{
    auto const was_notifying = std::exchange(notifying_, true);

    if (modes) {
        if (auto const counts = count_per_mode(torrents_); counts != mode_counts_) {
            mode_counts_ = counts;
            mode_counts_changed();
        }
    }

    // even if no site moved: the list may only now have finished loading without the filter's site
    settle_selected_site(sites && merge_sites());

    notifying_ = was_notifying;
}

bool FilterCounts::merge_sites()
{
    auto fresh = count_per_sitename(torrents_);
    auto moved = false;
    auto row = size_t{};

    // both are sorted by sitename, so one pass pairs them up
    for (auto iter = std::begin(fresh); row < std::size(sites_) || iter != std::end(fresh);) {
        if (iter == std::end(fresh) || (row < std::size(sites_) && sites_[row].sitename < iter->sitename)) {
            sites_.erase(std::begin(sites_) + static_cast<std::ptrdiff_t>(row));
            site_removed(row);
            moved = true;
        } else if (row == std::size(sites_) || iter->sitename < sites_[row].sitename) {
            sites_.insert(std::begin(sites_) + static_cast<std::ptrdiff_t>(row), std::move(*iter));
            site_inserted(row);
            moved = true;
            ++row;
            ++iter;
        } else {
            if (auto& site = sites_[row]; site.count != iter->count) {
                site.count = iter->count;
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
    if (auto const sitename = prefs_.get<std::string, TR_KEY_filter_trackers>(); std::empty(sitename) || site_row(sitename)) {
        return false;
    }

    // a torrent the session hasn't listed yet, or one without its info, may use the site
    return torrents_.is_loaded() && !torrents_.empty() && std::ranges::all_of(torrents_.torrents(), &Torrent::has_name);
}

} // namespace tr::app
