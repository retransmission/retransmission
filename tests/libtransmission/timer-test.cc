// This file Copyright (C) 2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstddef> // size_t
#include <functional>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/time.h> // timeval
#endif

#include <event2/event.h>

#include <gtest/gtest.h>

#include <libtransmission/timer.h>
#include <libtransmission/timer-ev.h>
#include <libtransmission/utils-ev.h>

#include "test-fixtures.h"

namespace tr::test
{
namespace
{
// A bare libevent timer that records that it came due, then runs `on_due`.
// Libevent runs due timers of one priority in deadline order, however late its loop wakes.
// A Deadline has EvTimer's priority.
// So checking a timer against a Deadline, unlike against the wall clock,
// ignores any time the OS holds this process off the CPU.
// Start a Deadline meant to precede the timer before starting the timer.
// Start one meant to follow the timer after starting the timer.
// A stall between the calls then only widens the gap.
class Deadline
{
public:
    explicit Deadline(struct event_base* const base, std::function<void()> on_due = {}) noexcept
        : on_due_{ std::move(on_due) }
        , event_{ evhelpers::event_new_pri2(base, -1, 0, &Deadline::onDue, this) }
    {
    }

    void start(std::chrono::milliseconds const interval) noexcept
    {
        using namespace std::chrono;
        auto const secs = duration_cast<seconds>(interval);
        auto tv = timeval{};
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(secs.count());
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>(duration_cast<microseconds>(interval - secs).count());
        evtimer_add(event_.get(), &tv);
        passed_ = false;
    }

    [[nodiscard]] constexpr bool passed() const noexcept
    {
        return passed_;
    }

private:
    static void onDue(evutil_socket_t /*fd*/, short /*events*/, void* const vself) noexcept
    {
        auto* const self = static_cast<Deadline*>(vself);
        self->passed_ = true;
        if (self->on_due_) {
            self->on_due_();
        }
    }

    bool passed_ = false;
    std::function<void()> const on_due_;
    evhelpers::event_unique_ptr const event_;
};

class TimerTest : public TransmissionTest
{
protected:
    // setup + teardown to manage an event_base

    void SetUp() override
    {
        ::testing::Test::SetUp();
        evbase_.reset(event_base_new());
    }

    void TearDown() override
    {
        evbase_.reset();
        ::testing::Test::TearDown();
    }

    static auto constexpr AsMSec = [](auto val) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(val);
    };

    void sleepMsec(std::chrono::milliseconds msec)
    {
        EXPECT_FALSE(waitFor(evbase_.get(), [] { return false; }, msec));
    }

    static void expectTime(
        std::chrono::milliseconds expected,
        std::chrono::milliseconds actual,
        std::chrono::milliseconds allowed_deviation)
    {
        auto const lower_bound = expected - allowed_deviation;
        EXPECT_LT(lower_bound, actual) << "lower_bound:" << lower_bound.count() << " actual:" << actual.count();

        auto const upper_bound = expected + allowed_deviation;
        EXPECT_LT(actual, upper_bound) << "actual:" << actual.count() << " upper_bound:" << upper_bound.count();
    }

    // This checks that `actual` is in the bounds of [expected/2 ... expected*1.5]
    // to confirm that the timer didn't kick too close to the previous or next interval.
    static void expectInterval(std::chrono::milliseconds expected, std::chrono::milliseconds actual)
    {
        expectTime(expected, actual, expected / 2);
    }

    [[nodiscard]] static auto currentTime()
    {
        return std::chrono::steady_clock::now();
    }

    evhelpers::evbase_unique_ptr evbase_;
};
} // namespace

TEST_F(TimerTest, canInstantiate)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);
}

TEST_F(TimerTest, singleShotCallsCallback)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto called = false;
    auto callback = [&called] {
        called = true;
    };
    timer->set_callback(callback);

    static auto constexpr Interval = 100ms;
    timer->start_single_shot(Interval);

    waitFor(evbase_.get(), [&called] { return called; });
    EXPECT_TRUE(called);
}

