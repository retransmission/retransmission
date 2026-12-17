// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstddef> // ptrdiff_t, size_t
#include <iterator> // std::empty(), std::size()
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "libtransmission/announce-list.h"
#include "libtransmission/digest.h" // tr_sha1_digest_t
#include "libtransmission/quark.h"
#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-details.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/tracker-edits.h"

namespace tr::app
{
namespace
{

// A `MainStats`-only row carries `hash_string` before `MainAll` brings `name` and trackers.
[[nodiscard]] bool has_trackers_loaded(Torrent const& torrent) noexcept
{
    return torrent.has_name() || !std::empty(torrent.tracker_list().sv()) || !std::empty(torrent.tracker_stats());
}

// `torrent`'s trackers as the session last reported them; nullopt if they can't be edited
[[nodiscard]] std::optional<tr_announce_list> reported_list(Torrent const& torrent)
{
    if (!has_trackers_loaded(torrent)) {
        return {};
    }

    // a torrent with no trackers has an empty list, which the session reports or not
    auto const text = torrent.tracker_list().sv();
    if (std::empty(text) && !std::empty(torrent.tracker_stats())) {
        return {};
    }

    // a set would replace the whole list, so one this client can't read can't be edited
    auto list = tr_announce_list{};
    if (!list.parse(text)) {
        return {};
    }

    return list;
}

// gathers torrents that end up with the same list into one set, in the order each list first appears
class SetBuilder
{
public:
    void add(tr_torrent_id_t const id, std::string tracker_list)
    {
        auto const [iter, added] = index_.try_emplace(tracker_list, std::size(sets_));
        if (added) {
            sets_.push_back({ .ids = { id }, .tracker_list = std::move(tracker_list) });
        } else {
            sets_[iter->second].ids.push_back(id);
        }
    }

