// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <ctime> // time_t
#include <functional>
#include <span>
#include <vector>

#include "libtransmission/types.h" // tr_torrent_id_t

namespace tr::app
{

class Session;

// The actions a client offers on its torrent list. Each is enabled while a torrent
// is selected, unless its comment names another rule.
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

// Which torrent actions are enabled for a selection.
class TorrentActions
{
public:
    [[nodiscard]] constexpr bool enabled(TorrentAction const action) const noexcept
    {
        return (bits_ & bit(action)) != 0U;
    }

    constexpr void set_enabled(TorrentAction const action, bool const enabled) noexcept
    {
        bits_ = enabled ? (bits_ | bit(action)) : (bits_ & ~bit(action));
    }

    [[nodiscard]] constexpr bool operator==(TorrentActions const&) const noexcept = default;

private:
    [[nodiscard]] static constexpr uint32_t bit(TorrentAction const action) noexcept
    {
        return uint32_t{ 1 } << static_cast<unsigned>(action);
    }

    static_assert(TorrentActionCount <= 32U);
    uint32_t bits_ = 0U; // one bit per action
};

// `selected`: the selected torrents' ids. An id that `session.torrents()` doesn't list is skipped.
// `now`: the time at which Reannounce is decided.
[[nodiscard]] TorrentActions torrent_actions(Session const& session, std::span<tr_torrent_id_t const> selected, time_t now);

// Runs `action` on `selected` if `torrent_actions()` enables it now, and returns whether it ran.
// The rule is checked here because a shortcut can fire before a client refreshes its menus.
// A session verb runs here. Any other action is the client's: this calls `run_in_client` with
// the selected torrents that the session lists, ascending.
bool run_torrent_action(
    Session& session,
    TorrentAction action,
    std::span<tr_torrent_id_t const> selected,
    time_t now,
    std::function<void(std::vector<tr_torrent_id_t>)> const& run_in_client);

} // namespace tr::app