TEST_F(TimerTest, repeatingCallsCallback)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto called = false;
    auto callback = [&called] {
        called = true;
    };
    timer->set_callback(callback);

    static auto constexpr Interval = 100ms;
    timer->start_repeating(Interval);

    waitFor(evbase_.get(), [&called] { return called; });
    EXPECT_TRUE(called);
}

TEST_F(TimerTest, singleShotHonorsInterval)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    // the kick must come between half an interval and 1.5 intervals
    static auto constexpr Interval = 100ms;
    auto early = Deadline{ evbase_.get() };
    auto late = Deadline{ evbase_.get() };
    auto called = false;
    auto callback = [&called, &early, &late] {
        called = true;
        EXPECT_TRUE(early.passed());
        EXPECT_FALSE(late.passed());
    };
    timer->set_callback(callback);

    // run a single-shot timer
    early.start(Interval / 2);
    timer->start_single_shot(Interval);
    late.start(Interval * 3 / 2);
    EXPECT_FALSE(timer->is_repeating());
    EXPECT_EQ(Interval, timer->interval());
    waitFor(evbase_.get(), [&called] { return called; });
    EXPECT_TRUE(called);
}

TEST_F(TimerTest, repeatingHonorsInterval)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    // each kick must come within 1.5 intervals of the one before it,
    // and the last kick must come after half of the loops' total interval
    static auto constexpr Interval = 100ms;
    static auto constexpr DesiredLoops = 3;
    auto early = Deadline{ evbase_.get() };
    auto late = Deadline{ evbase_.get() };
    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls, &early, &late] {
        ++n_calls;
        EXPECT_FALSE(late.passed()) << "kick " << n_calls;
        late.start(Interval * 3 / 2);
        if (n_calls == DesiredLoops) {
            EXPECT_TRUE(early.passed());
        }
    };
    timer->set_callback(callback);

    // start a repeating timer
    early.start(Interval * DesiredLoops / 2);
    timer->start_repeating(Interval);
    late.start(Interval * 3 / 2);
    EXPECT_TRUE(timer->is_repeating());
    EXPECT_EQ(Interval, timer->interval());
    waitFor(evbase_.get(), [&n_calls] { return n_calls >= DesiredLoops; });

    // confirm that it kicked the right number of times
    EXPECT_EQ(DesiredLoops, n_calls);
}

// TODO(ckerr): flaky test should be fixed instead of disabled
TEST_F(TimerTest, DISABLED_restartWithDifferentInterval)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls] {
        ++n_calls;
    };
    timer->set_callback(callback);

    auto const test = [this, &n_calls, &timer](auto interval) {
        auto const next = n_calls + 1;
        auto const begin_time = currentTime();
        timer->start_single_shot(interval);
        waitFor(evbase_.get(), [&n_calls, next] { return n_calls >= next; });
        auto const end_time = currentTime();

        expectInterval(interval, AsMSec(end_time - begin_time));
    };

    test(200ms);
    test(400ms);
    test(200ms);
}

// TODO(ckerr): flaky test should be fixed instead of disabled
TEST_F(TimerTest, DISABLED_restartWithSameInterval)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls] {
        ++n_calls;
    };
    timer->set_callback(callback);

    auto const test = [this, &n_calls, &timer](auto interval) {
        auto const next = n_calls + 1;
        auto const begin_time = currentTime();
        timer->start_single_shot(interval);
        waitFor(evbase_.get(), [&n_calls, next] { return n_calls >= next; });
        auto const end_time = currentTime();

        expectInterval(interval, AsMSec(end_time - begin_time));
    };

    test(timer->interval());
    test(timer->interval());
    test(timer->interval());
}

