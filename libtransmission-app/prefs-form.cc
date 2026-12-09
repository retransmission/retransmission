// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/log.h"
#include "libtransmission/quark.h"
#include "libtransmission/string-utils.h" // tr_strv_strip()
#include "libtransmission/tr-assert.h"
#include "libtransmission/utils.h" // tr_num_parse()
#include "libtransmission/web-utils.h" // tr_urlIsValid()

#include "libtransmission-app/option-ranges.h"
#include "libtransmission-app/prefs-form.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"

namespace tr::app
{
namespace
{

// a TCP or UDP port to listen on
constexpr auto PortNumber = PrefNumber::from(PortRange, 1.0);

// Every control that a `PrefsForm` binds, by tab.
constexpr auto PrefControls = std::array{
    // Speed
    PrefControl{ .key = TR_KEY_speed_limit_up_enabled },
    PrefControl{
        .key = TR_KEY_speed_limit_up,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SpeedLimitRange, 5.0),
        .enabled_by = { TR_KEY_speed_limit_up_enabled },
    },
    PrefControl{ .key = TR_KEY_speed_limit_down_enabled },
    PrefControl{
        .key = TR_KEY_speed_limit_down,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SpeedLimitRange, 5.0),
        .enabled_by = { TR_KEY_speed_limit_down_enabled },
    },
    PrefControl{ .key = TR_KEY_alt_speed_up, .commit = PrefCommit::Settled, .number = PrefNumber::from(SpeedLimitRange, 5.0) },
    PrefControl{ .key = TR_KEY_alt_speed_down,
                 .commit = PrefCommit::Settled,
                 .number = PrefNumber::from(SpeedLimitRange, 5.0) },
    PrefControl{ .key = TR_KEY_alt_speed_time_enabled },
    PrefControl{
        .key = TR_KEY_alt_speed_time_begin,
        .commit = PrefCommit::Settled,
        .number = ScheduleTimeNumber,
        .enabled_by = { TR_KEY_alt_speed_time_enabled },
    },
    PrefControl{
        .key = TR_KEY_alt_speed_time_end,
        .commit = PrefCommit::Settled,
        .number = ScheduleTimeNumber,
        .enabled_by = { TR_KEY_alt_speed_time_enabled },
    },
    PrefControl{ .key = TR_KEY_alt_speed_time_day, .enabled_by = { TR_KEY_alt_speed_time_enabled } },

