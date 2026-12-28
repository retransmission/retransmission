// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/option-ranges.h"
#include "libtransmission-app/prefs-form.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session.h"

#include "../libtransmission/fake-timer.h"
#include "test-fixtures.h"

namespace
{

using namespace tr::app;
using tr::test::FakeTimer;
using tr::test::FakeTimerMaker;

// A form on a Session whose client is never started: each session_set it causes is
// answered inline with "not connected", which changes no pref.
class AppPrefsFormTest : public TransmissionTest
{
protected:
    [[nodiscard]] FakeTimer const& settle_timer() const
    {
        return *timer_maker_.timers().front();
    }

    // appends each key that `signal` fires for to `keys`
    static void record(sigslot::signal<tr_quark>& signal, std::vector<tr_quark>& keys)
    {
        signal.connect([&keys](tr_quark const key) { keys.push_back(key); });
    }

    TestToolkit toolkit_{ [](std::function<void()> const& fn) { fn(); } };
    Prefs prefs_;
    TypedSession session_{ std::string{}, prefs_, toolkit_ };
    FakeTimerMaker timer_maker_;
    std::unique_ptr<PrefsForm> form_ = std::make_unique<PrefsForm>(prefs_, session_, timer_maker_);
};

TEST_F(AppPrefsFormTest, aCheckCommitsAtOnce)
{
    prefs_.set(TR_KEY_speed_limit_up_enabled, false);

    form_->edit(TR_KEY_speed_limit_up_enabled, true);

    EXPECT_TRUE(prefs_.get<bool>(TR_KEY_speed_limit_up_enabled));
    EXPECT_FALSE(settle_timer().isRunning());
}

TEST_F(AppPrefsFormTest, aNumberCommitsOnceEditsSettle)
{
    prefs_.set(TR_KEY_speed_limit_up, size_t{ 10 });

    form_->edit(TR_KEY_speed_limit_up, size_t{ 15 });
    form_->edit(TR_KEY_speed_limit_up, size_t{ 20 });
    EXPECT_EQ(10U, prefs_.get<size_t>(TR_KEY_speed_limit_up));
    EXPECT_TRUE(settle_timer().isRunning());
    EXPECT_FALSE(settle_timer().is_repeating());
    EXPECT_EQ(PrefsForm::SettleTime, settle_timer().interval());

    settle_timer().fire();
    EXPECT_EQ(20U, prefs_.get<size_t>(TR_KEY_speed_limit_up));
}

// so arrows held on one spin and then another send each value once
TEST_F(AppPrefsFormTest, eachEditRestartsTheSettleTimeForEveryNumber)
{
    prefs_.set(TR_KEY_alt_speed_up, size_t{ 10 });
    prefs_.set(TR_KEY_alt_speed_down, size_t{ 10 });

    form_->edit(TR_KEY_alt_speed_up, size_t{ 25 });
    auto const n_starts = settle_timer().startCount();
    form_->edit(TR_KEY_alt_speed_down, size_t{ 35 });
    EXPECT_EQ(n_starts + 1, settle_timer().startCount());
    EXPECT_LT(0, settle_timer().stopCount());

    settle_timer().fire();
    EXPECT_EQ(25U, prefs_.get<size_t>(TR_KEY_alt_speed_up));
    EXPECT_EQ(35U, prefs_.get<size_t>(TR_KEY_alt_speed_down));
}

// so a display of the pref, e.g. a free-space label, and the key's other controls follow
TEST_F(AppPrefsFormTest, aPathCommitsWhenItsEditingFinishes)
{
    prefs_.set(TR_KEY_download_dir, std::string{ "/old" });
    auto refreshed = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);

    form_->edit(TR_KEY_download_dir, std::string{ "/n" });
    form_->edit(TR_KEY_download_dir, std::string{ "/new" });
    EXPECT_EQ("/old", prefs_.get<std::string>(TR_KEY_download_dir));
    EXPECT_FALSE(settle_timer().isRunning());

    form_->finish(TR_KEY_download_dir);
    EXPECT_EQ("/new", prefs_.get<std::string>(TR_KEY_download_dir));
    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_download_dir }, refreshed);
}

TEST_F(AppPrefsFormTest, aPickCommitsAtOnce)
{
    prefs_.set(TR_KEY_watch_dir, std::string{ "/old" });

    form_->choose(TR_KEY_watch_dir, std::string{ "/picked" });

    EXPECT_EQ("/picked", prefs_.get<std::string>(TR_KEY_watch_dir));
}