// TODO(ckerr): flaky test should be fixed instead of disabled
TEST_F(TimerTest, DISABLED_repeatingThenSingleShot)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls] {
        ++n_calls;
    };
    timer->set_callback(callback);

    // start a repeating timer and confirm that it's running
    auto begin_time = currentTime();
    static auto constexpr RepeatingInterval = 100ms;
    static auto constexpr DesiredLoops = 2;
    timer->start_repeating(RepeatingInterval);
    EXPECT_EQ(RepeatingInterval, timer->interval());
    EXPECT_TRUE(timer->is_repeating());
    waitFor(evbase_.get(), [&n_calls] { return n_calls >= DesiredLoops; });
    auto end_time = currentTime();
    expectTime(RepeatingInterval * DesiredLoops, AsMSec(end_time - begin_time), RepeatingInterval / 2);

    // now restart it as a single shot
    auto const baseline = n_calls;
    begin_time = currentTime();
    static auto constexpr SingleShotInterval = 200ms;
    timer->start_single_shot(SingleShotInterval);
    EXPECT_EQ(SingleShotInterval, timer->interval());
    EXPECT_FALSE(timer->is_repeating());
    waitFor(evbase_.get(), [&n_calls] { return n_calls >= DesiredLoops + 1; });
    end_time = currentTime();

    // confirm that the single shot interval was honored
    expectInterval(SingleShotInterval, AsMSec(end_time - begin_time));

    // confirm that the timer only kicks once, since it was converted into single-shot
    sleepMsec(SingleShotInterval * 3);
    EXPECT_EQ(baseline + 1, n_calls);
}

// TODO(ckerr): flaky test should be fixed instead of disabled
TEST_F(TimerTest, DISABLED_singleShotStop)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls] {
        ++n_calls;
    };
    timer->set_callback(callback);

    // start a single-shot timer
    static auto constexpr Interval = 200ms;
    timer->start_single_shot(Interval);
    EXPECT_EQ(Interval, timer->interval());
    EXPECT_FALSE(timer->is_repeating());

    // wait half the interval, then stop the timer
    sleepMsec(Interval / 2);
    EXPECT_EQ(0U, n_calls);
    timer->stop();

    // wait until the timer has gone past.
    // since we stopped it, callback should not have been called.
    sleepMsec(Interval);
    EXPECT_EQ(0U, n_calls);
}

TEST_F(TimerTest, repeatingStop)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls] {
        ++n_calls;
    };
    timer->set_callback(callback);

    // start a repeating timer, and stop it halfway through its interval
    static auto constexpr Interval = 200ms;
    auto halfway = Deadline{ evbase_.get(), [&timer] { timer->stop(); } };
    auto past = Deadline{ evbase_.get() };
    halfway.start(Interval / 2);
    timer->start_repeating(Interval);
    past.start(Interval * 3 / 2);
    EXPECT_EQ(Interval, timer->interval());
    EXPECT_TRUE(timer->is_repeating());

    // wait until the timer has gone past.
    // since we stopped it, callback should not have been called.
    EXPECT_TRUE(waitFor(evbase_.get(), [&past] { return past.passed(); }));
    EXPECT_EQ(0U, n_calls);
}

TEST_F(TimerTest, destroyedTimersStop)
{
    auto timer_maker = EvTimerMaker{ evbase_.get() };
    auto timer = timer_maker.create();
    EXPECT_TRUE(timer);

    auto n_calls = size_t{ 0U };
    auto callback = [&n_calls] {
        ++n_calls;
    };
    timer->set_callback(callback);

    // start a repeating timer, and destroy it halfway through its interval
    static auto constexpr Interval = 200ms;
    auto halfway = Deadline{ evbase_.get(), [&timer] { timer.reset(); } };
    auto past = Deadline{ evbase_.get() };
    halfway.start(Interval / 2);
    timer->start_repeating(Interval);
    past.start(Interval * 3 / 2);
    EXPECT_EQ(Interval, timer->interval());
    EXPECT_TRUE(timer->is_repeating());

    // wait until the timer has gone past.
    // since we destroyed it, callback should not have been called.
    EXPECT_TRUE(waitFor(evbase_.get(), [&past] { return past.passed(); }));
    EXPECT_EQ(0U, n_calls);
}

} // namespace tr::test
