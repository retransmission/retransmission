// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // uint8_t
#include <functional>
#include <memory>
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission/types.h" // tr_torrent_id_t

#include "libtransmission-app/enum-set.h"
#include "libtransmission-app/torrent-actions.h"
#include "libtransmission-app/transfer-stats.h"

namespace tr
{
class Timer;
class TimerMaker;
} // namespace tr

namespace tr::app
{

class Prefs;
class Session;

// The parts of a client's main window that show the session's state.
enum class WindowPart : uint8_t {
    Title, // names the daemon while there is one: `Session::daemon_endpoint()`
    Statusbar, // `WindowRefresh::transfer_stats()` and the `statusbar_stats` figures
    Tray, // the tray icon's tooltip, from `WindowRefresh::transfer_stats()`
    Actions, // `WindowRefresh::actions()`, and `selection()` for what follows it
    NetworkIndicator, // shown while there is a daemon, with `Session::connection_status()`
};

using WindowParts = EnumSet<WindowPart>;

inline constexpr auto AllWindowParts = WindowParts{ WindowPart::Title,
                                                    WindowPart::Statusbar,
                                                    WindowPart::Tray,
                                                    WindowPart::Actions,
                                                    WindowPart::NetworkIndicator };

// Tells a client's main window which parts to repaint: as the session, its torrents, the prefs
// or the window's selection change, and when time alone changes what a part shows.
class WindowRefresh
{
public:
    using Selection = std::function<std::vector<tr_torrent_id_t>()>;

    // `selected` returns the window's selected torrents. Each reference must outlive this.
    WindowRefresh(Session& session, Prefs const& prefs, tr::TimerMaker& timer_maker, Selection selected);
    ~WindowRefresh();
    WindowRefresh(WindowRefresh&&) = delete;
    WindowRefresh(WindowRefresh const&) = delete;
    WindowRefresh& operator=(WindowRefresh&&) = delete;
    WindowRefresh& operator=(WindowRefresh const&) = delete;

    // The window's selection changed.
    void selection_changed();

    // Fires `refresh` with every part now, for a window the client has just built.
    void refresh_all();

    // Fires on the UI loop's next turn after a change, once for a burst of changes, with
    // every part they touched. Never fires once the Session is shutting down.
    sigslot::signal<WindowParts> refresh;

    // as of the last `refresh` with `Actions`: the selected torrents, and the actions they enable
    [[nodiscard]] constexpr std::vector<tr_torrent_id_t> const& selection() const noexcept
    {
        return selection_;
    }

    [[nodiscard]] constexpr TorrentActions actions() const noexcept
    {
        return actions_;
    }

    // as of the last `refresh` with `Statusbar` or `Tray`
    [[nodiscard]] constexpr TransferStats const& transfer_stats() const noexcept
    {
        return transfer_stats_;
    }

private:
    void schedule(WindowParts parts);
    void flush();

    // reads the selection and its actions, and arms `actions_timer_` for when time changes them
    void update_actions();

    Session& session_;
    Selection const selected_;
    std::unique_ptr<tr::Timer> const flush_timer_;
    std::unique_ptr<tr::Timer> const actions_timer_;
    WindowParts pending_;
    std::vector<tr_torrent_id_t> selection_;
    TorrentActions actions_;
    TransferStats transfer_stats_;
    bool network_error_; // as the tray last showed it
    std::vector<sigslot::scoped_connection> connections_;
};

} // namespace tr::app