// e.g. text typed and then erased, whose field reports no finish when it ends as it began
TEST_F(AppPrefsFormTest, anEditBackToThePrefsValueLeavesNothingToCommit)
{
    prefs_.set(TR_KEY_download_dir, std::string{ "/old" });
    auto refreshed = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);

    form_->edit(TR_KEY_download_dir, std::string{ "/oldx" });
    form_->edit(TR_KEY_download_dir, std::string{ "/old" });
    prefs_.set(TR_KEY_download_dir, std::string{ "/elsewhere" });
    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_download_dir }, refreshed);

    form_->commit_all();
    EXPECT_EQ("/elsewhere", prefs_.get<std::string>(TR_KEY_download_dir));
}

TEST_F(AppPrefsFormTest, finishingANumberCommitsItAtOnce)
{
    prefs_.set(TR_KEY_alt_speed_up, size_t{ 10 });

    form_->edit(TR_KEY_alt_speed_up, size_t{ 70 });
    form_->finish(TR_KEY_alt_speed_up);

    EXPECT_EQ(70U, prefs_.get<size_t>(TR_KEY_alt_speed_up));
}

TEST_F(AppPrefsFormTest, finishingWithoutAnEditChangesNothing)
{
    prefs_.set(TR_KEY_alt_speed_up, size_t{ 10 });

    form_->finish(TR_KEY_alt_speed_up);

    EXPECT_EQ(10U, prefs_.get<size_t>(TR_KEY_alt_speed_up));
}

TEST_F(AppPrefsFormTest, pendingEditsCommitWhenTheSessionBeginsToStop)
{
    prefs_.set(TR_KEY_speed_limit_down, size_t{ 10 });
    prefs_.set(TR_KEY_incomplete_dir, std::string{ "/old" });
    form_->edit(TR_KEY_speed_limit_down, size_t{ 42 });
    form_->edit(TR_KEY_incomplete_dir, std::string{ "/typed" });

    auto down_at_stopping = size_t{};
    auto const tag = session_.stopping.connect_scoped(
        [this, &down_at_stopping] { down_at_stopping = prefs_.get<size_t>(TR_KEY_speed_limit_down); });
    session_.stop();

    // the form connected first, so its commit ran before this later listener
    EXPECT_EQ(42U, down_at_stopping);
    EXPECT_EQ(42U, prefs_.get<size_t>(TR_KEY_speed_limit_down));
    EXPECT_EQ("/typed", prefs_.get<std::string>(TR_KEY_incomplete_dir));
}

// Preferences open across a session switch: the user's typing reaches the session it was
// typed for, then the controls show the next session's values as its first reply reports them.
TEST_F(AppPrefsFormTest, aSessionSwitchShowsTheNextSessionsValues)
{
    prefs_.set(TR_KEY_download_dir, std::string{ "/old" });
    form_->edit(TR_KEY_download_dir, std::string{ "/typed" });

    session_.stop();
    EXPECT_EQ("/typed", prefs_.get<std::string>(TR_KEY_download_dir));

    auto refreshed = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);
    auto settings = tr_variant::Map{ 1U };
    settings.try_emplace(TR_KEY_download_dir, std::string_view{ "/next" });
    session_.import_session_info(settings);

    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_download_dir }, refreshed);
    EXPECT_EQ("/next", prefs_.get<std::string>(TR_KEY_download_dir));
}

TEST_F(AppPrefsFormTest, pendingEditsCommitWhenTheFormGoes)
{
    prefs_.set(TR_KEY_speed_limit_down, size_t{ 10 });
    form_->edit(TR_KEY_speed_limit_down, size_t{ 42 });

    // its controls are going too, so nothing asks them to refresh
    auto refreshed = std::vector<tr_quark>{};
    auto enabled = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);
    record(form_->enabled_changed, enabled);
    form_.reset();

    EXPECT_EQ(42U, prefs_.get<size_t>(TR_KEY_speed_limit_down));
    EXPECT_TRUE(std::empty(refreshed));
    EXPECT_TRUE(std::empty(enabled));
}

TEST_F(AppPrefsFormTest, aPrefChangedElsewhereRefreshesItsControl)
{
    prefs_.set(TR_KEY_speed_limit_up, size_t{ 10 });
    auto refreshed = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);

    prefs_.set(TR_KEY_speed_limit_up, size_t{ 300 });

    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_speed_limit_up }, refreshed);
}