    // Downloading
    PrefControl{ .key = TR_KEY_watch_dir_enabled },
    PrefControl{ .key = TR_KEY_watch_dir, .commit = PrefCommit::Finished, .enabled_by = { TR_KEY_watch_dir_enabled } },
    PrefControl{ .key = TR_KEY_show_options_window },
    PrefControl{ .key = TR_KEY_start_added_torrents },
    PrefControl{ .key = TR_KEY_read_clipboard },
    PrefControl{ .key = TR_KEY_trash_original_torrent_files },
    PrefControl{ .key = TR_KEY_download_dir, .commit = PrefCommit::Finished },
    PrefControl{
        .key = TR_KEY_download_queue_size,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(DownloadQueueSizeRange, 1.0),
    },
    PrefControl{
        .key = TR_KEY_queue_stalled_minutes,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(QueueStalledMinutesRange, 5.0),
    },
    PrefControl{ .key = TR_KEY_rename_partial_files },
    PrefControl{ .key = TR_KEY_incomplete_dir_enabled },
    PrefControl{
        .key = TR_KEY_incomplete_dir,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_incomplete_dir_enabled },
    },
    PrefControl{ .key = TR_KEY_script_torrent_done_enabled },
    PrefControl{
        .key = TR_KEY_script_torrent_done_filename,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_script_torrent_done_enabled },
    },
    PrefControl{ .key = TR_KEY_torrent_complete_verify_enabled },

    // Seeding
    PrefControl{ .key = TR_KEY_seed_ratio_limited },
    PrefControl{
        .key = TR_KEY_seed_ratio_limit,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SeedRatioLimitRange, SeedRatioLimitStep, 2),
        .enabled_by = { TR_KEY_seed_ratio_limited },
    },
    PrefControl{ .key = TR_KEY_idle_seeding_limit_enabled },
    PrefControl{
        .key = TR_KEY_idle_seeding_limit,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SeedIdleLimitRange, 5.0),
        .enabled_by = { TR_KEY_idle_seeding_limit_enabled },
    },
    PrefControl{ .key = TR_KEY_script_torrent_done_seeding_enabled },
    PrefControl{
        .key = TR_KEY_script_torrent_done_seeding_filename,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_script_torrent_done_seeding_enabled },
    },

    // Privacy
    PrefControl{ .key = TR_KEY_encryption },
    PrefControl{ .key = TR_KEY_blocklist_enabled },
    PrefControl{ .key = TR_KEY_blocklist_url, .commit = PrefCommit::Finished, .enabled_by = { TR_KEY_blocklist_enabled } },
    PrefControl{ .key = TR_KEY_blocklist_updates_enabled, .enabled_by = { TR_KEY_blocklist_enabled } },

    // Network
    PrefControl{ .key = TR_KEY_peer_port, .commit = PrefCommit::Settled, .number = PortNumber },
    PrefControl{ .key = TR_KEY_peer_port_random_on_start },
    PrefControl{ .key = TR_KEY_port_forwarding_enabled },
    PrefControl{
        .key = TR_KEY_peer_limit_per_torrent,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(PeerLimitRange, 5.0),
    },
    PrefControl{
        .key = TR_KEY_peer_limit_global,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(PeerLimitRange, 5.0),
    },
    PrefControl{ .key = TR_KEY_utp_enabled },
    PrefControl{ .key = TR_KEY_pex_enabled },
    PrefControl{ .key = TR_KEY_dht_enabled },
    PrefControl{ .key = TR_KEY_lpd_enabled },
    PrefControl{ .key = TR_KEY_default_trackers, .commit = PrefCommit::Finished },

    // Desktop
    PrefControl{ .key = TR_KEY_inhibit_desktop_hibernation, .gate = PrefGate::InhibitSleep },
    PrefControl{ .key = TR_KEY_show_notification_area_icon, .gate = PrefGate::TrayIcon },
    // starting minimized is starting as a tray icon alone
    PrefControl{ .key = TR_KEY_start_minimized,
                 .enabled_by = { TR_KEY_show_notification_area_icon },
                 .gate = PrefGate::TrayIcon },
    PrefControl{ .key = TR_KEY_torrent_added_notification_enabled },
    PrefControl{ .key = TR_KEY_torrent_complete_notification_enabled },
    PrefControl{ .key = TR_KEY_torrent_complete_sound_enabled },

    // Remote
    PrefControl{ .key = TR_KEY_rpc_enabled, .gate = PrefGate::RpcServer },
    PrefControl{
        .key = TR_KEY_rpc_port,
        .commit = PrefCommit::Settled,
        .number = PortNumber,
        .enabled_by = { TR_KEY_rpc_enabled },
        .gate = PrefGate::RpcServer,
    },
    PrefControl{ .key = TR_KEY_rpc_authentication_required, .enabled_by = { TR_KEY_rpc_enabled }, .gate = PrefGate::RpcServer },
    PrefControl{
        .key = TR_KEY_rpc_username,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_rpc_enabled, TR_KEY_rpc_authentication_required },
        .gate = PrefGate::RpcServer,
    },
    PrefControl{
        .key = TR_KEY_rpc_password,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_rpc_enabled, TR_KEY_rpc_authentication_required },
        .gate = PrefGate::RpcServer,
    },
    PrefControl{ .key = TR_KEY_rpc_whitelist_enabled, .enabled_by = { TR_KEY_rpc_enabled }, .gate = PrefGate::RpcServer },
    PrefControl{
        .key = TR_KEY_rpc_whitelist,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_rpc_enabled, TR_KEY_rpc_whitelist_enabled },
        .gate = PrefGate::RpcServer,
    },
};

// whether each pref that `control` needs, its `enabled_by`, is true
[[nodiscard]] bool prefs_allow(Prefs const& prefs, PrefControl const& control)
{
    return std::ranges::all_of(control.enabled_by, [&prefs](tr_quark const gate) {
        return gate == TR_KEY_NONE || prefs.get<bool>(gate);
    });
}

} // namespace

