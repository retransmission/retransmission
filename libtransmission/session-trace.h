// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

// A once-a-second record of what a live session is doing, for profiling on a
// machine where nobody can attach a debugger.
//
// Set $TR_SESSION_TRACE to a file path to turn it on. Unset, each hook costs
// one predictable branch. Rows are tab-separated, the first field names the
// kind of row, and the `#` lines at the top of the file name the fields.
// `t_ms` is CLOCK_MONOTONIC in milliseconds, so rows line up with samples
// from `perf record -k CLOCK_MONOTONIC`.
//
// Torrents and peers appear as numbers only: no address, name or hash is written.
//
// Session thread only, except for enabled() and name_this_thread().

#include <chrono>
#include <cstdint>
#include <iterator> // std::back_inserter
#include <string>
#include <string_view>
#include <typeinfo>

#include <fmt/format.h>

namespace tr::trace
{
using Clock = std::chrono::steady_clock;

// Whether the trace is on. The first call opens the file.
[[nodiscard]] bool enabled() noexcept;

void write(std::string_view rows);

template<typename... Fields>
void add_row(std::string& out, Fields const&... fields)
{
    auto sep = std::string_view{};
    ((fmt::format_to(std::back_inserter(out), "{}{}", sep, fields), sep = "\t"), ...);
    out += '\n';
}

[[nodiscard]] inline int64_t msec(Clock::duration const d) noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
}

[[nodiscard]] inline int64_t t_ms() noexcept
{
    return msec(Clock::now().time_since_epoch());
}

// What the kernel has charged to the calling thread. All -1 where it can't say.
struct ThreadUsage {
    int64_t user_us = -1;
    int64_t sys_us = -1;
    // Times the thread slept, e.g. for a lock, for disk or in poll().
    int64_t voluntary_switches = -1;
    // Times another thread took its core.
    int64_t involuntary_switches = -1;
    // Page faults that read from disk.
    int64_t major_faults = -1;
};

[[nodiscard]] ThreadUsage thread_usage() noexcept;

// Names for callbacks that arrive from a socket. Timers and queued work are
// named by the type of their callable, which tells which function made them.
struct TcpConnect {};
struct TcpRead {};
struct TcpWrite {};
struct TcpAccept {};
struct UdpRead {};
struct RpcRequest {};

// Times one callback from the session thread's event loop. Callbacks of one
// type are summed for the B rows; one that takes SlowCallback or longer gets
// an L row of its own.
class CallbackTimer
{
public:
    static auto constexpr SlowCallback = std::chrono::milliseconds{ 50 };

    explicit CallbackTimer(std::type_info const& type) noexcept
    {
        if (enabled()) {
            type_ = &type;
            usage_ = thread_usage();
            start_ = Clock::now();
        }
    }

    ~CallbackTimer()
    {
        if (type_ != nullptr) {
            finish();
        }
    }

    CallbackTimer(CallbackTimer&&) = delete;
    CallbackTimer(CallbackTimer const&) = delete;
    CallbackTimer& operator=(CallbackTimer&&) = delete;
    CallbackTimer& operator=(CallbackTimer const&) = delete;

private:
    void finish() const noexcept;

    std::type_info const* type_ = nullptr;
    ThreadUsage usage_;
    Clock::time_point start_;
};

// Writes the B rows since the last call and, every ten seconds, an M row.
void write_process_rows();

// Names the calling thread for `perf report --sort comm`, trace or no trace.
// Linux keeps 15 characters.
void name_this_thread(char const* name) noexcept;
} // namespace tr::trace
