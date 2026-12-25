// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef> // size_t, ptrdiff_t
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/toolkit.h"

#include "../libtransmission/fake-timer.h"
#include "test-fixtures.h"

// Settings that keep an embedded session off the network. That includes
// its public-address lookup, which a closing session would wait on.
[[nodiscard]] inline tr::Settings offline_settings(std::string_view const download_dir)
{
    auto settings = tr_sessionGetDefaultSettings();
    for (auto const key : { TR_KEY_dht_enabled, TR_KEY_lpd_enabled, TR_KEY_port_forwarding_enabled, TR_KEY_utp_enabled }) {
        settings.insert_or_assign(key, false);
    }
    settings.insert_or_assign(TR_KEY_ip_endpoints_ipv4, tr_variant::Vector{});
    settings.insert_or_assign(TR_KEY_ip_endpoints_ipv6, tr_variant::Vector{});
    settings.insert_or_assign(TR_KEY_download_dir, download_dir);
    return settings;
}

// A `SandboxedTest` with an embedded `tr_session` in the sandbox, kept off the network.
class EmbeddedSessionTest : public SandboxedTest
{
protected:
    void SetUp() override
    {
        core_ = tr_sessionInit(sandbox_dir(), false, offline_settings(sandbox_dir()));
    }

    void TearDown() override
    {
        tr_sessionClose(core_, 0.5);
        core_ = nullptr;
    }

    tr_session* core_ = nullptr;
};

// Stands in for the toolkit's UI thread. RpcClient marshals every response and
// signal through this hook; the test drives it like an event loop from the main
// thread, so continuations run where a real toolkit would run them.
// Declare it before the RpcClient that uses its marshaler: a late embedded reply
// calls the marshaler from the session thread and must find the loop alive.
// The destructor drops queued closures unrun.
class UiLoop
{
public:
    [[nodiscard]] tr::app::RpcClient::UiThreadFunc marshaler()
    {
        return [this](std::function<void()> fn) {
            auto const lock = std::scoped_lock{ mutex_ };
            queue_.push_back(std::move(fn));
            ++n_queued_;
            cv_.notify_one();
        };
    }

    // How many closures the marshaler has queued, run or not. A reply that reaches
    // no caller still queues one, so a test can wait for it to land.
    [[nodiscard]] size_t n_queued() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return n_queued_;
    }

    // Runs one queued closure, waiting up to `wait` for one to arrive. Returns whether one ran.
    bool pump_one(std::chrono::milliseconds const wait = std::chrono::milliseconds{ 10 })
    {
        auto fn = std::function<void()>{};
        {
            auto lock = std::unique_lock{ mutex_ };
            cv_.wait_for(lock, wait, [this] { return !queue_.empty(); });
            if (queue_.empty()) {
                return false;
            }
            fn = std::move(queue_.front());
            queue_.pop_front();
        }

        fn();
        return true;
    }

    // Waits until `n` closures are queued. Returns false if `timeout` passes first.
    [[nodiscard]] bool wait_for_queued(size_t const n, std::chrono::milliseconds const timeout = std::chrono::seconds{ 10 })
    {
        auto lock = std::unique_lock{ mutex_ };
        return cv_.wait_for(lock, timeout, [this, n] { return std::size(queue_) >= n; });
    }

    // Runs the closure queued at `index`, so a test can deliver replies out of order.
    void pump_at(size_t const index)
    {
        auto fn = std::function<void()>{};
        {
            auto const lock = std::scoped_lock{ mutex_ };
            fn = std::move(queue_.at(index));
            queue_.erase(std::begin(queue_) + static_cast<std::ptrdiff_t>(index));
        }

        fn();
    }

    // Pumps until `pred` holds. Returns false if `timeout` passes first.
    template<typename Pred>
    [[nodiscard]] bool pump_until(Pred pred, std::chrono::milliseconds const timeout = std::chrono::seconds{ 10 })
    {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            pump_one();
        }
        return true;
    }

    // Pumps until `fut` is ready, then returns its value. Throws if that takes too long.
    template<typename T>
    [[nodiscard]] T pump_until_ready(std::future<T>& fut)
    {
        if (!pump_until([&fut] { return fut.wait_for(std::chrono::seconds{}) == std::future_status::ready; })) {
            throw std::runtime_error{ "timed out waiting for RPC response" };
        }
        return fut.get();
    }

    // Pumps whatever arrives for `quiet`. Returns true if nothing did.
    [[nodiscard]] bool quiet_for(std::chrono::milliseconds const quiet)
    {
        auto const deadline = std::chrono::steady_clock::now() + quiet;
        auto ran = false;
        for (auto now = std::chrono::steady_clock::now(); now < deadline; now = std::chrono::steady_clock::now()) {
            if (pump_one(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now))) {
                ran = true;
            }
        }
        return !ran;
    }

    // Pumps until nothing arrives for `quiet`: every reply has landed, including
    // the replies to the requests earlier replies sent.
    void drain(std::chrono::milliseconds const quiet = std::chrono::milliseconds{ 50 })
    {
        while (!quiet_for(quiet)) {
        }
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    size_t n_queued_ = 0U;
};

