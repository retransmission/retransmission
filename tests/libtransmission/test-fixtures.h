// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm>
#include <array>
#include <cerrno> // errno, ENOSPC, ENOSYS
#include <chrono>
#include <condition_variable>
#include <cstdlib> // getenv()
#include <cstring> // strlen()
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <mutex> // std::once_flag()
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#ifndef _WIN32
#include <net/if.h> // if_nametoindex()
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <event2/event.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/transmission.h>

#include <libtransmission/crypto-utils.h> // tr_base64_decode()
#include <libtransmission/env.h> // tr_env_key_exists()
#include <libtransmission/error.h>
#include <libtransmission/file-utils.h> // tr_file_read()
#include <libtransmission/file.h> // tr_sys_file_*()
#include <libtransmission/local-data.h>
#include <libtransmission/macros.h>
#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/utils.h> // tr_num_parse()
#include <libtransmission/variant.h>

using namespace std::literals;

inline std::ostream& operator<<(std::ostream& os, tr_error const& err)
{
    os << err.message() << ' ' << err.code();
    return os;
}

namespace tr::test
{

// the loopback interface's name, for tests that bind sockets to an interface
#ifdef __linux__
inline constexpr auto LoopbackInterface = "lo"sv;
#else
inline constexpr auto LoopbackInterface = "lo0"sv;
#endif

// a network interface other than loopback, for tests that bind to two interfaces,
// or nullopt when the host has none
[[nodiscard]] inline std::optional<std::string> otherInterface()
{
    auto const interfaces = tr_net_interfaces();
    auto const other = std::ranges::find_if(interfaces, [](auto const& iface) { return iface.name != LoopbackInterface; });
    return other != std::end(interfaces) ? std::optional{ other->name } : std::nullopt;
}

// the index of the interface the kernel has `sock` bound to, 0 when it has none,
// or nullopt when the kernel can't report it
[[nodiscard]] inline std::optional<unsigned> readBoundInterfaceIndex(
    [[maybe_unused]] tr_socket_t const sock,
    [[maybe_unused]] tr_address_type const type)
{
#if defined(__linux__)
    auto name = std::array<char, IF_NAMESIZE>{};
    auto len = static_cast<socklen_t>(std::size(name));
    if (getsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, std::data(name), &len) != 0) {
        return {};
    }
    return name[0] == '\0' ? 0U : if_nametoindex(std::data(name));
#elif defined(__APPLE__)
    auto index = int{};
    auto len = static_cast<socklen_t>(sizeof(index));
    auto const level = type == TR_AF_INET ? IPPROTO_IP : IPPROTO_IPV6;
    auto const option = type == TR_AF_INET ? IP_BOUND_IF : IPV6_BOUND_IF;
    if (getsockopt(sock, level, option, &index, &len) != 0) {
        return {};
    }
    return static_cast<unsigned>(index);
#else
    return {};
#endif
}

// the index of the interface the kernel has `sock` bound to, or 0 when it has none
[[nodiscard]] inline unsigned boundInterfaceIndex(tr_socket_t const sock, tr_address_type const type)
{
    return readBoundInterfaceIndex(sock, type).value_or(0U);
}

// false where the kernel binds sockets to an interface but can't report it,
// as under qemu-user, which runs the cross-architecture CI jobs.
// The probe socket must be bound: qemu-user reads back an unbound socket but fails on a bound one.
[[nodiscard]] inline bool canReadBoundInterface()
{
    auto const sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (!is_valid_socket(sock)) {
        return false;
    }
    auto const can_read = tr_netSetSocketInterface(sock, TR_AF_INET, LoopbackInterface) &&
        readBoundInterfaceIndex(sock, TR_AF_INET).has_value();
    tr_net_close_socket(sock);
    return can_read;
}

