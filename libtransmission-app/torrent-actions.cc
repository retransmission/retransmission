// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-actions.h"

#include <algorithm>
#include <array>
#include <ctime> // time_t
#include <functional>
#include <iterator> // std::empty(), std::size()
#include <optional>
#include <span>
#include <utility> // std::move
#include <vector>

#include "libtransmission/quark.h"
#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/open-path.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{
namespace
{

// the listed torrents among `selected`, ascending by id, each once
[[nodiscard]] std::vector<Torrent const*> find_selected(
    TorrentList const& torrents,
    std::span<tr_torrent_id_t const> const selected)
{
    auto ids = TorrentList::Ids(selected.begin(), selected.end());
    TorrentList::normalize(ids);
    return torrents.find(ids);
}

// the session verbs that `run_torrent_action()` sends itself
struct SessionVerb {
    TorrentAction action;
    tr_quark method;
    bool all = false; // for every torrent, not the selected ones
};

constexpr auto SessionVerbs = std::array{
    SessionVerb{ .action = TorrentAction::Start, .method = TR_KEY_torrent_start },
    SessionVerb{ .action = TorrentAction::StartNow, .method = TR_KEY_torrent_start_now },
    SessionVerb{ .action = TorrentAction::Pause, .method = TR_KEY_torrent_stop },
    SessionVerb{ .action = TorrentAction::Verify, .method = TR_KEY_torrent_verify },
    SessionVerb{ .action = TorrentAction::Reannounce, .method = TR_KEY_torrent_reannounce },
    SessionVerb{ .action = TorrentAction::QueueMoveTop, .method = TR_KEY_queue_move_top },
    SessionVerb{ .action = TorrentAction::QueueMoveUp, .method = TR_KEY_queue_move_up },
    SessionVerb{ .action = TorrentAction::QueueMoveDown, .method = TR_KEY_queue_move_down },
    SessionVerb{ .action = TorrentAction::QueueMoveBottom, .method = TR_KEY_queue_move_bottom },
    SessionVerb{ .action = TorrentAction::StartAll, .method = TR_KEY_torrent_start, .all = true },
    SessionVerb{ .action = TorrentAction::PauseAll, .method = TR_KEY_torrent_stop, .all = true },
};

[[nodiscard]] TorrentActionsAt actions_for(
    Session const& session,
    std::span<Torrent const* const> const found,
    time_t const now)
{
    auto const& torrents = session.torrents();
    auto const any = !std::empty(found);
    auto const one = std::size(found) == 1U;
    auto const all = torrents.torrents();

    auto actions = TorrentActions{};
    auto const set = [&actions](TorrentAction const action, bool const enabled) {
        if (enabled) {
            actions.insert(action);
        }
    };

    set(TorrentAction::Start, std::ranges::any_of(found, &Torrent::is_paused));
    set(TorrentAction::StartNow,
        std::ranges::any_of(found, [](Torrent const* const tor) { return tor->is_paused() || tor->is_queued(); }));
    set(TorrentAction::Pause, !std::ranges::all_of(found, &Torrent::is_paused));
    set(TorrentAction::Verify, std::ranges::any_of(found, &Torrent::can_verify));
    set(TorrentAction::Reannounce,
        std::ranges::any_of(found, [now](Torrent const* const tor) { return tor->can_manual_announce_at(now); }));
    for (
        auto const action : { TorrentAction::QueueMoveTop,
                              TorrentAction::QueueMoveUp,
                              TorrentAction::QueueMoveDown,
                              TorrentAction::QueueMoveBottom,
                              TorrentAction::Remove,
                              TorrentAction::Delete,
                              TorrentAction::SetLocation,
                              TorrentAction::Properties,
                              TorrentAction::DeselectAll }) {
        set(action, any);
    }

    set(TorrentAction::StartAll, std::ranges::any_of(all, &Torrent::is_paused));
    set(TorrentAction::PauseAll, !std::ranges::all_of(all, &Torrent::is_paused));

    set(TorrentAction::OpenFolder, one && can_open_path(session, *found.front()));
    set(TorrentAction::CopyMagnetLink, one);
    set(TorrentAction::SelectAll, !std::empty(torrents));

    // while Reannounce is off, it turns on when the first selected torrent may announce
    auto next_change = std::optional<time_t>{};
    if (!actions.contains(TorrentAction::Reannounce)) {
        for (auto const* const tor : found) {
            if (auto const at = tor->manual_announce_allowed_at(); at && (!next_change || *at < *next_change)) {
                next_change = at;
            }
        }
    }

    return { .actions = actions, .next_change = next_change };
}

} // namespace

TorrentActionsAt torrent_actions(Session const& session, std::span<tr_torrent_id_t const> const selected, time_t const now)
{
    return actions_for(session, find_selected(session.torrents(), selected), now);
}

bool run_torrent_action(
    Session& session,
    TorrentAction const action,
    std::span<tr_torrent_id_t const> const selected,
    time_t const now,
    std::function<void(std::vector<tr_torrent_id_t>)> const& run_in_client)
{
    auto found = find_selected(session.torrents(), selected);
    if (!actions_for(session, found, now).actions.contains(action)) {
        return false;
    }

    // sessions before 4.0.1 stop a torrent that can't verify, and verify it anyway
    if (action == TorrentAction::Verify) {
        std::erase_if(found, [](Torrent const* const tor) { return !tor->can_verify(); });
    }

    auto ids = TorrentList::Ids{};
    ids.reserve(std::size(found));
    std::ranges::transform(found, std::back_inserter(ids), &Torrent::id);

    if (auto const verb = std::ranges::find(SessionVerbs, action, &SessionVerb::action); verb == std::end(SessionVerbs)) {
        run_in_client(std::move(ids));
    } else if (verb->all) {
        session.send_torrent_verb_to_all(verb->method);
    } else {
        session.send_torrent_verb(verb->method, std::move(ids));
    }

    return true;
}

} // namespace tr::app