std::string schedule_time_text(int const minutes)
{
    return fmt::format("{:02}:{:02}", minutes / 60, minutes % 60);
}

std::optional<int> parse_schedule_time(std::string_view text)
{
    text = tr_strv_strip(text);

    auto const colon = text.find(':');
    if (colon == std::string_view::npos) {
        return {};
    }

    auto const hours_text = text.substr(0U, colon);
    auto const minutes_text = text.substr(colon + 1U);
    // digits only: tr_num_parse() would take a sign
    auto const is_digits = [](std::string_view const digits) {
        return !std::empty(digits) && std::ranges::all_of(digits, [](char const ch) { return '0' <= ch && ch <= '9'; });
    };
    if (std::size(hours_text) > 2U || std::size(minutes_text) != 2U || !is_digits(hours_text) || !is_digits(minutes_text)) {
        return {};
    }

    auto const hours = tr_num_parse<int>(hours_text);
    auto const minutes = tr_num_parse<int>(minutes_text);
    if (!hours || !minutes || *hours > 23 || *minutes > 59) {
        return {};
    }

    return (*hours * 60) + *minutes;
}

bool starts_minimized(Prefs const& prefs, bool const asked)
{
    return (asked || prefs.get<bool>(TR_KEY_start_minimized)) && prefs_allow(prefs, PrefsForm::control(TR_KEY_start_minimized));
}

PrefsForm::PrefsForm(Prefs& prefs, Session& session, tr::TimerMaker& timer_maker, bool const has_tray_icon)
    : prefs_{ prefs }
    , session_{ session }
    , settle_timer_{ timer_maker.create() }
    , has_tray_icon_{ has_tray_icon }
{
    // an old port test says little about the port now, so the form shows only what it tests itself
    session_.forget_port_status();

    // commits the `Settled` edits; `Finished` ones wait for `finish()`
    settle_timer_->set_callback([this] {
        auto settled = std::vector<tr_quark>{};
        for (auto const key : pending_ | std::views::keys) {
            if (control(key).commit == PrefCommit::Settled) {
                settled.push_back(key);
            }
        }

        for (auto const key : settled) {
            commit(key);
        }
    });

    prefs_connection_ = prefs_.observe_changes([this](tr_quark const key) { on_pref_changed(key); });
    // the last moment to send the session what the user typed for it
    stopping_connection_ = session.stopping.connect_scoped([this] { commit_all(); });
    blocklist_update_connection_ = session.blocklist_update_changed.connect_scoped(
        [this] { enabled_changed(TR_KEY_blocklist_url); });
    port_test_connection_ = session.port_test_changed.connect_scoped([this] { enabled_changed(TR_KEY_peer_port); });
    // every gate but the tray icon's asks the session's type
    type_changed_connection_ = session.type_changed.connect_scoped([this] {
        for (auto const& entry : PrefControls) {
            if (entry.gate != PrefGate::None && entry.gate != PrefGate::TrayIcon) {
                enabled_changed(entry.key);
            }
        }
    });
}

// NOLINTNEXTLINE(bugprone-exception-escape): disconnect_all() and commit_all() allocate
PrefsForm::~PrefsForm()
{
    // The dialog is going away, so no control is left to refresh.
    prefs_connection_.disconnect();
    type_changed_connection_.disconnect();
    value_changed.disconnect_all();
    enabled_changed.disconnect_all();

    commit_all();
}

PrefControl const& PrefsForm::control(tr_quark const key)
{
    if (auto const iter = std::ranges::find(PrefControls, key, &PrefControl::key); iter != std::end(PrefControls)) {
        return *iter;
    }

    tr_logAddWarn(fmt::format("No preferences control is registered for key '{:s}'", tr_quark_get_string_view(key)));
    TR_ASSERT_MSG(false, "no preferences control is registered for this key");
    static constexpr auto Unregistered = PrefControl{};
    return Unregistered;
}

bool PrefsForm::is_supported(tr_quark const key) const
{
    switch (control(key).gate) {
    case PrefGate::None:
        return true;
    case PrefGate::RpcServer:
        return session_.has_rpc_server_settings();
    case PrefGate::InhibitSleep:
        return session_.can_inhibit_sleep();
    case PrefGate::TrayIcon:
        return has_tray_icon_;
    }

    return false;
}

