// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <functional>
#include <iterator>
#include <utility>

#include <fmt/format.h>

#include "libtransmission/log.h"
#include "libtransmission/quark.h"
#include "libtransmission/tr-assert.h"

#include "libtransmission-app/prefs-form.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"

namespace tr::app
{

PrefsForm::PrefsForm(Prefs& prefs, Session& session, tr::TimerMaker& timer_maker)
    : prefs_{ prefs }
    , settle_timer_{ timer_maker.create() }
{
    // only `Settled` edits wait in `pending_`
    settle_timer_->set_callback([this] { commit_all(); });

    prefs_connection_ = prefs_.observe_changes([this](tr_quark const key) { on_pref_changed(key); });
    // the last moment to send the session what the user typed for it
    stopping_connection_ = session.stopping.connect_scoped([this] { commit_all(); });
}

PrefsForm::~PrefsForm()
{
    // The dialog is going away, so no control is left to refresh.
    prefs_connection_.disconnect();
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

bool PrefsForm::is_enabled(tr_quark const key) const
{
    return std::ranges::all_of(control(key).enabled_by, [this](tr_quark const gate) {
        return gate == TR_KEY_NONE || prefs_.get<bool>(gate);
    });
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
    auto node = pending_.extract(key);
    if (node.empty()) {
        return;
    }

    auto const previous = std::exchange(committing_, key);
    node.mapped()();
    committing_ = previous;
}

void PrefsForm::on_pref_changed(tr_quark const key)
{
    auto const has_control = std::ranges::find(PrefControls, key, &PrefControl::key) != std::end(PrefControls);
    if (has_control && key != committing_ && !pending_.contains(key)) {
        value_changed(key);
    }

    for (auto const& entry : PrefControls) {
        if (std::ranges::find(entry.enabled_by, key) != std::end(entry.enabled_by)) {
            enabled_changed(entry.key);
        }
    }
}

} // namespace tr::app
