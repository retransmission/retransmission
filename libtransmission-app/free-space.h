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
// A new path or session is asked at once; a stopped session pauses the asking.
class FreeSpace
{
public:
    static constexpr auto Interval = std::chrono::seconds{ 15 };

    enum class Status : uint8_t {
        Idle, // no path to ask about
        Asking, // the session has yet to answer for this path
        Known, // `bytes()` holds the session's last answer
        Failed, // the session couldn't tell, or didn't answer
    };

    // `timer_maker` must outlive this object.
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
    [[nodiscard]] constexpr int64_t bytes() const noexcept
    {
        return status_ == Status::Known ? bytes_ : 0;
    }

    // when `status()` or `bytes()` changes
    sigslot::signal<> changed;

private:
    // goes back to `Asking`, or `Idle` without a path, then asks
    void ask_anew();
    // forgets any request in flight, then asks about `path_` unless it's empty
    void ask();
    // forgets any request in flight and stops the timer
    void cancel();
    void on_answer(std::optional<int64_t> bytes);
    void set_state(Status status, int64_t bytes);

    Session& session_;
    std::unique_ptr<tr::Timer> const timer_;
    std::string path_;
    int64_t bytes_ = 0;
    Status status_ = Status::Idle;

    // replaced by each `cancel()`; a reply whose token has expired is stale
    std::shared_ptr<std::monostate const> request_ = std::make_shared<std::monostate const>();

    sigslot::scoped_connection source_changed_connection_;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace tr::app
