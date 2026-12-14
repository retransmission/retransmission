// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/window-refresh.h"

#include <chrono>
#include <cstddef> // size_t
#include <ctime> // std::time()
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
    , network_error_{ session.has_network_error() }
{
    using enum WindowPart;

    auto const on = [this](sigslot::signal<>& signal, WindowParts const parts) {
        connections_.push_back(signal.connect_scoped([this, parts] { schedule(parts); }));
    };
    on(session.source_changed, { Connection });
    on(session.stopped, { Connection });
    // `stats_updated` fires on every poll tick, which also picks up time-dependent actions such as Reannounce
    on(session.stats_updated, { Status, Actions });
    on(session.type_changed, { Actions }); // e.g. Open Folder needs a local filesystem

    connections_.push_back(session.connection_status_changed.connect_scoped([this] {
        auto parts = WindowParts{ Connection };

        // the tray tells of a network error
        if (auto const network_error = session_.has_network_error(); network_error != network_error_) {
            network_error_ = network_error;
            parts |= WindowParts{ Status };
        }

        schedule(parts);
    }));

    // the speeds, and the actions that read every torrent, e.g. Start All
    static auto constexpr TorrentParts = WindowParts{ Status, Actions };
    auto& torrents = session.torrents();
    // `rows_removed` covers `clear()`, which doesn't fire `changed`
    connections_.push_back(
        torrents.rows_removed.connect_scoped([this](size_t /*row*/, size_t /*count*/) { schedule(TorrentParts); }));
    connections_.push_back(
        torrents.changed.connect_scoped([this](TorrentList::Changes const& /*changes*/) { schedule(TorrentParts); }));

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
    auto const parts = std::exchange(pending_, {});
    if (parts.empty() || session_.is_shutting_down()) {
        return;
    }

    if (parts.contains(WindowPart::Actions)) {
        selection_ = selected_();
        actions_ = torrent_actions(session_, selection_, std::time(nullptr));
    }

    if (parts.contains(WindowPart::Status)) {
        transfer_stats_ = tr::app::transfer_stats(session_.torrents());
    }

    refresh(parts);
}

} // namespace tr::app
