// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <chrono>
#include <cstddef> // size_t
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "libtransmission/net.h"
#include "libtransmission/session-settings.h"
#include "libtransmission/types.h"
#include "libtransmission/utils-ev.h"

class tr_rpc_address;
class tr_rpc_input_inspectors;
struct tr_session;

namespace tr
{
class Timer;
}

// Per-address failed RPC login tracker with a session-wide distributed-attack backstop.
//
// - Each address locks out for LockoutDuration once it reaches `limit` failures
//   without a quiet gap of LockoutDuration or a successful login.
// - If total failures across all addresses reach GlobalLimitFactor * `limit`
//   within GlobalWindow of the first one, addresses that have not logged in
//   successfully are refused for GlobalWindow.
// - Both tables hold at most MaxEntries addresses. Locked entries are never
//   evicted; when every slot holds a locked entry, new addresses fall back to
//   the session-wide backstop.
class tr_rpc_login_attempts
{
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr auto MaxEntries = size_t{ 1024U };
    static constexpr auto LockoutDuration = std::chrono::minutes{ 15 };
    static constexpr auto GlobalWindow = std::chrono::minutes{ 10 };
    static constexpr auto GlobalLimitFactor = size_t{ 2U };

    // Normalizes IPv4-mapped IPv6 to IPv4 and groups non-loopback IPv6 by /64
    // while preserving any link-local zone suffix.
    [[nodiscard]] static std::string key_for(std::string_view address);

    [[nodiscard]] bool is_locked_out(std::string const& key, size_t limit, TimePoint now) const;
    void add_failure(std::string const& key, size_t limit, TimePoint now);
    void add_success(std::string const& key, TimePoint now);

    void clear() noexcept
    {
        entries_.clear();
        trusted_.clear();
        global_failures_ = 0U;
    }

    // Number of addresses with failed logins on record.
    [[nodiscard]] auto size() const noexcept
    {
        return std::size(entries_);
    }

private:
    struct Entry {
        size_t failures = 0U;
        TimePoint last_failure;
    };

    [[nodiscard]] static constexpr size_t effective_limit(size_t const limit) noexcept
    {
        return std::max(limit, size_t{ 1U });
    }

    [[nodiscard]] static constexpr bool is_stale(Entry const& entry, TimePoint const now) noexcept
    {
        return now - entry.last_failure >= LockoutDuration;
    }

    [[nodiscard]] static constexpr bool is_locked(Entry const& entry, size_t const limit, TimePoint const now) noexcept
    {
        return entry.failures >= effective_limit(limit) && !is_stale(entry, now);
    }

    [[nodiscard]] constexpr bool is_global_window_expired(TimePoint const now) const noexcept
    {
        return global_failures_ == 0U || now - global_window_start_ >= GlobalWindow;
    }

    [[nodiscard]] constexpr bool is_backstop_active(size_t const limit, TimePoint const now) const noexcept
    {
        return !is_global_window_expired(now) && global_failures_ / GlobalLimitFactor >= effective_limit(limit);
    }

    [[nodiscard]] Entry* find_or_make_room(std::string const& key, size_t limit, TimePoint now);

    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, TimePoint> trusted_; // key -> last successful login
    TimePoint global_window_start_;
    size_t global_failures_ = 0U;
};

class tr_rpc_server
{
public:
    using Settings = tr::RpcServerSettings;

    tr_rpc_server(tr_session* session, Settings&& settings);
    ~tr_rpc_server();

    tr_rpc_server(tr_rpc_server&) = delete;
    tr_rpc_server(tr_rpc_server&&) = delete;
    tr_rpc_server& operator=(tr_rpc_server&) = delete;
    tr_rpc_server& operator=(tr_rpc_server&&) = delete;

    void load(Settings&& settings);

    [[nodiscard]] Settings settings() const;

    [[nodiscard]] constexpr tr_port port() const noexcept
    {
        return settings_.port;
    }

    void set_port(tr_port port);

    [[nodiscard]] constexpr auto is_enabled() const noexcept
    {
        return settings_.is_enabled;
    }

    void set_enabled(bool is_enabled);

    [[nodiscard]] constexpr auto is_whitelist_enabled() const noexcept
    {
        return settings_.is_whitelist_enabled;
    }

    constexpr void set_whitelist_enabled(bool is_whitelist_enabled) noexcept
    {
        settings_.is_whitelist_enabled = is_whitelist_enabled;
    }

    [[nodiscard]] constexpr auto const& whitelist() const noexcept
    {
        return settings_.whitelist_str;
    }

    void set_whitelist(std::string_view whitelist);

    [[nodiscard]] std::string username() const;

    void set_username(std::string username);

    [[nodiscard]] bool is_password_enabled() const;

    void set_password_enabled(bool enabled);

    [[nodiscard]] std::string get_salted_password() const;

    void set_password(std::string_view password);

    [[nodiscard]] bool is_anti_brute_force_enabled() const;

    void set_anti_brute_force_enabled(bool enabled);

    [[nodiscard]] size_t get_anti_brute_force_limit() const;

    void set_anti_brute_force_limit(size_t limit);

    [[nodiscard]] constexpr auto get_max_request_body_size() const noexcept
    {
        return settings_.max_request_body_size;
    }

    void set_max_request_body_size(size_t max_request_body_size);

    [[nodiscard]] constexpr auto const& url() const noexcept
    {
        return settings_.url;
    }

    void set_url(std::string_view url);

    [[nodiscard]] std::string get_bind_address() const;

    [[nodiscard]] constexpr auto socket_mode() const noexcept
    {
        return settings_.socket_mode;
    }

    Settings settings_;

    std::vector<std::string> host_whitelist_;
    std::vector<std::string> whitelist_;
    std::string const web_client_dir_;

    std::unique_ptr<tr_rpc_address> bind_address_;
    std::unique_ptr<tr_rpc_input_inspectors> input_inspectors_;

    std::unique_ptr<tr::Timer> start_retry_timer;
    // Freeing it frees its requests, including any whose RPC is still
    // running, so a reply first checks that the httpd it came in on is alive.
    std::shared_ptr<struct evhttp> httpd;
    tr_session* const session;

    // Synchronizes auth settings and login_attempts_ across the session thread
    // and non-session callers (tr_rpc_request_exec, tr_sessionSetRPC*).
    mutable std::mutex auth_mutex_;
    tr_rpc_login_attempts login_attempts_;
    int start_retry_counter = 0;
};