// e.g. a session poll that reports another client's change while the user types
TEST_F(AppPrefsFormTest, anUncommittedEditKeepsItsControlAndWins)
{
    prefs_.set(TR_KEY_speed_limit_up, size_t{ 10 });
    auto refreshed = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);

    form_->edit(TR_KEY_speed_limit_up, size_t{ 100 });
    prefs_.set(TR_KEY_speed_limit_up, size_t{ 300 });
    EXPECT_TRUE(std::empty(refreshed));

    settle_timer().fire();
    EXPECT_EQ(100U, prefs_.get<size_t>(TR_KEY_speed_limit_up));
    // the control already shows it; any other display of the pref follows
    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_speed_limit_up }, refreshed);
}

TEST_F(AppPrefsFormTest, aCommitRefreshesItsControlsAndTheOnesItGates)
{
    prefs_.set(TR_KEY_alt_speed_time_enabled, false);
    auto refreshed = std::vector<tr_quark>{};
    auto enabled = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);
    record(form_->enabled_changed, enabled);

    form_->edit(TR_KEY_alt_speed_time_enabled, true);

    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_alt_speed_time_enabled }, refreshed);
    auto const expected = std::vector<tr_quark>{ TR_KEY_alt_speed_time_begin,
                                                 TR_KEY_alt_speed_time_end,
                                                 TR_KEY_alt_speed_time_day };
    EXPECT_EQ(expected, enabled);
}

TEST_F(AppPrefsFormTest, aControlIsEnabledIffEachGatingPrefIsTrue)
{
    prefs_.set(TR_KEY_speed_limit_up_enabled, false);
    EXPECT_FALSE(form_->is_enabled(TR_KEY_speed_limit_up));
    EXPECT_TRUE(form_->is_enabled(TR_KEY_speed_limit_up_enabled));
    EXPECT_TRUE(form_->is_enabled(TR_KEY_alt_speed_up));

    auto enabled = std::vector<tr_quark>{};
    record(form_->enabled_changed, enabled);
    prefs_.set(TR_KEY_speed_limit_up_enabled, true);

    EXPECT_TRUE(form_->is_enabled(TR_KEY_speed_limit_up));
    EXPECT_EQ(std::vector<tr_quark>{ TR_KEY_speed_limit_up }, enabled);
}

TEST_F(AppPrefsFormTest, rpcServerControlsNeedASessionWithRpcServerSettings)
{
    prefs_.set(TR_KEY_rpc_enabled, true);
    session_.set_session_type(Session::Type::Embedded);
    EXPECT_TRUE(form_->is_supported(TR_KEY_rpc_enabled));
    EXPECT_TRUE(form_->is_enabled(TR_KEY_rpc_enabled));
    EXPECT_TRUE(form_->is_enabled(TR_KEY_rpc_port));

    auto enabled = std::vector<tr_quark>{};
    record(form_->enabled_changed, enabled);
    session_.set_session_type(Session::Type::Remote);

    EXPECT_FALSE(form_->is_supported(TR_KEY_rpc_enabled));
    EXPECT_FALSE(form_->is_enabled(TR_KEY_rpc_enabled));
    EXPECT_FALSE(form_->is_enabled(TR_KEY_rpc_port));
    EXPECT_TRUE(form_->is_supported(TR_KEY_speed_limit_up_enabled));
    // every gated control, in table order
    auto const expected = std::vector<tr_quark>{
        TR_KEY_inhibit_desktop_hibernation, TR_KEY_rpc_enabled,   TR_KEY_rpc_port,
        TR_KEY_rpc_authentication_required, TR_KEY_rpc_username,  TR_KEY_rpc_password,
        TR_KEY_rpc_whitelist_enabled,       TR_KEY_rpc_whitelist,
    };
    EXPECT_EQ(expected, enabled);
}

// starting minimized is starting as a tray icon alone
TEST_F(AppPrefsFormTest, startMinimizedNeedsTheTrayIcon)
{
    prefs_.set(TR_KEY_start_minimized, true);
    prefs_.set(TR_KEY_show_notification_area_icon, false);
    EXPECT_FALSE(form_->is_enabled(TR_KEY_start_minimized));
    EXPECT_FALSE(starts_minimized(prefs_, true));

    prefs_.set(TR_KEY_show_notification_area_icon, true);
    EXPECT_TRUE(form_->is_enabled(TR_KEY_start_minimized));
    EXPECT_TRUE(starts_minimized(prefs_, false));

    prefs_.set(TR_KEY_start_minimized, false);
    EXPECT_FALSE(starts_minimized(prefs_, false));
    EXPECT_TRUE(starts_minimized(prefs_, true));
}

