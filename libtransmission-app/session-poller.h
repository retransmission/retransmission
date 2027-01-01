// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <memory>

#include <sigslot/signal.hpp>

#include "libtransmission/timer.h"

namespace tr::app
{

class Session;

struct PollIntervals {
    std::chrono::milliseconds tick = std::chrono::seconds{ 3 };
    // The daemon counts a torrent as recently active for 60 seconds. Staying below that, with room
    // for late ticks and slow replies, means each poll in between covers everything since the last full one.
    std::chrono::milliseconds full_list = std::chrono::seconds{ 50 };
};

// Keeps a `Session`'s torrents, stats and info fresh: every `tick` refreshes the
// recently active torrents, the stats and the info; once per `full_list` the
// torrent poll asks for every torrent instead, for what `recently_active` misses:
// removals and changes older than its window or from before a daemon restart, and
// what the daemon doesn't count as activity, e.g. a torrent becoming stalled.
// A new session source, a reconnect or a renumbering gets `refresh_now()`, which also
// starts the ticks. A stopped session stops them.
// Each `Session` owns one.
class SessionPoller
{
public:
    // `timer_maker` must outlive the poller.
    SessionPoller(Session& session, tr::TimerMaker& timer_maker, PollIntervals intervals = {});
    ~SessionPoller() = default;
    SessionPoller(SessionPoller&&) = delete;
    SessionPoller(SessionPoller const&) = delete;
    SessionPoller& operator=(SessionPoller&&) = delete;
    SessionPoller& operator=(SessionPoller const&) = delete;

    // Fetches everything now: every torrent with `MainAll`, the stats, the info.
    // Counts as the full poll, and the next tick is a whole interval away.
    void refresh_now();

private:
    void tick();

    Session& session_;
    PollIntervals const intervals_;
    std::unique_ptr<tr::Timer> const timer_;

    // when the list was last fetched whole
    std::chrono::steady_clock::time_point last_full_;

    sigslot::scoped_connection source_changed_connection_;
    sigslot::scoped_connection reconnected_connection_;
    sigslot::scoped_connection renumbered_connection_;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace tr::app
