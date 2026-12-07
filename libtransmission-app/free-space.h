// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant> // std::monostate

#include <sigslot/signal.hpp>

#include "libtransmission/timer.h"

namespace tr::app
{

class Session;

// Free space in a folder on the session's machine, asked again `Interval` after each answer.
// A new path, session or reconnect is asked at once; a stopped session pauses the asking.
class FreeSpace
{
public:
    static constexpr auto Interval = std::chrono::seconds{ 15 };

    enum class Status : uint8_t {
        Idle, // no path, or the session is stopped
        Asking, // the session has yet to answer for this path
        Known, // `bytes()` holds the session's last answer
        Failed, // the session couldn't tell, or didn't answer
    };

    // `timer_maker` makes the poll timer here and is not kept.
    FreeSpace(Session& session, tr::TimerMaker& timer_maker);
    ~FreeSpace() = default;
    FreeSpace(FreeSpace&&) = delete;
    FreeSpace(FreeSpace const&) = delete;
    FreeSpace& operator=(FreeSpace&&) = delete;
    FreeSpace& operator=(FreeSpace const&) = delete;

    // An absolute path on the session's machine. Asks about a new one at once.
    void set_path(std::string_view path);

    [[nodiscard]] constexpr std::string const& path() const noexcept
    {
        return path_;
    }

    [[nodiscard]] constexpr Status status() const noexcept
    {
        return status_;
    }

    // the free bytes at `path()` when `Known`, else 0
    [[nodiscard]] constexpr uint64_t bytes() const noexcept
    {
        return status_ == Status::Known ? bytes_ : 0U;
    }

    // when `status()` or `bytes()` changes
    sigslot::signal<> changed;

private:
    // cancels any request in flight, asks when started with a path, and updates state
    void ask_anew();
    // forgets any request in flight, then asks about `path_` when started and non-empty
    void ask();
    // forgets any request in flight, stops the timer, and resets to `Idle`
    void on_stopped();
    // forgets any request in flight and stops the timer
    void cancel();
    void on_answer(std::optional<uint64_t> bytes);
    void set_state(Status status, uint64_t bytes);

    Session& session_;
    std::unique_ptr<tr::Timer> const timer_;
    std::string path_;
    uint64_t bytes_ = 0U;
    Status status_ = Status::Idle;

    // replaced by each `cancel()`; a reply whose token has expired is stale
    std::shared_ptr<std::monostate const> request_ = std::make_shared<std::monostate const>();

    sigslot::scoped_connection source_changed_connection_;
    sigslot::scoped_connection reconnected_connection_;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace tr::app
