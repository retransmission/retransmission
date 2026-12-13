// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-actions.h"

#include <algorithm>
#include <ctime> // time_t
#include <functional>
#include <iterator> // std::empty(), std::size()
#include <span>
#include <utility> // std::move
#include <vector>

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

[[nodiscard]] TorrentActions actions_for(Session const& session, std::span<Torrent const* const> const found, time_t const now)
{
    auto const& torrents = session.torrents();
    auto const any = !std::empty(found);
    auto const one = std::size(found) == 1U;
    auto const all = torrents.torrents();

    auto actions = TorrentActions{};
    auto const set = [&actions](TorrentAction const action, bool const enabled) {
        actions.set_enabled(action, enabled);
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
    return actions;
}

} // namespace

TorrentActions torrent_actions(Session const& session, std::span<tr_torrent_id_t const> const selected, time_t const now)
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
    auto const found = find_selected(session.torrents(), selected);
    if (!actions_for(session, found, now).enabled(action)) {
        return false;
    }

    auto ids = TorrentList::Ids{};
    ids.reserve(std::size(found));
    std::ranges::transform(found, std::back_inserter(ids), &Torrent::id);

    switch (action) {
    case TorrentAction::Start:
        session.start_torrents(std::move(ids));
        break;
    case TorrentAction::StartNow:
        session.start_torrents_now(std::move(ids));
        break;
    case TorrentAction::Pause:
        session.stop_torrents(std::move(ids));
        break;
    case TorrentAction::Verify:
        session.verify_torrents(std::move(ids));
        break;
    case TorrentAction::Reannounce:
        session.reannounce_torrents(std::move(ids));
        break;
    case TorrentAction::QueueMoveTop:
        session.queue_move_top(std::move(ids));
        break;
    case TorrentAction::QueueMoveUp:
        session.queue_move_up(std::move(ids));
        break;
    case TorrentAction::QueueMoveDown:
        session.queue_move_down(std::move(ids));
        break;
    case TorrentAction::QueueMoveBottom:
        session.queue_move_bottom(std::move(ids));
        break;
    case TorrentAction::StartAll:
        session.start_all_torrents();
        break;
    case TorrentAction::PauseAll:
        session.stop_all_torrents();
        break;
    case TorrentAction::Remove:
    case TorrentAction::Delete:
    case TorrentAction::SetLocation:
    case TorrentAction::Properties:
    case TorrentAction::DeselectAll:
    case TorrentAction::OpenFolder:
    case TorrentAction::CopyMagnetLink:
    case TorrentAction::SelectAll:
        run_in_client(std::move(ids));
        break;
    }

    return true;
}

} // namespace tr::app