// A port free for both TCP and UDP on IPv4, or 0 when none is found.
// Tests use it where the default port may be held by another program, such as a running Transmission.
[[nodiscard]] inline uint16_t freePort()
{
    for (int attempt = 0; attempt < 10; ++attempt) {
        auto const tcp = socket(PF_INET, SOCK_STREAM, 0);
        auto const udp = socket(PF_INET, SOCK_DGRAM, 0);
        auto sin = sockaddr_in{};
        sin.sin_family = AF_INET;
        auto len = static_cast<socklen_t>(sizeof(sin));
        auto* const addr = reinterpret_cast<sockaddr*>(&sin);
        auto const ok = is_valid_socket(tcp) && is_valid_socket(udp) && bind(tcp, addr, len) == 0 &&
            getsockname(tcp, addr, &len) == 0 && bind(udp, addr, len) == 0;
        tr_net_close_socket(tcp);
        tr_net_close_socket(udp);
        if (ok) {
            return ntohs(sin.sin_port);
        }
    }
    return 0U;
}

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

// The number that all of `str` spells, if it spells one.
[[nodiscard]] inline std::optional<uint32_t> parseUint32(std::string_view const str)
{
    auto rest = std::string_view{};
    auto const value = tr_num_parse<uint32_t>(str, &rest);
    return std::empty(rest) ? value : std::nullopt;
}

// On a tr::LocalData started threadless, does the disk work waiting on
// the threads of `which`, then delivers its callbacks. What those enqueue
// waits for the next call.
inline void runThreadlessDiskIo(tr::LocalData& local_data, tr::detail::DiskThread const which = tr::detail::DiskThread::Any)
{
    while (tr::detail::step(local_data, which)) {
    }
    tr::detail::deliver(local_data);
}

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

class SessionTest : public SandboxedTest
{
private:
    std::optional<tr::Settings> settings_;

    [[nodiscard]] tr_session* sessionInit(tr::Settings& settings)
    {
        // download dir
        auto key = TR_KEY_download_dir;
        auto val = settings.value_if<std::string_view>(key).value_or("Downloads"sv);
        auto const download_dir = tr_pathbuf{ sandboxDir(), '/', val };
        tr_sys_dir_create(download_dir, TR_SYS_DIR_CREATE_PARENTS, 0700);
        settings.insert_or_assign(key, download_dir.sv());

        // incomplete dir
        key = TR_KEY_incomplete_dir;
        val = settings.value_if<std::string_view>(key).value_or("Incomplete"sv);
        auto const incomplete_dir = tr_pathbuf{ sandboxDir(), '/', val };
        settings.insert_or_assign(key, incomplete_dir.sv());

        // blocklists
        tr_sys_dir_create(tr_pathbuf{ sandboxDir(), "/blocklists" }, TR_SYS_DIR_CREATE_PARENTS, 0700);

        applyQuietDefaults(settings);

        return tr_sessionInit(sandboxDir(), !verbose_, settings, session_remove_func_);
    }

protected:
    // what tr_sessionInit() gets as its remove func; a subclass sets it before SessionTest::SetUp() runs
    tr_torrent_remove_func session_remove_func_;

    enum class ZeroTorrentState : uint8_t { NoFiles, Partial, Complete };

    [[nodiscard]] tr_peerMgr* peerManager() const noexcept
    {
        return session_->peer_mgr_.get();
    }

    [[nodiscard]] tr_rpc_server* rpcServer() const noexcept
    {
        return session_->rpc_server_.get();
    }

    // Whether a request refill is waiting for finished disk writes. Session thread only.
    [[nodiscard]] bool requestsDeferred() const noexcept
    {
        return session_->requests_deferred_;
    }

    void clearDeferredRequests() noexcept
    {
        session_->requests_deferred_ = false;
    }

    // What a finished disk write does. Session thread only.
    void resumeDeferredRequests()
    {
        session_->resume_deferred_requests();
    }

    [[nodiscard]] virtual tr_torrent* createTorrentAndWaitForVerifyDone(tr_torrent_builder* builder)
    {
        auto const n_before = verifiedCount();
        auto* const tor = tr_torrentNew(builder, nullptr);
        EXPECT_NE(nullptr, tor);
        if (tor != nullptr) {
            std::ignore = waitForVerify(tor, n_before);
        }
        return tor;
    }