// keeping the machine awake helps only transfers that run on it
TEST_F(AppPrefsFormTest, inhibitingSleepNeedsTheSessionsTransfersHere)
{
    session_.set_session_type(Session::Type::Embedded);
    EXPECT_TRUE(form_->is_supported(TR_KEY_inhibit_desktop_hibernation));

    session_.set_session_type(Session::Type::Remote);
    EXPECT_FALSE(form_->is_supported(TR_KEY_inhibit_desktop_hibernation));
    EXPECT_FALSE(form_->is_enabled(TR_KEY_inhibit_desktop_hibernation));
}

// starting minimized means starting as a tray icon alone
TEST_F(AppPrefsFormTest, theTrayIconPrefsNeedATray)
{
    EXPECT_TRUE(form_->is_supported(TR_KEY_show_notification_area_icon));
    EXPECT_TRUE(form_->is_supported(TR_KEY_start_minimized));

    auto const trayless = PrefsForm{ prefs_, session_, timer_maker_, false };
    EXPECT_FALSE(trayless.is_supported(TR_KEY_show_notification_area_icon));
    EXPECT_FALSE(trayless.is_supported(TR_KEY_start_minimized));
    EXPECT_TRUE(tr::app::hides_when_unsupported(PrefsForm::control(TR_KEY_start_minimized).gate));
}

TEST_F(AppPrefsFormTest, aPrefWithoutAControlRefreshesNothing)
{
    auto refreshed = std::vector<tr_quark>{};
    auto enabled = std::vector<tr_quark>{};
    record(form_->value_changed, refreshed);
    record(form_->enabled_changed, enabled);

    prefs_.set(TR_KEY_show_toolbar, !prefs_.get<bool>(TR_KEY_show_toolbar));

    EXPECT_TRUE(std::empty(refreshed));
    EXPECT_TRUE(std::empty(enabled));
}

// A gating pref commits at once, so a control's enabled state never waits on an uncommitted edit.
TEST_F(AppPrefsFormTest, everyGatingPrefIsACheckThatCommitsAtOnce)
{
    for (auto const& control : detail::pref_controls()) {
        for (auto const gate : control.enabled_by) {
            if (gate != TR_KEY_NONE) {
                EXPECT_EQ(PrefCommit::Now, PrefsForm::control(gate).commit) << tr_quark_get_string_view(gate);
            }
        }
    }
}

TEST_F(AppPrefsFormTest, everyControlIsListedOnce)
{
    for (auto const& control : detail::pref_controls()) {
        EXPECT_EQ(1, std::ranges::count(detail::pref_controls(), control.key, &PrefControl::key))
            << tr_quark_get_string_view(control.key);
    }
}

TEST_F(AppPrefsFormTest, everyNumberSettlesAndSteps)
{
    for (auto const& control : detail::pref_controls()) {
        if (control.commit == PrefCommit::Settled) {
            EXPECT_LT(control.number.min, control.number.max) << tr_quark_get_string_view(control.key);
            EXPECT_LT(0.0, control.number.step) << tr_quark_get_string_view(control.key);
        }
    }
}

TEST_F(AppPrefsFormTest, seedLimitsOfferTheSharedRangesAndSteps)
{
    auto const& ratio = PrefsForm::control(TR_KEY_seed_ratio_limit).number;
    EXPECT_DOUBLE_EQ(SeedRatioLimitRange.max, ratio.max);
    EXPECT_DOUBLE_EQ(SeedRatioLimitRange.step, ratio.step);
    EXPECT_EQ(2, ratio.decimals);

    auto const& idle = PrefsForm::control(TR_KEY_idle_seeding_limit).number;
    EXPECT_DOUBLE_EQ(SeedIdleLimitRange.min, idle.min);
    EXPECT_DOUBLE_EQ(SeedIdleLimitRange.max, idle.max);
}