// Sends `method` with no params; the future holds its reply.
[[nodiscard]] inline std::future<tr::app::RpcResponse> exec_async(tr::app::RpcClient& client, tr_quark const method)
{
    auto promise = std::make_shared<std::promise<tr::app::RpcResponse>>();
    auto fut = promise->get_future();
    client.exec(method, static_cast<tr_variant*>(nullptr), [promise](tr::app::RpcResponse response) {
        promise->set_value(std::move(response));
    });
    return fut;
}

// Sends `method` and pumps `loop` until its reply lands, so every reply queued
// before it has landed too. Throws if that takes too long.
[[nodiscard]] inline tr::app::RpcResponse exec_and_wait(tr::app::RpcClient& client, UiLoop& loop, tr_quark const method)
{
    auto fut = exec_async(client, method);
    return loop.pump_until_ready(fut);
}

// A test's toolkit: `run_on_ui_thread` is its UI thread, a timer fires only when the test fires it,
// no directory can be monitored, and the trash refuses, so a removed file is deleted.
class TestToolkit : public tr::app::Toolkit
{
public:
    explicit TestToolkit(tr::app::RpcClient::UiThreadFunc run_on_ui_thread = {})
        : run_on_ui_thread_{ std::move(run_on_ui_thread) }
    {
    }

    void run_on_ui_thread(std::function<void()> fn) override
    {
        if (run_on_ui_thread_) {
            run_on_ui_thread_(std::move(fn));
        }
    }

    [[nodiscard]] tr::test::FakeTimerMaker& timer_maker() noexcept override
    {
        return timer_maker_;
    }

    [[nodiscard]] std::unique_ptr<tr::app::DirMonitor> monitor_dir(
        std::string_view /*dirname*/,
        std::function<void()> /*on_change*/) override
    {
        return {};
    }

    [[nodiscard]] bool trash(std::string_view /*path*/, std::string& why) override
    {
        why = "no trash can in tests";
        return false;
    }

private:
    tr::app::RpcClient::UiThreadFunc const run_on_ui_thread_;
    tr::test::FakeTimerMaker timer_maker_;
};

// A Session whose type a test sets, as a live session learns it from the server,
// and whose client a test may drive. Its `shut_down()` leaves the test's process alone.
class TypedSession : public tr::app::Session
{
public:
    using tr::app::Session::rpc;
    using tr::app::Session::Session;
    using tr::app::Session::set_session_type;

protected:
    void exit_if_shutdown_hangs() noexcept override
    {
    }
};

// A Session with the toolkit and prefs it needs, declared in the order their
// lifetimes require: the loop outlives the Session's client, whose late replies call
// its marshaler, and the toolkit and prefs outlive the Session, which refers to both.
// A fixture derives from it so its tests name the members directly.
template<typename SessionT = TypedSession>
struct SessionUnderTest {
    explicit SessionUnderTest(std::string config_dir = {})
        : session_{ std::move(config_dir), prefs_, toolkit_ }
    {
    }

    UiLoop loop_;
    TestToolkit toolkit_{ loop_.marshaler() };
    tr::app::Prefs prefs_;
    SessionT session_;
    tr::app::RpcClient& rpc_ = session_.rpc();
};

// A Session whose client talks to an embedded `tr_session`, its replies pumped through `loop_`.
// Teardown lands every outstanding reply before the client and then the session go away.
template<typename SessionT = TypedSession>
class EmbeddedRpcSessionTest
    : public EmbeddedSessionTest
    , public SessionUnderTest<SessionT>
{
protected:
    void SetUp() override
    {
        EmbeddedSessionTest::SetUp();
        this->rpc_.start(core_);
    }

    void TearDown() override
    {
        this->loop_.drain();
        this->rpc_.stop();
        EmbeddedSessionTest::TearDown();
    }
};