    [[nodiscard]] tr_torrent* zeroTorrentInit(ZeroTorrentState state)
    {
        // 1048576 files-filled-with-zeroes/1048576
        //    4096 files-filled-with-zeroes/4096
        //     512 files-filled-with-zeroes/512
        static auto constexpr BencBase64 =
            "ZDg6YW5ub3VuY2UzMTpodHRwOi8vd3d3LmV4YW1wbGUuY29tL2Fubm91bmNlMTA6Y3JlYXRlZCBi"
            "eTI1OlRyYW5zbWlzc2lvbi8yLjYxICgxMzQwNykxMzpjcmVhdGlvbiBkYXRlaTEzNTg3MDQwNzVl"
            "ODplbmNvZGluZzU6VVRGLTg0OmluZm9kNTpmaWxlc2xkNjpsZW5ndGhpMTA0ODU3NmU0OnBhdGhs"
            "NzoxMDQ4NTc2ZWVkNjpsZW5ndGhpNDA5NmU0OnBhdGhsNDo0MDk2ZWVkNjpsZW5ndGhpNTEyZTQ6"
            "cGF0aGwzOjUxMmVlZTQ6bmFtZTI0OmZpbGVzLWZpbGxlZC13aXRoLXplcm9lczEyOnBpZWNlIGxl"
            "bmd0aGkzMjc2OGU2OnBpZWNlczY2MDpRiEMYSbRhMVL9e9umo/8KT9ZCS1GIQxhJtGExUv1726aj"
            "/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9umo/8KT9ZCS1GIQxhJtGExUv17"
            "26aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9umo/8KT9ZCS1GIQxhJtGEx"
            "Uv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9umo/8KT9ZCS1GIQxhJ"
            "tGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9umo/8KT9ZCS1GI"
            "QxhJtGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9umo/8KT9ZC"
            "S1GIQxhJtGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9umo/8K"
            "T9ZCS1GIQxhJtGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9e9um"
            "o/8KT9ZCS1GIQxhJtGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRhMVL9"
            "e9umo/8KT9ZCS1GIQxhJtGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMYSbRh"
            "MVL9e9umo/8KT9ZCS1GIQxhJtGExUv1726aj/wpP1kJLUYhDGEm0YTFS/XvbpqP/Ck/WQktRiEMY"
            "SbRhMVL9e9umo/8KT9ZCS1GIQxhJtGExUv1726aj/wpP1kJLOlf5A+Tz30nMBVuNM2hpV3wg/103"
            "OnByaXZhdGVpMGVlZQ==";

        // create the torrent builder
        auto const benc = tr_base64_decode(BencBase64);
        EXPECT_LT(0U, std::size(benc));
        auto builder = tr_torrent_builder{ session_ };
        auto error = tr_error{};
        EXPECT_TRUE(builder.set_metainfo(std::string_view{ std::data(benc), std::size(benc) }, &error));
        EXPECT_FALSE(error) << error;
        builder.set_paused(true);

        // maybe create the files
        if (state != ZeroTorrentState::NoFiles) {
            auto const* const metainfo = &builder.metainfo();
            for (tr_file_index_t i = 0, n = metainfo->file_count(); i < n; ++i) {
                auto const base = state == ZeroTorrentState::Partial && tr_sessionIsIncompleteDirEnabled(session_) ?
                    tr_sessionGetIncompleteDir(session_) :
                    tr_sessionGetDownloadDir(session_);
                auto const& subpath = metainfo->file_subpath(i);
                auto const partial = state == ZeroTorrentState::Partial && i == 0;
                auto const suffix = std::string_view{ partial ? ".part" : "" };
                auto const filename = tr_pathbuf{ base, '/', subpath, suffix };

                tr_sys_dir_create(tr_sys_path_dirname(filename), TR_SYS_DIR_CREATE_PARENTS, 0700);

                auto fd = tr_sys_file_open(filename, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE | TR_SYS_FILE_TRUNCATE, 0600);
                auto const file_size = metainfo->file_size(i);
                static auto constexpr BlockSize = uint64_t{ 524288U };
                auto buf = std::vector<char>(BlockSize);
                for (uint64_t j = 0; j < file_size;) {
                    auto const piece_0_size = metainfo->piece_size(0U);
                    auto const is_one = partial && j < piece_0_size;
                    auto const n_write = std::min(BlockSize, (is_one ? piece_0_size : file_size) - j);
                    auto const ch = is_one ? '\1' : '\0';
                    std::fill_n(std::begin(buf), n_write, ch);
                    tr_sys_file_write(fd, std::data(buf), n_write, nullptr);
                    j += n_write;
                }

                tr_sys_file_close(fd);
                sync();
            }
        }

        return createTorrentAndWaitForVerifyDone(&builder);
    }