TEST_F(AppPrefsFormTest, speedLimitsOfferTheSharedRange)
{
    for (auto const key : SessionPrefs::SpeedLimitKeys) {
        auto const& number = PrefsForm::control(key).number;
        EXPECT_DOUBLE_EQ(SpeedLimitRange.min, number.min) << tr_quark_get_string_view(key);
        EXPECT_DOUBLE_EQ(SpeedLimitRange.max, number.max) << tr_quark_get_string_view(key);
    }
}

TEST_F(AppPrefsFormTest, updatingAListNeedsItOnAndAURL)
{
    for (auto const kind : Session::ListKinds) {
        auto const enabled_key = Session::list_keys(kind).enabled;
        prefs_.set(enabled_key, true);
        EXPECT_TRUE(form_->can_update_list(kind, "https://example.com/list.gz"));
        EXPECT_FALSE(form_->can_update_list(kind, ""));
        EXPECT_FALSE(form_->can_update_list(kind, "example"));

        prefs_.set(enabled_key, false);
        EXPECT_FALSE(form_->can_update_list(kind, "https://example.com/list.gz"));
    }
}

TEST_F(AppPrefsFormTest, anotherListUpdateWaitsForTheSessionsAnswer)
{
    auto answers = std::vector<std::function<void()>>{};
    auto toolkit = TestToolkit{ [&answers](std::function<void()> fn) { answers.push_back(std::move(fn)); } };
    auto prefs = Prefs{};
    auto session = Session{ std::string{}, prefs, toolkit };
    auto timer_maker = FakeTimerMaker{};
    auto form = PrefsForm{ prefs, session, timer_maker };
    prefs.set(TR_KEY_blocklist_enabled, true);
    auto constexpr Url = std::string_view{ "https://example.com/blocklist.gz" };

    form.update_list(Session::ListKind::Blocklist);
    EXPECT_FALSE(form.can_update_list(Session::ListKind::Blocklist, Url));

    for (auto& answer : std::exchange(answers, {})) {
        answer();
    }
    EXPECT_TRUE(form.can_update_list(Session::ListKind::Blocklist, Url));
}

// a port edited mid-test would make its result meaningless
TEST_F(AppPrefsFormTest, aPortTestHoldsThePortUntilItsAnswers)
{
    auto answers = std::vector<std::function<void()>>{};
    auto toolkit = TestToolkit{ [&answers](std::function<void()> fn) { answers.push_back(std::move(fn)); } };
    auto prefs = Prefs{};
    auto session = Session{ std::string{}, prefs, toolkit };
    auto timer_maker = FakeTimerMaker{};
    auto form = PrefsForm{ prefs, session, timer_maker };
    auto keys = std::vector<tr_quark>{};
    record(form.enabled_changed, keys);
    EXPECT_TRUE(form.is_enabled(TR_KEY_peer_port));

    form.test_port();
    EXPECT_FALSE(form.is_enabled(TR_KEY_peer_port));
    EXPECT_EQ(1, std::ranges::count(keys, TR_KEY_peer_port));

    for (auto& answer : std::exchange(answers, {})) {
        answer();
    }
    EXPECT_TRUE(form.is_enabled(TR_KEY_peer_port));
    EXPECT_LE(2, std::ranges::count(keys, TR_KEY_peer_port));
}

// e.g. after the arrows, within the settle time
TEST_F(AppPrefsFormTest, testingThePortCommitsTheChosenPort)
{
    prefs_.set(TR_KEY_peer_port, 51413);
    form_->edit(TR_KEY_peer_port, 51414);

    form_->test_port();

    EXPECT_EQ(51414, prefs_.get<int>(TR_KEY_peer_port));
}

// e.g. after the arrows, within the settle time: the URL names the session's port
TEST_F(AppPrefsFormTest, theWebClientUrlCommitsTheChosenPort)
{
    prefs_.set(TR_KEY_rpc_port, 9091);
    form_->edit(TR_KEY_rpc_port, 9092);

    std::ignore = form_->web_client_url();

    EXPECT_EQ(9092, prefs_.get<int>(TR_KEY_rpc_port));
}

// e.g. after a mnemonic, which leaves focus in the URL field
TEST_F(AppPrefsFormTest, updatingAListCommitsTheTypedURL)
{
    for (auto const kind : Session::ListKinds) {
        auto const url_key = Session::list_keys(kind).url;
        prefs_.set(url_key, std::string{ "https://example.com/old.gz" });
        form_->edit(url_key, std::string{ "https://example.com/new.gz" });

        form_->update_list(kind);

        EXPECT_EQ("https://example.com/new.gz", prefs_.get<std::string>(url_key));
    }
}

