// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib> // std::getenv, std::free
#include <fstream>
#include <string>
#include <string_view>
#include <typeinfo>
#include <unordered_map>

#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#endif

#ifdef __linux__
#include <pthread.h>
#include <sys/resource.h>
#endif

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <fmt/format.h>

#include "libtransmission/log.h"
#include "libtransmission/session-trace.h"
#include "libtransmission/utils.h" // tr_time()

namespace tr::trace
{
namespace
{
struct Totals {
    // Stands for the type's name after the N row that introduces it.
    size_t id = 0U;
    uint64_t calls = 0U;
    Clock::duration busy = {};
    Clock::duration longest = {};
};

[[nodiscard]] auto& totals()
{
    static auto instance = std::unordered_map<std::type_info const*, Totals>{};
    return instance;
}

[[nodiscard]] std::FILE* open_file()
{
    auto const* const path = std::getenv("TR_SESSION_TRACE");
    if (path == nullptr || *path == '\0') {
        return nullptr;
    }

    auto* const file = std::fopen(path, "w");
    if (file == nullptr) {
        tr_logAddWarn(fmt::format("Couldn't open session trace '{}'", path));
        return nullptr;
    }

    auto header = std::string{};
    add_row(header, "# session-trace", 3, "unix_time", tr_time(), "t_ms", t_ms());
    add_row(header, "#N", "callback", "name");
    add_row(header, "#B", "t_ms", "callback", "calls", "busy_us", "longest_us");
    add_row(
        header,
        "#L",
        "began_t_ms",
        "callback",
        "wall_ms",
        "user_ms",
        "sys_ms",
        "voluntary_switches",
        "involuntary_switches",
        "major_faults");
    add_row(
        header,
        "#M",
        "t_ms",
        "rss_anon_kib",
        "rss_file_kib",
        "swap_kib",
        "rss_peak_kib",
        "data_kib",
        "threads",
        "heap_arena_bytes",
        "heap_mmap_bytes",
        "heap_used_bytes",
        "heap_free_bytes",
        "heap_trimmable_bytes");
    std::fputs(header.c_str(), file);
    std::fflush(file);
    return file;
}

[[nodiscard]] std::FILE* trace_file() noexcept
{
    static auto* const file = open_file();
    return file;
}

[[nodiscard]] std::string demangled(std::type_info const& type)
{
    auto ret = std::string{ type.name() };
#if __has_include(<cxxabi.h>)
    auto status = int{};
    if (auto* const name = abi::__cxa_demangle(type.name(), nullptr, nullptr, &status); name != nullptr) {
        ret = name;
        std::free(name);
    }
#endif
    return ret;
}

[[nodiscard]] auto usec(Clock::duration const d) noexcept
{
    return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
}

[[nodiscard]] Totals& totals_of(std::type_info const& type)
{
    auto [iter, added] = totals().try_emplace(&type);
    if (added) {
        iter->second.id = std::size(totals());
        auto row = std::string{};
        add_row(row, 'N', iter->second.id, demangled(type));
        write(row);
    }
    return iter->second;
}

void write_memory_row()
{
    auto rss_anon = int64_t{ -1 };
    auto rss_file = int64_t{ -1 };
    auto swap = int64_t{ -1 };
    auto rss_peak = int64_t{ -1 };
    auto data = int64_t{ -1 };
    auto threads = int64_t{ -1 };

    auto status = std::ifstream{ "/proc/self/status" };
    for (auto line = std::string{}; std::getline(status, line);) {
        auto const read_if = [&line](std::string_view const key, int64_t& setme) {
            if (line.starts_with(key)) {
                setme = std::strtoll(line.c_str() + std::size(key), nullptr, 10);
            }
        };
        read_if("RssAnon:", rss_anon);
        read_if("RssFile:", rss_file);
        read_if("VmSwap:", swap);
        read_if("VmHWM:", rss_peak);
        read_if("VmData:", data);
        read_if("Threads:", threads);
    }

    auto row = std::string{};
#if defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 33)
    auto const heap = mallinfo2();
    add_row(
        row,
        'M',
        t_ms(),
        rss_anon,
        rss_file,
        swap,
        rss_peak,
        data,
        threads,
        heap.arena,
        heap.hblkhd,
        heap.uordblks,
        heap.fordblks,
        heap.keepcost);
#else
    add_row(row, 'M', t_ms(), rss_anon, rss_file, swap, rss_peak, data, threads, -1, -1, -1, -1, -1);
#endif
    write(row);
}
} // namespace

bool enabled() noexcept
{
    return trace_file() != nullptr;
}

void write(std::string_view const rows)
{
    if (auto* const file = trace_file(); file != nullptr) {
        std::fwrite(std::data(rows), 1U, std::size(rows), file);
        std::fflush(file);
    }
}

ThreadUsage thread_usage() noexcept
{
    auto ret = ThreadUsage{};
#ifdef __linux__
    if (auto usage = rusage{}; getrusage(RUSAGE_THREAD, &usage) == 0) {
        ret.user_us = (int64_t{ usage.ru_utime.tv_sec } * 1000000) + usage.ru_utime.tv_usec;
        ret.sys_us = (int64_t{ usage.ru_stime.tv_sec } * 1000000) + usage.ru_stime.tv_usec;
        ret.voluntary_switches = usage.ru_nvcsw;
        ret.involuntary_switches = usage.ru_nivcsw;
        ret.major_faults = usage.ru_majflt;
    }
#endif
    return ret;
}

void CallbackTimer::finish() const noexcept
{
    auto const took = Clock::now() - start_;
    try {
        auto& sum = totals_of(*type_);
        ++sum.calls;
        sum.busy += took;
        sum.longest = std::max(sum.longest, took);

        if (took >= SlowCallback) {
            auto const usage = thread_usage();
            auto row = std::string{};
            add_row(
                row,
                'L',
                msec(start_.time_since_epoch()),
                sum.id,
                msec(took),
                (usage.user_us - usage_.user_us) / 1000,
                (usage.sys_us - usage_.sys_us) / 1000,
                usage.voluntary_switches - usage_.voluntary_switches,
                usage.involuntary_switches - usage_.involuntary_switches,
                usage.major_faults - usage_.major_faults);
            write(row);
        }
    } catch (...) {
        // The trace must not break the session.
    }
}

void write_process_rows()
{
    if (!enabled()) {
        return;
    }

    auto const now = t_ms();
    auto rows = std::string{};
    for (auto& [type, sum] : totals()) {
        if (sum.calls != 0U) {
            add_row(rows, 'B', now, sum.id, sum.calls, usec(sum.busy), usec(sum.longest));
            sum = { .id = sum.id };
        }
    }
    write(rows);

    static auto constexpr CallsPerMemoryRow = 10U;
    static auto calls = 0U;
    if (calls++ % CallsPerMemoryRow == 0U) {
        write_memory_row();
    }
}

void name_this_thread([[maybe_unused]] char const* const name) noexcept
{
#ifdef __linux__
    pthread_setname_np(pthread_self(), name);
#endif
}
} // namespace tr::trace
