// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cerrno> // errno, ENOSPC, ENOSYS
#include <chrono>
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <cstdio> // stderr
#include <cstdlib> // getenv()
#include <cstring> // strlen()
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <event2/event.h>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/error.h>
#include <libtransmission/file-utils.h> // tr_file_read()
#include <libtransmission/file.h> // tr_sys_file_*()
#include <libtransmission/log.h>
#include <libtransmission/macros.h> // TR_PROJ_APPNAME
#include <libtransmission/quark.h>
#include <libtransmission/shared-string.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/utils.h> // tr_lib_init()

using namespace std::literals;

inline std::ostream& operator<<(std::ostream& os, tr_error const& err)
{
    os << err.message() << ' ' << err.code();
    return os;
}

namespace tr::test
{

using file_func_t = std::function<void(std::string_view filename)>;

static void depthFirstWalk(std::string_view const path, file_func_t const& func)
{
    if (auto const info = tr_sys_path_get_info(path); info && info->isFolder()) {
        for (auto const& name : tr_sys_dir_get_files(path, tr_basename_accept_all)) {
            depthFirstWalk(fmt::format("{:s}/{:s}"sv, path, name), func);
        }
    }

    func(path);
}

inline bool waitFor(std::function<bool()> const& test, std::chrono::milliseconds msec)
{
    auto const deadline = std::chrono::steady_clock::now() + msec;

    for (;;) {
        if (test()) {
            return true;
        }

        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }

        std::this_thread::sleep_for(10ms);
    }
}

inline bool waitFor(std::function<bool()> const& test, std::chrono::milliseconds::rep const msec)
{
    return waitFor(test, std::chrono::milliseconds{ msec });
}

inline bool waitFor(
    struct event_base* evb,
    std::function<bool()> const& test,
    std::chrono::milliseconds msec = std::chrono::seconds{ 5 })
{
    auto const deadline = std::chrono::steady_clock::now() + msec;

    for (;;) {
        if (test()) {
            return true;
        }

        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }

        event_base_loop(evb, EVLOOP_ONCE | EVLOOP_NONBLOCK);
    }
}

// Warms the permanent static quark table before reading pool_size()
// so lazy quark initialization does not skew pool-drain assertions.
[[nodiscard]] inline size_t sharedStringPoolBaseline()
{
    (void)tr_quark_get_shared_string(TR_KEY_id);
    return tr::shared_string::pool_size();
}

// Fails a preallocation the way a full disk (`disk_full`) or a
// filesystem without preallocation (`!disk_full`) would.
[[nodiscard]] inline bool failPreallocation(tr_error* const error, bool const disk_full)
{
#ifdef _WIN32
    error->set(disk_full ? ERROR_DISK_FULL : ERROR_NOT_SUPPORTED, "injected preallocation error");
#else
    error->set(disk_full ? ENOSPC : ENOSYS, "injected preallocation error");
#endif
    return false;
}

// Queues the log messages of `level` and above, for tr_logGetQueue(), while it lives.
class LogCapture
{
public:
    explicit LogCapture(tr_log_level const level)
    {
        tr_logSetLevel(level);
        tr_logSetQueueEnabled(true);
        tr_logClearQueue();
    }

    ~LogCapture()
    {
        tr_logSetQueueEnabled(false);
        tr_logClearQueue();
        tr_logSetLevel(old_level_);
    }

    LogCapture(LogCapture const&) = delete;
    LogCapture(LogCapture&&) = delete;
    LogCapture& operator=(LogCapture const&) = delete;
    LogCapture& operator=(LogCapture&&) = delete;

private:
    tr_log_level old_level_ = tr_logGetLevel();
};

class TransmissionTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tr_lib_init();
    }
};

class Sandbox
{
public:
    Sandbox()
        : Sandbox{ getDefaultParentDir() }
    {
    }

    explicit Sandbox(std::string parent_dir)
        : parent_dir_{ std::move(parent_dir) }
        , sandbox_dir_{ createSandbox(parent_dir_, TR_PROJ_APPNAME "-test-XXXXXX") }
    {
    }

    ~Sandbox()
    {
        rimraf(sandbox_dir_);
    }

    Sandbox(Sandbox const&) = delete;
    Sandbox(Sandbox&&) = delete;
    Sandbox& operator=(Sandbox const&) = delete;
    Sandbox& operator=(Sandbox&&) = delete;

    [[nodiscard]] constexpr std::string const& path() const
    {
        return sandbox_dir_;
    }

    [[nodiscard]] static std::string createSandbox(std::string const& parent_dir, std::string const& tmpl)
    {
        auto path = fmt::format("{:s}/{:s}"sv, tr_sys_path_resolve(parent_dir), tmpl);
        tr_sys_dir_create_temp(std::data(path));
        tr_sys_path_native_separators(std::data(path));
        return path;
    }

protected:
    [[nodiscard]] static std::string getDefaultParentDir()
    {
        if (auto* const path = getenv("TMPDIR"); path != nullptr) {
            return path;
        }

        auto error = tr_error{};
        return tr_sys_dir_get_current(&error);
    }