// ---

using AppPrefsFormBinderTest = AppPrefsFormTest;

TEST_F(AppPrefsFormBinderTest, showsAPrefNowAndWheneverItChanges)
{
    prefs_.set(TR_KEY_speed_limit_up_enabled, false);
    auto binder = PrefsFormBinder{ *form_ };
    auto shown = std::vector<bool>{};

    binder.show_value<bool>(TR_KEY_speed_limit_up_enabled, [&shown](bool const value) { shown.push_back(value); });
    EXPECT_EQ(std::vector<bool>{ false }, shown);

    prefs_.set(TR_KEY_speed_limit_up_enabled, true);
    EXPECT_EQ((std::vector<bool>{ false, true }), shown);
}

// e.g. a check that emits `toggled` as it is shown the pref
TEST_F(AppPrefsFormBinderTest, dropsTheEditsAWidgetReportsAsItIsShownItsPref)
{
    prefs_.set(TR_KEY_speed_limit_up_enabled, false);
    auto binder = PrefsFormBinder{ *form_ };
    auto echo = true;
    binder.show_value<bool>(TR_KEY_speed_limit_up_enabled, [&binder, &echo](bool const value) {
        if (echo) {
            binder.edit(TR_KEY_speed_limit_up_enabled, !value);
        }
    });

    prefs_.set(TR_KEY_speed_limit_up_enabled, true);
    EXPECT_TRUE(prefs_.get<bool>(TR_KEY_speed_limit_up_enabled));

    echo = false;
    binder.edit(TR_KEY_speed_limit_up_enabled, false);
    EXPECT_FALSE(prefs_.get<bool>(TR_KEY_speed_limit_up_enabled));
}

// showing a value anew can move a field's cursor, or drop digits being typed
TEST_F(AppPrefsFormBinderTest, leavesAWidgetThatAlreadyShowsThePref)
{
    prefs_.set(TR_KEY_speed_limit_up, size_t{ 10 });
    auto binder = PrefsFormBinder{ *form_ };
    auto field = size_t{ 10 };
    auto n_shows = 0;

    binder.show_value<size_t>(
        TR_KEY_speed_limit_up,
        [&field] { return field; },
        [&field, &n_shows](size_t const value) {
            field = value;
            ++n_shows;
        });
    EXPECT_EQ(0, n_shows);

    prefs_.set(TR_KEY_speed_limit_up, size_t{ 20 });
    EXPECT_EQ(1, n_shows);
    EXPECT_EQ(20U, field);
}

TEST_F(AppPrefsFormBinderTest, aControlsStateFollowsItsEnableRule)
{
    prefs_.set(TR_KEY_speed_limit_up_enabled, false);
    auto binder = PrefsFormBinder{ *form_ };
    auto states = std::vector<ControlState>{};

    binder.follow_state(TR_KEY_speed_limit_up, [&states](ControlState const& state) { states.push_back(state); });
    prefs_.set(TR_KEY_speed_limit_up_enabled, true);

    // an ungated control leaves its widget's visibility and tooltip alone
    auto const expected = std::vector<ControlState>{ { .enabled = false }, { .enabled = true } };
    EXPECT_EQ(expected, states);
}

TEST_F(AppPrefsFormBinderTest, aControlWhoseGateHidesItSaysWhetherToShow)
{
    prefs_.set(TR_KEY_show_notification_area_icon, true);
    auto const binder = PrefsFormBinder{ *form_ };
    auto trayless_form = PrefsForm{ prefs_, session_, timer_maker_, false };
    auto const trayless = PrefsFormBinder{ trayless_form };

    EXPECT_EQ((ControlState{ .enabled = true, .visible = true }), binder.state(TR_KEY_start_minimized));
    EXPECT_EQ((ControlState{ .enabled = false, .visible = false }), trayless.state(TR_KEY_start_minimized));
}

TEST_F(AppPrefsFormBinderTest, aControlThatStaysSaysWhichGateIsClosed)
{
    prefs_.set(TR_KEY_rpc_enabled, true);
    session_.set_session_type(Session::Type::Embedded);
    auto binder = PrefsFormBinder{ *form_ };
    auto states = std::vector<ControlState>{};

    binder.follow_state(TR_KEY_rpc_port, [&states](ControlState const& state) { states.push_back(state); });
    session_.set_session_type(Session::Type::Remote);

    auto const expected = std::vector<ControlState>{
        { .enabled = true, .unsupported = PrefGate::None },
        { .enabled = false, .unsupported = PrefGate::RpcServer },
    };
    EXPECT_EQ(expected, states);
}

