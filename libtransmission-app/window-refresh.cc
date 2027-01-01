// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/window-refresh.h"

#include <chrono>
#include <iterator> // std::empty()
#include <utility> // std::exchange, std::move

#include <sigslot/signal.hpp>

#include "libtransmission/quark.h"
#include "libtransmission/timer.h"

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-actions.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/transfer-stats.h"

namespace tr::app
{

WindowRefresh::WindowRefresh(Session& session, Prefs const& prefs, tr::TimerMaker& timer_maker, Selection selected)
    : session_{ session }
    , selected_{ std::move(selected) }
    , flush_timer_{ timer_maker.create([this] { flush(); }) }
{
    using enum WindowPart;

    auto const on = [this](sigslot::signal<>& signal, WindowParts const parts) {
        connections_.push_back(signal.connect_scoped([this, parts] { schedule(parts); }));
    };
    on(session.source_changed, { Connection });
    on(session.stopped, { Connection });
    on(session.connection_status_changed, { Connection });
    on(session.stats_updated, { Status });
    on(session.type_changed, { Actions }); // e.g. Open Folder needs a local filesystem

    connections_.push_back(session.torrents().changed.connect_scoped([this](TorrentList::Changes const& changes) {
        auto const rows_moved = changes.cleared || !std::empty(changes.inserted) || !std::empty(changes.removed);
        auto parts = WindowParts{};
        if (rows_moved || (changes.changed_fields & transfer_stats_fields()).any()) {
            parts.insert(Status);
        }
        if (rows_moved || (changes.changed_fields & torrent_action_fields()).any()) {
            parts.insert(Actions);
        }
        if (!parts.empty()) {
            schedule(parts);
        }
    }));

    connections_.push_back(prefs.observe_changes([this](tr_quark const key) {
        if (key == TR_KEY_statusbar_stats) {
            schedule({ Status });
        }
    }));
}

WindowRefresh::~WindowRefresh() = default;

void WindowRefresh::selection_changed()
{
    schedule({ WindowPart::Actions });
}

void WindowRefresh::refresh_all()
{
    pending_ |= AllWindowParts;
    flush();
}

void WindowRefresh::schedule(WindowParts const parts)
{
    auto const idle = pending_.empty();
    pending_ |= parts;
    if (idle) {
        flush_timer_->start_single_shot(std::chrono::milliseconds{ 0 });
    }
}

void WindowRefresh::flush()
{
    flush_timer_->stop();

    auto const parts = std::exchange(pending_, {});
    if (parts.empty() || session_.is_shutting_down()) {
        return;
    }

    if (parts.contains(WindowPart::Actions)) {
        selection_ = selected_();
        actions_ = torrent_actions(session_, selection_);
    }

    if (parts.contains(WindowPart::Status)) {
        transfer_stats_ = tr::app::transfer_stats(session_.torrents());
    }

    refresh(parts);
}

} // namespace tr::app
