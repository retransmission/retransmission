// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace tr
{
class TimerMaker;
} // namespace tr

namespace tr::app
{

// A toolkit's directory monitor, e.g. a QFileSystemWatcher or a Gio::FileMonitor.
// Destroying it stops the notices.
class DirMonitor
{
public:
    DirMonitor() = default;
    virtual ~DirMonitor() = default;
    DirMonitor(DirMonitor&&) = delete;
    DirMonitor(DirMonitor const&) = delete;
    DirMonitor& operator=(DirMonitor&&) = delete;
    DirMonitor& operator=(DirMonitor const&) = delete;
};

// What a `Session` needs from the client's toolkit. One per client; it outlives the Session.
class Toolkit
{
public:
    Toolkit() = default;
    virtual ~Toolkit() = default;
    Toolkit(Toolkit&&) = delete;
    Toolkit(Toolkit const&) = delete;
    Toolkit& operator=(Toolkit&&) = delete;
    Toolkit& operator=(Toolkit const&) = delete;

    // Queues `fn` on the UI thread; never runs it inside the call. Safe to call from any thread.
    virtual void run_on_ui_thread(std::function<void()> fn) = 0;

    [[nodiscard]] virtual tr::TimerMaker& timer_maker() noexcept = 0;

    // Calls `on_change` on the UI thread when `dirname`'s entries change, and may also call it
    // when a write to one finishes. It never calls it before `monitor_dir()` returns.
    // Returns nullptr if the toolkit can't monitor `dirname`.
    [[nodiscard]] virtual std::unique_ptr<DirMonitor> monitor_dir(
        std::string_view dirname,
        std::function<void()> on_change) = 0;

    // Moves a file or folder to the trash can. Returns false when the trash can refuses,
    // with the reason in `why`. The session's thread calls it too.
    [[nodiscard]] virtual bool trash(std::string_view path, std::string& why) = 0;
};

} // namespace tr::app
