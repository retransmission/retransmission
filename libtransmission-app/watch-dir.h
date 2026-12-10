// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string_view>

#include <sigslot/signal.hpp>

#include "libtransmission/watchdir.h"

#include "libtransmission-app/toolkit.h"

namespace tr
{
class Timer;
} // namespace tr

namespace tr::app
{

class Prefs;
class Session;

// Adds each .torrent file that appears in the `watch_dir` pref's directory through
// `Session::request_add()`, which renames or trashes the file once the session has it.
// Watches while `watch_dir_enabled` is set and the session is started.
// It scans `CoalesceInterval` after the client's monitor reports a change, and every
// `FallbackScanInterval` for the changes a monitor misses, e.g. every change on most network shares.
// Each `Session` owns one. It starts watching on the loop turn after `source_changed`,
// so a client can connect its add prompt after starting the session.
class WatchDir
{
public:
    static constexpr auto FallbackScanInterval = std::chrono::minutes{ 1 };

    // How long a scan waits after the first notice of a burst, so that the burst costs one scan.
    // A scan lists the whole directory, so one scan per notice is quadratic in the files arriving at once.
    static constexpr auto CoalesceInterval = std::chrono::milliseconds{ 250 };

    // `prefs` and `toolkit` must outlive the watch dir.
    WatchDir(Session& session, Prefs const& prefs, Toolkit& toolkit);
    ~WatchDir() = default;
    WatchDir(WatchDir&&) = delete;
    WatchDir(WatchDir const&) = delete;
    WatchDir& operator=(WatchDir&&) = delete;
    WatchDir& operator=(WatchDir const&) = delete;

    // the directory being watched, or empty when not watching
    [[nodiscard]] std::string_view dirname() const noexcept;

private:
    void set_started(bool started);
    void update();
    [[nodiscard]] tr::Watchdir::Action on_file(std::string_view dirname, std::string_view basename) const;

    Session& session_;
    Prefs const& prefs_;
    Toolkit& toolkit_;
    std::unique_ptr<tr::Timer> const start_timer_;
    std::unique_ptr<tr::Watchdir> watchdir_;
    std::unique_ptr<tr::Timer> const coalesce_timer_; // after watchdir_, which it scans through
    std::unique_ptr<DirMonitor> monitor_; // after coalesce_timer_, which it starts
    bool started_ = false;

    sigslot::scoped_connection prefs_connection_;
    sigslot::scoped_connection source_changed_connection_;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace tr::app
