// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/window-refresh.h"

#include <chrono>
#include <cstddef> // size_t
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
    , actions_timer_{ timer_maker.create([this] { schedule({ WindowPart::Actions }); }) }
    , network_error_{ session.has_network_error() }
{
    using enum WindowPart;

    auto const on = [this](sigslot::signal<>& signal, WindowParts const parts) {
        connections_.push_back(signal.connect_scoped([this, parts] { schedule(parts); }));
    };
    on(session.source_changed, { Title, NetworkIndicator });
    on(session.stopped, { Title, NetworkIndicator });
    on(session.stats_updated, { Statusbar });
    on(session.type_changed, { Actions }); // e.g. Open Folder needs a local filesystem

    connections_.push_back(session.connection_status_changed.connect_scoped([this] {
        auto parts = WindowParts{ NetworkIndicator };

        // the tray tells of a network error
        if (auto const network_error = session_.has_network_error(); network_error != network_error_) {
            network_error_ = network_error;
            parts |= WindowParts{ Tray };
        }

        schedule(parts);
    }));

    // the speeds, and the actions that read every torrent, e.g. Start All
    static auto constexpr TorrentParts = WindowParts{ Statusbar, Tray, Actions };
    auto& torrents = session.torrents();
    for (auto* const rows_signal : { &torrents.rows_inserted, &torrents.rows_removed }) {
        connections_.push_back(
            rows_signal->connect_scoped([this](size_t /*row*/, size_t /*count*/) { schedule(TorrentParts); }));
    }
    connections_.push_back(
        torrents.changed.connect_scoped([this](TorrentList::Changes const& /*changes*/) { schedule(TorrentParts); }));

    connections_.push_back(prefs.observe_changes([this](tr_quark const key) {
        if (key == TR_KEY_statusbar_stats) {
            schedule({ Statusbar });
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
    auto const parts = std::exchange(pending_, {});
    if (parts.empty() || session_.is_shutting_down()) {
        return;
    }

    if (parts.contains(WindowPart::Actions)) {
        update_actions();
    }

    if (parts.contains(WindowPart::Statusbar) || parts.contains(WindowPart::Tray)) {
        transfer_stats_ = tr::app::transfer_stats(session_.torrents());
    }

    refresh(parts);
}

void WindowRefresh::update_actions()
{
    using Clock = std::chrono::system_clock;

    auto const now = Clock::now();
    selection_ = selected_();
    auto const [actions, next_change] = torrent_actions(session_, selection_, Clock::to_time_t(now));
    actions_ = actions;

    // a running timer ignores `start()`; one that fires early, e.g. at a toolkit's longest
    // interval, gets armed again here
    actions_timer_->stop();
    if (next_change) {
        actions_timer_->start_single_shot(std::chrono::ceil<std::chrono::milliseconds>(Clock::from_time_t(*next_change) - now));
    }
}

} // namespace tr::app