TEST_F(AppPrefsFormBinderTest, aDestroyedBinderShowsNothing)
{
    auto binder = std::make_unique<PrefsFormBinder>(*form_);
    auto n_shows = 0;
    auto n_follows = 0;
    binder->on_value(TR_KEY_speed_limit_up_enabled, [&n_shows] { ++n_shows; });
    binder->follow_state(TR_KEY_speed_limit_up, [&n_follows](ControlState const& /*state*/) { ++n_follows; });

    binder.reset();
    prefs_.set(TR_KEY_speed_limit_up_enabled, !prefs_.get<bool>(TR_KEY_speed_limit_up_enabled));

    EXPECT_EQ(1, n_shows);
    EXPECT_EQ(1, n_follows);
}

TEST(AppScheduleTimeTest, showsMinutesAsAClockTime)
{
    EXPECT_EQ("00:00", schedule_time_text(0));
    EXPECT_EQ("09:05", schedule_time_text((9 * 60) + 5));
    EXPECT_EQ("23:59", schedule_time_text((23 * 60) + 59));
}

TEST(AppScheduleTimeTest, parsesAClockTime)
{
    EXPECT_EQ(0, parse_schedule_time("00:00"));
    EXPECT_EQ((9 * 60) + 5, parse_schedule_time("9:05"));
    EXPECT_EQ((9 * 60) + 5, parse_schedule_time(" 09:05 "));
    EXPECT_EQ((23 * 60) + 59, parse_schedule_time("23:59"));

    for (
        auto const* const text :
        { "", ":", "24:00", "12:60", "12:5", "123:00", "12:005", "-1:00", "12.30", "ab:cd", "12:30pm" }) {
        EXPECT_FALSE(parse_schedule_time(text)) << text;
    }
}

TEST(AppScheduleTimeTest, everyTimeReadsBackAsItself)
{
    for (
        auto minutes = static_cast<int>(ScheduleTimeRange.min); minutes <= static_cast<int>(ScheduleTimeRange.max); ++minutes) {
        EXPECT_EQ(minutes, parse_schedule_time(schedule_time_text(minutes)));
    }
}

TEST(AppScheduleDayChoicesTest, listsTheGroupsThenTheWeekFromItsFirstDay)
{
    EXPECT_EQ(
        (std::array{ TR_SCHED_ALL,
                     TR_SCHED_WEEKDAY,
                     TR_SCHED_WEEKEND,
                     TR_SCHED_MON,
                     TR_SCHED_TUES,
                     TR_SCHED_WED,
                     TR_SCHED_THURS,
                     TR_SCHED_FRI,
                     TR_SCHED_SAT,
                     TR_SCHED_SUN }),
        schedule_day_choices(1)); // Monday

    EXPECT_EQ(
        (std::array{ TR_SCHED_ALL,
                     TR_SCHED_WEEKDAY,
                     TR_SCHED_WEEKEND,
                     TR_SCHED_SAT,
                     TR_SCHED_SUN,
                     TR_SCHED_MON,
                     TR_SCHED_TUES,
                     TR_SCHED_WED,
                     TR_SCHED_THURS,
                     TR_SCHED_FRI }),
        schedule_day_choices(6)); // Saturday
}

TEST(AppScheduleDayChoicesTest, startsOnMondayForANumberThatIsNoWeekday)
{
    EXPECT_EQ(schedule_day_choices(1), schedule_day_choices(0));
    EXPECT_EQ(schedule_day_choices(1), schedule_day_choices(8));
}

// as Glib::Date::Weekday and Qt::DayOfWeek count them
TEST(AppScheduleDayChoicesTest, isoWeekdayCountsMondayAsOne)
{
    EXPECT_EQ(1, iso_weekday(TR_SCHED_MON));
    EXPECT_EQ(6, iso_weekday(TR_SCHED_SAT));
    EXPECT_EQ(7, iso_weekday(TR_SCHED_SUN));
    EXPECT_EQ(0, iso_weekday(TR_SCHED_WEEKEND));
    EXPECT_EQ(0, iso_weekday(TR_SCHED_ALL));
}

} // namespace