bool PrefsForm::is_enabled(tr_quark const key) const
{
    if (key == TR_KEY_peer_port && session_.port_test_pending()) {
        return false;
    }

    return is_supported(key) && prefs_allow(prefs_, control(key));
}

bool PrefsForm::can_update_blocklist(std::string_view const typed_url) const
{
    return !session_.blocklist_update_pending() && is_enabled(TR_KEY_blocklist_url) && tr_urlIsValid(typed_url);
}

void PrefsForm::update_blocklist()
{
    finish(TR_KEY_blocklist_url);
    session_.update_blocklist();
}

void PrefsForm::test_port()
{
    finish(TR_KEY_peer_port);
    session_.test_port();
}

std::string PrefsForm::web_client_url()
{
    finish(TR_KEY_rpc_port);
    return session_.web_client_url();
}

void PrefsForm::stage(tr_quark const key, std::function<void()> commit_edit)
{
    pending_.insert_or_assign(key, std::move(commit_edit));

    switch (control(key).commit) {
    case PrefCommit::Now:
        commit(key);
        break;

    case PrefCommit::Settled:
        // tr::Timer::start() ignores a running timer, so a restart is stop then start
        settle_timer_->stop();
        settle_timer_->start_single_shot(SettleTime);
        break;

    case PrefCommit::Finished:
        // waits for `finish()`
        break;
    }
}

void PrefsForm::finish(tr_quark const key)
{
    commit(key);
}

void PrefsForm::commit_all()
{
    settle_timer_->stop();

    while (!std::empty(pending_)) {
        commit(std::begin(pending_)->first);
    }
}

void PrefsForm::commit(tr_quark const key)
{
    if (auto node = pending_.extract(key); !node.empty()) {
        node.mapped()();
    }
}

void PrefsForm::on_pref_changed(tr_quark const key)
{
    auto const has_control = std::ranges::find(PrefControls, key, &PrefControl::key) != std::end(PrefControls);
    if (has_control && !pending_.contains(key)) {
        value_changed(key);
    }

    for (auto const& entry : PrefControls) {
        if (std::ranges::find(entry.enabled_by, key) != std::end(entry.enabled_by)) {
            enabled_changed(entry.key);
        }
    }
}

// ---

PrefsFormBinder::PrefsFormBinder(PrefsForm& form)
    : form_{ form }
    , value_connection_{ form.value_changed.connect_scoped(&PrefsFormBinder::refresh, this) }
    , enabled_connection_{ form.enabled_changed.connect_scoped([this](tr_quark const key) {
        for (auto [iter, end] = followers_.equal_range(key); iter != end; ++iter) {
            iter->second();
        }
    }) }
{
}

void PrefsFormBinder::on_value(tr_quark const key, std::function<void()> show)
{
    auto const iter = refreshers_.emplace(key, std::move(show));
    auto const was_refreshing = std::exchange(refreshing_, true);
    iter->second();
    refreshing_ = was_refreshing;
}

void PrefsFormBinder::refresh(tr_quark const key)
{
    auto const was_refreshing = std::exchange(refreshing_, true);
    for (auto [iter, end] = refreshers_.equal_range(key); iter != end; ++iter) {
        iter->second();
    }
    refreshing_ = was_refreshing;
}

ControlState PrefsFormBinder::state(tr_quark const key) const
{
    auto const gate = PrefsForm::control(key).gate;
    auto const supported = form_.is_supported(key);

    auto state = ControlState{ .enabled = form_.is_enabled(key) };
    if (gate == PrefGate::None) {
        return state;
    }

    if (hides_when_unsupported(gate)) {
        state.visible = supported;
    } else {
        state.unsupported = supported ? PrefGate::None : gate;
    }
    return state;
}

void PrefsFormBinder::follow_state(tr_quark const key, std::function<void(ControlState const&)> follow)
{
    auto follower = [this, key, follow = std::move(follow)] {
        follow(state(key));
    };
    follower();
    followers_.emplace(key, std::move(follower));
}

std::span<PrefControl const> detail::pref_controls() noexcept
{
    return PrefControls;
}

} // namespace tr::app