    [[nodiscard]] tr_torrent* zeroTorrentMagnetInit()
    {
        static auto constexpr V1Hash = "fa5794674a18241bec985ddc3390e3cb171345e4";

        auto builder = tr_torrent_builder{ session_ };
        builder.set_metainfo_from_magnet_link(V1Hash);
        builder.set_paused(true);

        auto* const tor = tr_torrentNew(&builder, nullptr);
        EXPECT_NE(nullptr, tor);
        return tor;
    }

    [[nodiscard]] tr_torrent* torrentInitFromFile(std::string_view filename)
    {
        auto builder = tr_torrent_builder{ session_ };

        auto const path = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, '/', filename };
        EXPECT_TRUE(builder.set_metainfo_from_file(path));

        return createTorrentAndWaitForVerifyDone(&builder);
    }

    // True once `tor`'s verify has finished.
    bool blockingTorrentVerify(tr_torrent* tor)
    {
        EXPECT_NE(nullptr, tor->session);
        EXPECT_FALSE(tor->session->am_in_session_thread());

        auto const n_before = verifiedCount();
        tr_torrentVerify(tor);
        return waitForVerify(tor, n_before);
    }

    // How many verifies have finished, for waitForVerify() to wait past.
    [[nodiscard]] size_t verifiedCount()
    {
        auto const lock = std::scoped_lock{ verified_mutex_ };
        return std::size(verified_);
    }

    // Waits for `tor`'s verify to finish, after the first `n_before`.
    [[nodiscard]] bool waitForVerify(tr_torrent const* const tor, size_t const n_before)
    {
        auto lock = std::unique_lock{ verified_mutex_ };
        return verified_cv_.wait_for(lock, 20s, [this, tor_id = tor->id(), n_before] {
            return std::size(verified_) > n_before && verified_.back() == tor_id;
        });
    }

    // True if `tor` finished a verify after the first `n_before`.
    [[nodiscard]] bool wasVerified(tr_torrent const* const tor, size_t const n_before)
    {
        auto const lock = std::scoped_lock{ verified_mutex_ };
        auto const after = std::views::drop(verified_, n_before);
        return std::ranges::find(after, tor->id()) != std::ranges::end(after);
    }

    // Runs `func` on the session thread and waits for it to finish and returns the result.
    template<typename Func>
    [[nodiscard]] auto blockingRunInSessionThread(Func&& func, std::chrono::milliseconds const msec = 5s)
    {
        using Result = decltype(func());

        auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<Func>(func));
        auto future = task->get_future();
        session_->run_in_session_thread([task] { (*task)(); });
        auto const status = future.wait_for(msec);
        EXPECT_EQ(status, std::future_status::ready);
        if (status != std::future_status::ready) {
            return Result();
        }
        return future.get();
    }

    template<typename Func>
    [[nodiscard]] auto blockingRunInSessionThread(Func&& func, std::chrono::milliseconds::rep const msec)
    {
        return blockingRunInSessionThread(std::forward<Func>(func), std::chrono::milliseconds{ msec });
    }

    // the UDP core's IPv4 socket, read on the session thread
    [[nodiscard]] tr_socket_t udpSocket4()
    {
        return blockingRunInSessionThread(
            [this] { return session_->udp_core_ ? session_->udp_core_->socket4() : TR_BAD_SOCKET; });
    }

    // the IPv4 peer listening socket, read on the session thread
    [[nodiscard]] tr_socket_t listeningSocket4()
    {
        return blockingRunInSessionThread(
            [this] { return session_->bound_ipv4_ ? session_->bound_ipv4_->socket() : TR_BAD_SOCKET; });
    }

    // Moves the peer port to a free one and waits for the IPv4 listening and UDP sockets.
    // false means a free port couldn't be bound, which is a bug rather than the environment.
    [[nodiscard]] bool openIPv4SocketsOnFreePeerPort()
    {
        auto const port = freePort();
        if (port == 0U) {
            ADD_FAILURE() << "no free port on this host";
            return false;
        }

        tr_sessionSetPeerPort(session_, port);
        return waitFor([this] { return is_valid_socket(listeningSocket4()) && is_valid_socket(udpSocket4()); }, 5s);
    }

    // Waits for `test` to hold, checking it on the session thread,
    // which owns the torrent state that tests wait on.
    [[nodiscard]] bool waitForInSessionThread(std::function<bool()> const& test, std::chrono::milliseconds::rep const msec)
    {
        return waitFor([this, &test] { return blockingRunInSessionThread(test); }, msec);
    }

    tr_session* session_ = nullptr;

    // A new place for tr_torrentSetLocation()'s `setme_state`, set to -1.
    // A move writes through that pointer when it finishes, which is in
    // session teardown if the test stopped waiting, so a local can't hold it.
    [[nodiscard]] int volatile& newLocationState()
    {
        return *location_states_.emplace_back(std::make_unique<int volatile>(-1));
    }

    [[nodiscard]] tr::Settings& settings()
    {
        if (!settings_) {
            settings_.emplace(10U);
        }

        return *settings_;
    }

    // Fills in any missing setting with one that keeps a session quiet and off the network.
    // Tests that start one of their own want the same treatment.
    void applyQuietDefaults(tr::Settings& settings) const
    {
        settings.try_emplace(TR_KEY_port_forwarding_enabled, false);
        settings.try_emplace(TR_KEY_dht_enabled, false);
        settings.try_emplace(TR_KEY_message_level, verbose_ ? TR_LOG_DEBUG : TR_LOG_ERROR);

        // disable ip query
        settings.insert_or_assign(TR_KEY_ip_endpoints_ipv4, tr_variant::Vector{});
        settings.insert_or_assign(TR_KEY_ip_endpoints_ipv6, tr_variant::Vector{});
    }

    // Settings for a test that starts a second session, quieted the same way the fixture's own session is.
    // Only the settings named here are set. The quiet ones are left missing for
    // applyQuietDefaults() to fill in, and tr_sessionInit() supplies the rest.
    // The port is randomized so the two sessions do not contend for one.
    [[nodiscard]] tr::Settings quietSettings() const
    {
        auto settings = tr::Settings{};
        settings.insert_or_assign(TR_KEY_peer_port_random_on_start, true);
        applyQuietDefaults(settings);
        return settings;
    }

    // Ends the fixture's session, releasing its hold on the config dir.
    void closeSession()
    {
        static auto constexpr DeadlineSecs = 0.1;

        if (session_ != nullptr) {
            verify_done_tag_.disconnect();
            tr_sessionClose(session_, DeadlineSecs);
            session_ = nullptr;
        }

        tr_logClearQueue();
    }

    // Runs the fixture session's periodic save now.
    void runSaveTimer()
    {
        blockingRunInSessionThread([this] { session_->on_save_timer(); });
    }

    // A suite that picks its session's disk IO backend itself returns false.
    // It gets the synchronous one unless it sets disk_io_threads before
    // SessionTest::SetUp() runs.
    [[nodiscard]] virtual bool useLocalDataBackendFromEnv() const
    {
        return true;
    }

    // True if the session finishes each disk op before the call that
    // asked for it returns.
    [[nodiscard]] bool diskIoIsSynchronous() const
    {
        return session_->local_data.is_synchronous();
    }

    // Switches the session from the synchronous disk IO backend to the
    // threaded one with its threads' work done on the session thread, in
    // an order `seed` picks. Started `paused`, the session thread takes
    // no steps of its own until a test unpauses it.
    void startThreadlessDiskIo(uint32_t const seed, size_t const n_workers = 4U, bool const paused = false)
    {
        blockingRunInSessionThread([this, seed, n_workers, paused] {
            auto& local_data = session_->local_data;
            tr::detail::start_threadless(
                local_data,
                n_workers,
                seed,
                session_->openFiles(),
                session_->local_data_marshal(),
                session_->storage_descriptor_provider());
            if (paused) {
                local_data.set_workers_paused(true);
            }
        });
    }

    void SetUp() override
    {
        SandboxedTest::SetUp();

        auto const from_env = useLocalDataBackendFromEnv();

        // TR_LOCAL_DATA_WORKERS sets the session's disk_io_threads:
        // 0 for the synchronous backend, N for N workers.
        auto const workers = from_env ? tr_env_get_string("TR_LOCAL_DATA_WORKERS") : std::string{};
        auto const n_threads = parseUint32(workers);
        if (n_threads) {
            settings().insert_or_assign(TR_KEY_disk_io_threads, int64_t{ *n_threads });
        }

        // tr::LocalData may deliver completions late and out of order.
        // TR_LOCAL_DATA_SHUFFLE=<seed> makes it do so without threads, in
        // an order the seed picks, to catch code that assumes otherwise.
        // A seed replays a failure only if the test's own events arrive
        // the same way every run: sockets and timers can change which
        // work is waiting at each pick.
        auto seed = std::optional<uint32_t>{};
        auto bad_seed = std::optional<std::string>{};
        if (from_env && std::empty(workers) && tr_env_key_exists("TR_LOCAL_DATA_SHUFFLE")) {
            auto value = tr_env_get_string("TR_LOCAL_DATA_SHUFFLE");
            seed = parseUint32(value);
            if (!seed) {
                bad_seed = std::move(value);
            }
        }

        if (!from_env) {
            // synchronous, whatever the session's default
            settings().try_emplace(TR_KEY_disk_io_threads, int64_t{ 0 });
        } else if (seed) {
            // startThreadlessDiskIo() replaces only the synchronous backend
            settings().insert_or_assign(TR_KEY_disk_io_threads, int64_t{ 0 });
        }

        session_ = sessionInit(settings());

        if (seed) {
            startThreadlessDiskIo(*seed);
        }

        // Every torrent in this session reports here when it finishes verifying,
        // so blockingTorrentVerify() can wait on any of them.
        verify_done_tag_ = session_->verify_done_.connect_scoped([this](tr_torrent_id_t const tor_id) {
            auto const lock = std::scoped_lock{ verified_mutex_ };
            verified_.emplace_back(tor_id);
            verified_cv_.notify_one();
        });

        // Last, because a derived fixture's SetUp() keeps going after these
        // return and needs the whole session. The test body doesn't run.
        ASSERT_TRUE(std::empty(workers) || n_threads)
            << "TR_LOCAL_DATA_WORKERS is \"" << workers << "\", which isn't a thread count";
        ASSERT_FALSE(bad_seed) << "TR_LOCAL_DATA_SHUFFLE is \"" << *bad_seed << "\", which isn't a seed from 0 to 4294967295";
    }

    void TearDown() override
    {
        closeSession();
        settings_.reset();

        SandboxedTest::TearDown();
    }

private:
    std::vector<std::unique_ptr<int volatile>> location_states_;
    sigslot::scoped_connection verify_done_tag_;
    std::mutex verified_mutex_;
    std::condition_variable verified_cv_;
    std::vector<tr_torrent_id_t> verified_;
};

} // namespace tr::test