    static void rimraf(std::string const& path, bool verbose = false)
    {
        auto remove = [verbose](std::string_view const filename) {
            if (verbose) {
                std::cerr << "cleanup: removing '" << filename << "'\n";
            }

            tr_sys_path_remove(filename);
        };

        depthFirstWalk(path, remove);
    }

private:
    std::string const parent_dir_;
    std::string const sandbox_dir_;
};

class SandboxedTest : public TransmissionTest
{
protected:
    [[nodiscard]] std::string sandboxDir() const
    {
        return sandbox_.path();
    }

    [[nodiscard]] static auto currentTestName()
    {
        auto const* i = ::testing::UnitTest::GetInstance()->current_test_info();
        auto child = std::string(i->test_suite_name());
        child += '_';
        child += i->name();
        return child;
    }

    static void buildParentDir(std::string_view const path)
    {
        auto const tmperr = errno;

        if (auto const dir = tr_sys_path_dirname(path); !tr_sys_path_exists(dir)) {
            auto error = tr_error{};
            tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0700, &error);
            EXPECT_FALSE(error) << "path[" << path << "] dir[" << dir << "] " << error;
        }

        errno = tmperr;
    }

    static void blockingFileWrite(tr_sys_file_t fd, void const* data, size_t data_len, tr_error* error = nullptr)
    {
        auto local_error = tr_error{};
        if (error == nullptr) {
            error = &local_error;
        }

        uint64_t n_left = data_len;
        auto const* left = static_cast<uint8_t const*>(data);
        while (n_left > 0) {
            uint64_t n = {};
            if (!tr_sys_file_write(fd, left, n_left, &n, error)) {
                fmt::print(stderr, "Error writing file: '{:s}'\n", error->message());
                break;
            }

            left += n;
            n_left -= n;
        }
    }

    static void createTmpfileWithContents(char* tmpl, void const* payload, size_t n)
    {
        auto const tmperr = errno;

        buildParentDir(tmpl);

        auto error = tr_error{};
        auto const fd = tr_sys_file_open_temp(tmpl, &error);
        blockingFileWrite(fd, payload, n, &error);
        tr_sys_file_close(fd, &error);
        if (error) {
            fmt::print(
                "Couldn't create '{path}': {error} ({error_code})\n",
                fmt::arg("path", tmpl),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code()));
        }
        sync();

        errno = tmperr;
    }

    // Makes a file read-only: clears its write bits on POSIX, sets its read-only attribute on Windows.
    static void makeReadOnly(std::string_view const path)
    {
        using std::filesystem::perms;

        auto ec = std::error_code{};
        std::filesystem::permissions(
            std::filesystem::path{ std::u8string{ std::begin(path), std::end(path) } },
            perms::owner_write | perms::group_write | perms::others_write,
            std::filesystem::perm_options::remove,
            ec);
        EXPECT_FALSE(ec) << path << ": " << ec.message();
    }

    // Dates a file `from_now`, which is negative for a time in the past.
    static void setMtime(std::string_view const path, std::chrono::seconds const from_now)
    {
        auto const fs_path = std::filesystem::path{ std::u8string{ std::begin(path), std::end(path) } };
        std::filesystem::last_write_time(fs_path, std::filesystem::file_time_type::clock::now() + from_now);
    }

    static void createFileWithContents(std::string_view path, void const* payload, size_t n)
    {
        auto const tmperr = errno;

        buildParentDir(path);

        auto const fd = tr_sys_file_open(
            tr_pathbuf{ path },
            TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE | TR_SYS_FILE_TRUNCATE,
            0600,
            nullptr);
        blockingFileWrite(fd, payload, n);
        tr_sys_file_close(fd);
        sync();

        errno = tmperr;
    }

    static void createFileWithContents(std::string_view path, std::string_view payload)
    {
        createFileWithContents(path, std::data(payload), std::size(payload));
    }

    static void createFileWithContents(std::string_view path, void const* payload)
    {
        createFileWithContents(path, payload, strlen(static_cast<char const*>(payload)));
    }

    static void expectContents(std::string_view const path, std::string_view const expected)
    {
        auto contents = std::vector<char>{};
        ASSERT_TRUE(tr_file_read(path, contents));
        EXPECT_EQ(expected, (std::string_view{ contents.data(), contents.size() }));
    }

    bool verbose_ = false;

    static void sync()
    {
#ifndef _WIN32
        ::sync();
#endif
    }

private:
    Sandbox sandbox_;
};

} // namespace tr::test
