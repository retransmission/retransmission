// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-details.h"

#include <algorithm>
#include <iterator> // std::back_inserter()
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h> // fmt::join()

#include "libtransmission/quark.h"
#include "libtransmission/serializer.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/timer.h"
#include "libtransmission/types.h" // tr_torrent_id_t
#include "libtransmission/variant.h"

#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-info.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/uniform-value.h"

namespace tr::app
{
namespace
{

// a speed limit in kB/s, as its field edits it; one past what an `int` holds saturates
[[nodiscard]] constexpr int field_kbyps(Torrent::Speed const speed) noexcept
{
    constexpr auto Max = double{ std::numeric_limits<int>::max() };
    return static_cast<int>(std::min(speed.count(Torrent::Speed::Units::KByps), Max));
}

[[nodiscard]] DetailsParts parts_showing(TorrentFieldSet const& fields) noexcept
{
    auto const shows = [&fields](TorrentFieldSet const& part_fields) {
        return (fields & part_fields).any();
    };

    auto parts = DetailsParts{};
    if (shows(Torrent::fields<TR_KEY_name>())) {
        parts |= { DetailsPart::Title };
    }
    if (shows(Torrent::fields<TR_KEY_labels>())) {
        parts |= { DetailsPart::Labels };
    }
    if (shows(TorrentInfo::Fields)) {
        parts |= { DetailsPart::Info };
    }
    if (shows(TorrentOptions::Fields)) {
        parts |= { DetailsPart::Options };
    }
    if (shows(Torrent::fields<TR_KEY_known_peers, TR_KEY_peers, TR_KEY_webseeds_ex>())) {
        parts |= { DetailsPart::Peers };
    }
    if (shows(Torrent::fields<TR_KEY_tracker_list, TR_KEY_tracker_stats>())) {
        parts |= { DetailsPart::Trackers };
    }
    if (shows(Torrent::fields<TR_KEY_files>())) {
        parts |= { DetailsPart::Files };
    }
    return parts;
}

} // namespace

std::string LabelsField::text() const
{
    if (!labels_) {
        return {};
    }

    return fmt::format("{}", fmt::join(labels_->labels, ", "));
}

std::optional<std::vector<std::string>> LabelsField::commit(std::string_view const text)
{
    if (!has_typed(text)) {
        return {};
    }

    labels_ = TorrentLabels{ .labels = parse(text) };
    return labels_->labels;
}

bool LabelsField::has_typed(std::string_view const text) const
{
    return editable() && parse(text) != parse(this->text());
}

std::vector<std::string> LabelsField::parse(std::string_view text)
{
    auto parsed = std::vector<std::string>{};
    auto token = std::string_view{};
    while (tr_strv_sep(&text, &token, ',')) {
        if (auto const label = tr_strv_strip(token); !std::empty(label)) {
            parsed.emplace_back(label);
        }
    }
    return parsed;
}

TorrentDetails::TorrentDetails(Session& session, tr::TimerMaker& timer_maker)
    : session_{ session }
    , timer_{ timer_maker.create([this] { poll(); }) }
    , torrents_connection_{ session.torrents().changed.connect_scoped(&TorrentDetails::on_torrents_changed, this) }
    , set_done_connection_{ session.torrent_set_done.connect_scoped(
          [this](Session::Tag const tag, Session::SetResult const& /*result*/) { on_set_done(tag); }) }
    , reconnected_connection_{ session.reconnected.connect_scoped([this] { fetch_details(ids_); }) }
    , stopped_connection_{ session.stopped.connect_scoped([this] { std::ignore = set_ids({}); }) }
    , renumbered_connection_{ session.renumbered.connect_scoped([this] { std::ignore = set_ids({}); }) }
{
    timer_->start_repeating(PollInterval);
}

TorrentDetails::~TorrentDetails()
{
    session_.torrents().release_known_peers(ids_);
}

bool TorrentDetails::set_ids(Ids ids, std::optional<std::string_view> const typed_labels)
{
    TorrentList::normalize(ids);
    if (ids == ids_) {
        return false;
    }

    if (typed_labels) {
        set_labels(*typed_labels);
    }

    // there can be thousands of known peers, and nothing else shows them
    auto hidden = Ids{};
    std::ranges::set_difference(ids_, ids, std::back_inserter(hidden));
    session_.torrents().release_known_peers(hidden);

    ids_ = std::move(ids);
    pending_.clear(); // they edit other torrents
    fetch_details(ids_);
    sync_files();
    ids_changed();
    return true;
}

bool TorrentDetails::is_shown(tr_torrent_id_t const id) const noexcept
{
    return std::ranges::binary_search(ids_, id);
}

std::vector<Torrent const*> TorrentDetails::torrents() const
{
    return session_.torrents().find(ids_);
}

Torrent const* TorrentDetails::single_torrent() const noexcept
{
    return std::size(ids_) == 1U ? session_.torrents().find(ids_.front()) : nullptr;
}

std::optional<TorrentOptions> TorrentDetails::options() const
{
    // a pending set's re-fetch would show the edit; until then, the list has the old values
    if (edits_pending(DetailsPart::Options)) {
        return {};
    }

    auto const torrents = this->torrents();
    if (std::empty(torrents)) {
        return {};
    }

    auto const& first = *torrents.front();
    auto const mixed = [&torrents](auto const getter) {
        return !uniform_value(torrents, getter);
    };

    return TorrentOptions{
        .honors_session_limits = uniform_value(torrents, &Torrent::honors_session_limits),
        .download_limited = uniform_value(torrents, &Torrent::download_limited),
        .upload_limited = uniform_value(torrents, &Torrent::upload_limited),
        .bandwidth_priority = uniform_value(torrents, &Torrent::bandwidth_priority),
        .seed_ratio_mode = uniform_value(torrents, &Torrent::seed_ratio_mode),
        .seed_idle_mode = uniform_value(torrents, &Torrent::seed_idle_mode),
        .download_limit = { .value = field_kbyps(first.download_limit()), .mixed = mixed(&Torrent::download_limit) },
        .upload_limit = { .value = field_kbyps(first.upload_limit()), .mixed = mixed(&Torrent::upload_limit) },
        .seed_ratio_limit = { .value = first.seed_ratio_limit(), .mixed = mixed(&Torrent::seed_ratio_limit) },
        .seed_idle_limit = { .value = first.seed_idle_limit(), .mixed = mixed(&Torrent::seed_idle_limit) },
        .peer_limit = { .value = first.peer_limit(), .mixed = mixed(&Torrent::peer_limit) },
    };
}

std::optional<TorrentLabels> TorrentDetails::labels() const
{
    auto const torrents = this->torrents();
    if (std::empty(torrents)) {
        return {};
    }

    auto result = TorrentLabels{};
    if (auto const shared = uniform_value(torrents, &Torrent::labels)) {
        result.labels.reserve(std::size(*shared));
        for (auto const& label : *shared) {
            result.labels.emplace_back(label.sv());
        }
    } else {
        result.mixed = true;
    }
    return result;
}

void TorrentDetails::set_labels(std::string_view const text)
{
    auto ids = listed_ids();
    if (std::empty(ids)) {
        return;
    }

    if (auto const labels = labels_field_.commit(text)) {
        auto params = tr_variant::Map{ 2U };
        params.insert_or_assign(TR_KEY_labels, tr::serializer::to_variant(*labels));
        set_torrents(std::move(ids), std::move(params), DetailsPart::Labels);
    }
}

void TorrentDetails::set_torrents(tr_variant::Map params, DetailsPart const part, tr_variant::Map then)
{
    set_torrents(listed_ids(), std::move(params), part, std::move(then));
}

void TorrentDetails::set_torrents(Ids ids, tr_variant::Map params, DetailsPart const part, tr_variant::Map then)
{
    // 0 means nothing was sent, and never fires
    if (auto const tag = session_.set_torrents(
            std::move(ids),
            std::move(params),
            poll_keys(part),
            Session::RefusalReport::Session,
            std::move(then));
        tag != Session::Tag{}) {
        pending_.push_back({ .tag = tag, .part = part });
    }
}

bool TorrentDetails::show_labels(std::string_view const text)
{
    auto labels = this->labels();
    if (labels && (labels_field_.holds(*labels) || labels_field_.has_typed(text) || edits_pending(DetailsPart::Labels))) {
        return false;
    }

    labels_field_.show(std::move(labels));
    return true;
}

TorrentDetails::Ids TorrentDetails::listed_ids() const
{
    auto ids = Ids{};
    ids.reserve(std::size(ids_));
    auto const& list = session_.torrents();
    for (auto const id : ids_) {
        if (list.find(id) != nullptr) {
            ids.push_back(id);
        }
    }
    return ids;
}

TorrentKeySet TorrentDetails::poll_keys(DetailsPart const part) const noexcept
{
    switch (part) {
    case DetailsPart::Info:
        return TorrentKeySet::DetailPollFiles;
    case DetailsPart::Files: // it shows only a single torrent's
        return std::size(ids_) == 1U ? TorrentKeySet::DetailPollFiles : TorrentKeySet::DetailPoll;
    case DetailsPart::Peers:
        return show_not_connected_peers_ ? TorrentKeySet::DetailPollKnownPeers : TorrentKeySet::DetailPollPeers;
    case DetailsPart::Trackers:
        return TorrentKeySet::DetailPollTrackers;
    default:
        return TorrentKeySet::DetailPoll;
    }
}

void TorrentDetails::show_part(DetailsPart const part)
{
    auto const old_part = std::exchange(shown_part_, part);
    if (old_part == part) {
        return;
    }

    // until now, the polls skipped what only this part shows
    if (auto const keys = poll_keys(part); keys != poll_keys(old_part) && keys != TorrentKeySet::DetailPoll) {
        session_.refresh_torrents(ids_, keys);
    }
    sync_files();
    redraw_times();
}

void TorrentDetails::show_not_connected_peers(bool const show)
{
    if (std::exchange(show_not_connected_peers_, show) == show) {
        return;
    }

    if (!show) {
        // no poll asks for them now, so they would grow old
        session_.torrents().release_known_peers(ids_);
    } else if (shown_part_ == DetailsPart::Peers) {
        session_.refresh_torrents(ids_, poll_keys(shown_part_));
    }

    notify(DetailsParts{ DetailsPart::Peers });
}

void TorrentDetails::fetch_details(Ids ids)
{
    auto const known_peers = shown_part_ == DetailsPart::Peers && show_not_connected_peers_ ? ids : Ids{};
    session_.refresh_torrents(std::move(ids), TorrentKeySet::DetailAll);
    // `DetailAll` has none
    session_.refresh_torrents(known_peers, TorrentKeySet::DetailPollKnownPeers);
}

void TorrentDetails::poll()
{
    session_.refresh_torrents(ids_, poll_keys(shown_part_));
    redraw_times();
}

void TorrentDetails::redraw_times()
{
    auto const shows_times = shown_part_ == DetailsPart::Info || shown_part_ == DetailsPart::Trackers ||
        (shown_part_ == DetailsPart::Peers && show_not_connected_peers_);
    if (!std::empty(ids_) && shows_times) {
        notify(DetailsParts{ shown_part_ });
    }
}

void TorrentDetails::on_set_done(Session::Tag const tag)
{
    auto const done = std::ranges::find(pending_, tag, &Edit::tag);
    if (done == std::end(pending_)) {
        return;
    }

    // The list now holds the set's result or, after a failure, the old values; either way
    // the part's editable widgets may differ from it, so redraw them even when no field changed.
    auto const part = done->part;
    pending_.erase(done);
    if (!edits_pending(part)) {
        notify(DetailsParts{ part });
    }
}

void TorrentDetails::on_torrents_changed(TorrentList::Changes const& changes)
{
    if (std::empty(ids_)) {
        return;
    }

    // a removed id never names this torrent again in the same run, so drop it before another run can reuse it
    auto const removed_shown = std::erase_if(ids_, [&changes](tr_torrent_id_t const id) {
                                   return std::ranges::binary_search(changes.removed, id);
                               }) != 0U;

    // no poll re-fetches the `DetailInfo` fields, and an edit changes them,
    // e.g. when a magnet link's metadata arrives
    auto edited = Ids{};
    std::ranges::set_intersection(ids_, changes.edited, std::back_inserter(edited));
    session_.refresh_torrents(std::move(edited), TorrentKeySet::DetailInfo);

    // a shown torrent that joins the list may have come with a list fetch, which carries no detail fields
    auto inserted = Ids{};
    auto const& list = session_.torrents();
    for (auto const row : changes.inserted) {
        if (auto const id = list[row].id(); is_shown(id)) {
            inserted.push_back(id);
        }
    }
    auto const had_inserted = !std::empty(inserted);
    fetch_details(std::move(inserted));

    if (removed_shown) {
        if (std::empty(ids_)) {
            pending_.clear();
        }
        sync_files();
        ids_changed();
        return;
    }

    if (had_inserted) {
        notify(AllDetailsParts);
        return;
    }

    auto fields = TorrentFieldSet{};
    for (auto const& change : changes.changed) {
        if (is_shown(change.id)) {
            fields |= change.fields;
        }
    }

    if (auto const parts = parts_showing(fields); !parts.empty()) {
        notify(parts);
    }
}

void TorrentDetails::sync_files()
{
    if (shown_part_ == DetailsPart::Files) {
        files_.follow();
    }
}

void TorrentDetails::notify(DetailsParts const parts)
{
    if (parts.contains(DetailsPart::Files)) {
        sync_files();
    }

    changed(parts);
}

} // namespace tr::app
