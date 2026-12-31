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
    Connection, // title, network indicator and tray tooltip: `Session::daemon_endpoint()` and `connection_status()`
    Status, // statusbar and tray tooltip: `WindowRefresh::transfer_stats()` and `statusbar_stats`
    Actions, // `WindowRefresh::actions()`, and `selection()` for what follows it
};

using WindowParts = EnumSet<WindowPart>;

inline constexpr auto AllWindowParts = WindowParts{ WindowPart::Connection, WindowPart::Status, WindowPart::Actions };

// Tells a client's main window which parts to repaint as the session, its torrents,
// the prefs, or the window's selection change.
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

    // Fires `refresh` now for the changes that wait for the next turn, e.g. before a menu opens.
    void flush();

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

    // as of the last `refresh` with `Status`
    [[nodiscard]] constexpr TransferStats const& transfer_stats() const noexcept
    {
        return transfer_stats_;
    }

private:
    void schedule(WindowParts parts);

    Session& session_;
    Selection const selected_;
    std::unique_ptr<tr::Timer> const flush_timer_;
    WindowParts pending_;
    std::vector<tr_torrent_id_t> selection_;
    TorrentActions actions_;
    TransferStats transfer_stats_;
    std::vector<sigslot::scoped_connection> connections_;
};

} // namespace tr::app
