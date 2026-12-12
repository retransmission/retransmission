// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <ctime> // time_t
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/enum-set.h"

namespace tr::app
{

class Session;

// Each is enabled while a torrent is selected, unless its comment names another rule.
// Each client keeps one table from its menu items, buttons and shortcuts to these.
enum class TorrentAction : uint8_t {
    // the session's verbs, which `run_torrent_action()` runs on the selected torrents
    Start, // a selected torrent is paused
    StartNow, // a selected torrent is paused or queued
    Pause, // a selected torrent isn't paused
    Verify, // a selected torrent `can_verify()`
    Reannounce, // a selected torrent `can_manual_announce_at()` now
    QueueMoveTop,
    QueueMoveUp,
    QueueMoveDown,
    QueueMoveBottom,

    // the session's verbs, which `run_torrent_action()` runs on every torrent
    StartAll, // a torrent is paused
    PauseAll, // a torrent isn't paused

    // the client's own, which need its toolkit
    Remove,
    Delete, // removes the data too
    SetLocation,
    Properties,
    DeselectAll,
    OpenFolder, // one torrent is selected, and `can_open_path()` it
    CopyMagnetLink, // one torrent is selected
    SelectAll, // the session has torrents
};

inline auto constexpr TorrentActionCount = 19U;
static_assert(static_cast<unsigned>(TorrentAction::SelectAll) + 1U == TorrentActionCount);
static_assert(TorrentActionCount <= 32U); // see `EnumSet`

// the torrent actions that are enabled for a selection
using TorrentActions = EnumSet<TorrentAction>;

struct TorrentActionsAt {
    TorrentActions actions;

    // when a later `now` first gets other `actions` while the torrents stay as they are:
    // the first time a selected torrent may reannounce, while none may yet; nullopt if none will
    std::optional<time_t> next_change;
};

// skips ids that `session.torrents()` doesn't list; `now` decides Reannounce
[[nodiscard]] TorrentActionsAt torrent_actions(Session const& session, std::span<tr_torrent_id_t const> selected, time_t now);

// Runs `action` only if `torrent_actions()` enables it now, and returns whether it ran: a shortcut can
// fire before a client refreshes its menus.
// Runs a session verb here; any other action calls `run_in_client` with the listed selection, ascending.
bool run_torrent_action(
    Session& session,
    TorrentAction action,
    std::span<tr_torrent_id_t const> selected,
    time_t now,
    std::function<void(std::vector<tr_torrent_id_t>)> const& run_in_client);

} // namespace tr::app