    [[nodiscard]] std::vector<TrackerListSet> take() && noexcept
    {
        return std::move(sets_);
    }

private:
    std::vector<TrackerListSet> sets_;
    std::unordered_map<std::string, size_t> index_;
};

// `TrackerRows::rows()`'s order
[[nodiscard]] bool row_less(TrackerRow const& lhs, TrackerRow const& rhs)
{
    auto const key = [](TrackerRow const& row) {
        auto const& tracker = row.tracker;
        return std::tuple{ row.torrent_id, tracker.tier, tracker.is_backup, tracker.announce.sv() };
    };
    return key(lhs) < key(rhs);
}

} // namespace

bool can_edit_trackers(Torrent const& torrent)
{
    return reported_list(torrent).has_value();
}

TrackerEdit plan_tracker_add(std::span<Torrent const* const> const torrents, std::string_view const text)
{
    auto added = tr_announce_list{};
    if (auto error = tr_announce_list::ParseError{}; !added.parse(text, &error)) {
        return { .sets = {}, .error = std::move(error) };
    }

    auto sets = SetBuilder{};
    for (auto const* const torrent : torrents) {
        auto list = reported_list(*torrent);
        if (!list) {
            continue;
        }

        // one tier per URL, so each is announced to; `add()` skips a URL the torrent has
        auto changed = false;
        for (auto const& tracker : added) {
            changed = list->add(tracker.announce.sv()) || changed;
        }

        if (changed) {
            sets.add(torrent->id(), list->to_string());
        }
    }

    return { .sets = std::move(sets).take(), .error = {} };
}

TrackerEdit plan_tracker_replace(Torrent const& torrent, std::string_view const text)
{
    auto wanted = tr_announce_list{};
    if (auto error = tr_announce_list::ParseError{}; !wanted.parse(text, &error)) {
        return { .sets = {}, .error = std::move(error) };
    }

    auto const list = reported_list(torrent);
    if (!list) {
        return {};
    }

    if (auto after = wanted.to_string(); after != list->to_string()) {
        return { .sets = { { .ids = { torrent.id() }, .tracker_list = std::move(after) } }, .error = {} };
    }

    return {};
}

std::vector<TrackerListSet> plan_tracker_remove(TorrentList const& list, std::span<TrackerRef const> const trackers)
{
    // each torrent's announce URLs to remove, in the order the torrents first appear
    auto by_torrent = std::vector<std::pair<tr_torrent_id_t, std::vector<std::string_view>>>{};
    for (auto const& [torrent_id, announce] : trackers) {
        auto const iter = std::ranges::find(by_torrent, torrent_id, [](auto const& entry) { return entry.first; });
        auto& announces = iter != std::end(by_torrent) ?
            iter->second :
            by_torrent.emplace_back(torrent_id, std::vector<std::string_view>{}).second;
        announces.push_back(announce);
    }

    auto sets = SetBuilder{};
    for (auto const& [torrent_id, announces] : by_torrent) {
        auto const* const torrent = list.find(torrent_id);
        if (torrent == nullptr) {
            continue;
        }

        auto trackers_left = reported_list(*torrent);
        if (!trackers_left) {
            continue;
        }

        auto removed = false;
        for (auto const announce : announces) {
            removed = trackers_left->remove(announce) || removed;
        }

        if (removed) {
            sets.add(torrent_id, trackers_left->to_string());
        }
    }

    return std::move(sets).take();
}

TrackerActions tracker_actions(
    std::span<Torrent const* const> const shown,
    std::span<TrackerRef const> const selected,
    bool const pending)
{
    if (pending) {
        return {};
    }

    auto const find_shown = [shown](tr_torrent_id_t const id) -> Torrent const* {
        auto const iter = std::ranges::find(shown, id, &Torrent::id);
        return iter != std::end(shown) ? *iter : nullptr;
    };
    auto const editable = [](Torrent const* const torrent) {
        return torrent != nullptr && can_edit_trackers(*torrent);
    };

    auto actions = TrackerActions{};
    actions.add = std::ranges::any_of(shown, editable);
    actions.remove = std::ranges::any_of(selected, [&](TrackerRef const& ref) { return editable(find_shown(ref.torrent_id)); });

    if (std::size(shown) == 1U && editable(shown.front())) {
        actions.edit = shown.front();
    }

    return actions;
}

TrackerEditor::TrackerEditor(Session& session)
    : session_{ session }
    , set_done_connection_{ session.torrent_set_done.connect_scoped(&TrackerEditor::on_set_done, this) }
    , stopped_connection_{ session.stopped.connect_scoped([this] {
        if (!std::empty(pending_)) {
            pending_.clear();
            error_.reset();

            // the last use of `this`: a slot may destroy it
            done(std::nullopt);
        }
    }) }
{
}

bool TrackerEditor::send(std::span<TrackerListSet const> const sets)
{
    auto sent = false;

    for (auto const& [ids, tracker_list] : sets) {
        // 0 names no set: one of no torrents sends nothing
        if (auto const tag = session_.set_torrents(ids, TR_KEY_tracker_list, tracker_list); tag != Session::Tag{}) {
            pending_.push_back(tag);
            sent = true;
        }
    }

    return sent;
}

void TrackerEditor::on_set_done(Session::Tag const tag, Session::SetResult const& result)
{
    auto const iter = std::ranges::find(pending_, tag);
    if (iter == std::end(pending_)) {
        return;
    }

    pending_.erase(iter);
    if (!error_ && result.error) {
        error_ = result.error;
    }

    if (std::empty(pending_)) {
        // the last use of `this`: a slot may destroy it
        done(std::exchange(error_, {}));
    }
}

TrackerTextForm::TrackerTextForm(Session& session, Mode const mode, std::span<Torrent const* const> const torrents)
    : session_{ session }
    , mode_{ mode }
    , editor_{ session }
{
    hashes_.reserve(std::size(torrents));
    for (auto const* const torrent : torrents) {
        hashes_.push_back(torrent->hash());
    }
}

std::variant<TrackerTextForm::Submitted, tr_announce_list::ParseError> TrackerTextForm::submit(std::string_view const text)
{
    auto const& list = session_.torrents();
    auto torrents = std::vector<Torrent const*>{};
    for (auto const& hash : hashes_) {
        if (hash == tr_sha1_digest_t{}) {
            continue;
        }

        auto const* const torrent = list.find(hash);
        if (torrent == nullptr) {
            continue;
        }

        // `plan_tracker_*` or `continue` would silently skip this torrent (or report `NothingNew`/`Unchanged`) instead of waiting.
        if (!has_trackers_loaded(*torrent)) {
            return Submitted::NotListed;
        }

        torrents.push_back(torrent);
    }

    if (std::empty(torrents)) {
        return Submitted::NotListed;
    }

    auto edit = mode_ == Mode::Add ? plan_tracker_add(torrents, text) : plan_tracker_replace(*torrents.front(), text);
    if (edit.error) {
        return std::move(*edit.error);
    }

    if (editor_.send(edit.sets)) {
        return Submitted::Sent;
    }

    return mode_ == Mode::Add ? Submitted::NothingNew : Submitted::Unchanged;
}

TrackerRows::TrackerRows(Session& session, TorrentDetails const& details, Prefs const& prefs)
    : session_{ session }
    , details_{ details }
    , prefs_{ prefs }
    , editor_{ session }
    , prefs_connection_{ prefs.observe_changes([this](tr_quark const key) {
        if (key == TR_KEY_show_backup_trackers) {
            refresh();
        }
    }) }
{
}

void TrackerRows::refresh()
{
    auto const show_backups = prefs_.get<bool>(TR_KEY_show_backup_trackers);
    auto fresh = std::vector<TrackerRow>{};
    for (auto const* const torrent : details_.torrents()) {
        for (auto const& tracker : torrent->tracker_stats()) {
            if (show_backups || !tracker.is_backup) {
                fresh.push_back({ .torrent_id = torrent->id(), .tracker = tracker });
            }
        }
    }
    std::ranges::sort(fresh, row_less);

    // both are sorted, so one pass pairs them up
    auto row = size_t{};
    for (auto iter = std::begin(fresh); row < std::size(rows_) || iter != std::end(fresh);) {
        auto const pos = std::begin(rows_) + static_cast<std::ptrdiff_t>(row);
        if (iter == std::end(fresh) || (row < std::size(rows_) && row_less(rows_[row], *iter))) {
            row_removing(row);
            rows_.erase(pos);
            row_removed(row);
        } else if (row == std::size(rows_) || row_less(*iter, rows_[row])) {
            row_inserting(row);
            rows_.insert(pos, std::move(*iter++));
            row_inserted(row++);
        } else {
            rows_[row] = std::move(*iter++);
            row_changed(row++);
        }
    }
}

TrackerActions TrackerRows::actions(std::span<size_t const> const selected) const
{
    return tracker_actions(details_.torrents(), refs(selected), editor_.pending());
}

bool TrackerRows::remove(std::span<size_t const> const selected)
{
    return actions(selected).remove && editor_.send(plan_tracker_remove(session_.torrents(), refs(selected)));
}

std::vector<TrackerRef> TrackerRows::refs(std::span<size_t const> const selected) const
{
    auto refs = std::vector<TrackerRef>{};
    refs.reserve(std::size(selected));
    for (auto const row : selected) {
        if (row < std::size(rows_)) {
            auto const& [torrent_id, tracker] = rows_[row];
            refs.push_back({ .torrent_id = torrent_id, .announce = std::string{ tracker.announce.sv() } });
        }
    }
    return refs;
}

} // namespace tr::app
