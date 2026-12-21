// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpc-server.h>
#include <libtransmission/session.h>
#include <libtransmission/transmission.h>
#include <libtransmission/variant.h>
#include <libtransmission/web.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

auto constexpr LoopbackV4 = "127.0.0.1"sv;
auto constexpr LoopbackV6 = "::1"sv;
auto constexpr BruteForceLimit = 3;
auto constexpr Username = "owner"sv;
auto constexpr Password = "correct horse"sv;

class RpcServerTest : public SessionTest
{
protected:
    [[nodiscard]] bool startRpcServer(std::string_view const bind_address)
    {
        auto const bind_addr = tr_address::from_string(bind_address);
        if (!bind_addr) {
            return false;
        }

        port_ = pickFreePort(*bind_addr);
        if (port_ == 0U) {
            return false;
        }

        auto s = tr_sessionGetSettings(session_);
        s.insert_or_assign(TR_KEY_rpc_enabled, true);
        s.insert_or_assign(TR_KEY_rpc_bind_address, std::string{ bind_address });
        s.insert_or_assign(TR_KEY_rpc_port, int64_t{ port_ });
        s.insert_or_assign(TR_KEY_rpc_whitelist_enabled, false);
        s.insert_or_assign(TR_KEY_rpc_authentication_required, true);
        s.insert_or_assign(TR_KEY_rpc_username, std::string{ Username });
        s.insert_or_assign(TR_KEY_rpc_password, std::string{ Password });
        s.insert_or_assign(TR_KEY_proxy_url, ""sv); // so that fetch() ignores http_proxy
        s.insert_or_assign(TR_KEY_anti_brute_force_enabled, true);
        s.insert_or_assign(TR_KEY_anti_brute_force_threshold, int64_t{ BruteForceLimit });
        tr_sessionSet(session_, s);
        return true;
    }

    [[nodiscard]] static uint16_t pickFreePort(tr_address const& bind_addr)
    {
        auto const sock = socket(tr_ip_protocol_to_af(bind_addr.type), SOCK_STREAM, 0);
        if (!is_valid_socket(sock)) {
            return 0U;
        }

#ifdef _WIN32
        if (bind_addr.is_ipv6() && bind_addr.is_any()) {
            auto const off = 0;
            (void)setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char const*>(&off), sizeof(off));
        }
#endif

        auto [addr, addrlen] = tr_socket_address::to_sockaddr(bind_addr, {});
        auto port = uint16_t{};
        if (bind(sock, reinterpret_cast<sockaddr const*>(&addr), addrlen) == 0 &&
            getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &addrlen) == 0) {
            if (auto const bound = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr))) {
                port = bound->port().host();
            }
        }
        tr_net_close_socket(sock);
        return port;
    }

    // Sends a GET, with credentials unless `password` is empty.
    [[nodiscard]] tr_web::FetchResponse fetch(std::string_view const address, std::string_view const password = {}) const
    {
        // done_func runs on the session thread, so hand the response back through a promise
        auto promise = std::make_shared<std::promise<tr_web::FetchResponse>>();
        auto future = promise->get_future();

        auto const host = address.contains(':') ? fmt::format("[{:s}]", address) : std::string{ address };
        auto options = tr_web::FetchOptions{ fmt::format("http://{:s}:{:d}/transmission/rpc", host, port_),
                                             [promise](tr_web::FetchResponse const& response) { promise->set_value(response); },
                                             nullptr,
                                             5s };
        if (!std::empty(password)) {
            options.username = Username;
            options.password = password;
        }
        session_->fetch(std::move(options));

        if (future.wait_for(15s) != std::future_status::ready) {
            ADD_FAILURE() << "fetch did not complete";
            return {};
        }
        return future.get();
    }

    void lockOut(std::string_view const address) const
    {
        for (int i = 0; i < BruteForceLimit; ++i) {
            ASSERT_EQ(401, fetch(address, "wrong"sv).status) << "attempt " << i;
        }
        expectLockedOut(address);
    }

    void expectLockedOut(std::string_view const address) const
    {
        EXPECT_EQ(403, fetch(address, Password).status);
    }

    void expectAuthorized(std::string_view const address, std::string_view const password = Password) const
    {
        // 409: past authentication, but missing the session id header
        EXPECT_EQ(409, fetch(address, password).status);
    }

    uint16_t port_ = 0U;
};

using Attempts = tr_rpc_login_attempts;

void addDistinctFailures(
    Attempts& attempts,
    size_t const count,
    size_t const limit,
    Attempts::TimePoint const now,
    size_t const start = 0U)
{
    for (size_t i = start; i < start + count; ++i) {
        auto const addr = fmt::format("10.1.{:d}.{:d}", i / 256U, i % 256U);
        attempts.add_failure(Attempts::key_for(addr), limit, now);
    }
}

} // namespace

TEST_F(RpcServerTest, bruteForceLockoutIsPerAddress)
{
    static auto constexpr Attacker = LoopbackV4;
    static auto constexpr Owner = LoopbackV6;

    if (!startRpcServer("::"sv) || !fetch(Owner).did_connect || !fetch(Attacker).did_connect) {
        GTEST_SKIP() << "no dual-stack loopback to test with";
    }

    expectAuthorized(Owner);
    lockOut(Attacker);
    expectAuthorized(Owner);
}

TEST_F(RpcServerTest, requestsWithoutCredentialsAreNotFailedLogins)
{
    ASSERT_TRUE(startRpcServer(LoopbackV4));

    // enough to reach both the per-address limit and the session-wide backstop
    for (size_t i = 0; i < BruteForceLimit * tr_rpc_login_attempts::GlobalLimitFactor; ++i) {
        ASSERT_EQ(401, fetch(LoopbackV4).status) << "attempt " << i;
    }

    expectAuthorized(LoopbackV4);
}

TEST_F(RpcServerTest, disablingAntiBruteForceClearsLockout)
{
    ASSERT_TRUE(startRpcServer(LoopbackV4));

    lockOut(LoopbackV4);

    // Turning the setting off through a settings reload clears the lockout.
    auto reloaded = tr_sessionGetSettings(session_);
    reloaded.insert_or_assign(TR_KEY_anti_brute_force_enabled, false);
    tr_sessionSet(session_, reloaded);
    reloaded.insert_or_assign(TR_KEY_anti_brute_force_enabled, true);
    tr_sessionSet(session_, reloaded);

    expectAuthorized(LoopbackV4);

    // Turning it off directly (as RPC session_set does) clears the lockout too.
    lockOut(LoopbackV4);

    session_->set_anti_brute_force_enabled(false);
    session_->set_anti_brute_force_enabled(true);

    expectAuthorized(LoopbackV4);
}

TEST_F(RpcServerTest, changingCredentialsClearsLockout)
{
    static auto constexpr NewPassword = "battery staple"sv;
    static auto constexpr NewerPassword = "stable genius"sv;

    ASSERT_TRUE(startRpcServer(LoopbackV4));

    lockOut(LoopbackV4);

    // Setting the same password again changes nothing.
    auto const salted = tr_sessionGetRPCPassword(session_);
    auto reloaded = tr_sessionGetSettings(session_);
    reloaded.insert_or_assign(TR_KEY_rpc_password, std::string{ Password });
    tr_sessionSet(session_, reloaded);
    tr_sessionSetRPCPassword(session_, Password);
    EXPECT_EQ(salted, tr_sessionGetRPCPassword(session_));
    expectLockedOut(LoopbackV4);

    // A new password clears the lockout, whether set directly...
    tr_sessionSetRPCPassword(session_, NewPassword);
    expectAuthorized(LoopbackV4, NewPassword);

    // ...or through a settings reload.
    lockOut(LoopbackV4);
    reloaded.insert_or_assign(TR_KEY_rpc_password, std::string{ NewerPassword });
    tr_sessionSet(session_, reloaded);
    expectAuthorized(LoopbackV4, NewerPassword);
}

TEST(RpcLoginAttemptsTest, lockoutIsPerAddressAndExpires)
{
    static auto constexpr Limit = size_t{ 3U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };
    auto const a = Attempts::key_for("192.0.2.1"sv);
    auto const b = Attempts::key_for("192.0.2.2"sv);

    auto attempts = Attempts{};
    for (size_t i = 0; i < Limit; ++i) {
        EXPECT_FALSE(attempts.is_locked_out(a, Limit, Now));
        attempts.add_failure(a, Limit, Now);
    }

    EXPECT_TRUE(attempts.is_locked_out(a, Limit, Now));
    EXPECT_FALSE(attempts.is_locked_out(b, Limit, Now));

    // Extra failures while locked do not extend the lockout or trip the backstop.
    for (size_t i = 0; i < Limit * Attempts::GlobalLimitFactor; ++i) {
        attempts.add_failure(a, Limit, Now + std::chrono::minutes{ 5 });
    }
    EXPECT_FALSE(attempts.is_locked_out(b, Limit, Now + std::chrono::minutes{ 5 }));

    // Still locked just before LockoutDuration ends, free once it elapses.
    EXPECT_TRUE(attempts.is_locked_out(a, Limit, Now + Attempts::LockoutDuration - std::chrono::seconds{ 1 }));
    EXPECT_FALSE(attempts.is_locked_out(a, Limit, Now + Attempts::LockoutDuration));

    // A successful login clears only that address.
    attempts.add_failure(b, Limit, Now);
    attempts.add_success(a, Now + Attempts::LockoutDuration);
    EXPECT_EQ(1U, attempts.size());
}

TEST(RpcLoginAttemptsTest, failuresDecayAfterQuietGap)
{
    static auto constexpr Limit = size_t{ 3U };
    auto const a = Attempts::key_for("192.0.2.1"sv);

    // Failures spaced within LockoutDuration still accumulate to a lockout.
    auto attempts = Attempts{};
    auto now = Attempts::TimePoint{ std::chrono::hours{ 1 } };
    for (size_t i = 0; i < Limit; ++i) {
        ASSERT_FALSE(attempts.is_locked_out(a, Limit, now));
        attempts.add_failure(a, Limit, now);
        now += Attempts::LockoutDuration - std::chrono::seconds{ 1 };
    }
    EXPECT_TRUE(attempts.is_locked_out(a, Limit, now - (Attempts::LockoutDuration - std::chrono::seconds{ 1 })));

    // Waiting a full LockoutDuration between failures below the limit resets the count.
    attempts.clear();
    now = Attempts::TimePoint{ std::chrono::hours{ 1 } };
    for (size_t i = 0; i < Limit + 2U; ++i) {
        attempts.add_failure(a, Limit, now);
        EXPECT_FALSE(attempts.is_locked_out(a, Limit, now));
        now += Attempts::LockoutDuration;
    }
}

TEST(RpcLoginAttemptsTest, normalizesAddresses)
{
    EXPECT_EQ(Attempts::key_for("127.0.0.1"sv), Attempts::key_for("::ffff:127.0.0.1"sv));
    EXPECT_EQ(Attempts::key_for("2001:db8:1:2:aaaa:bbbb:cccc:dddd"sv), Attempts::key_for("2001:db8:1:2::1"sv));
    EXPECT_NE(Attempts::key_for("2001:db8:1:2::1"sv), Attempts::key_for("2001:db8:1:3::1"sv));
    EXPECT_NE(Attempts::key_for("::1"sv), Attempts::key_for("::"sv));
    EXPECT_EQ(Attempts::key_for("fe80::1%eth0"sv), Attempts::key_for("fe80::2%eth0"sv));
    EXPECT_NE(Attempts::key_for("fe80::1%eth0"sv), Attempts::key_for("fe80::1%eth1"sv));
    EXPECT_NE(Attempts::key_for("192.0.2.1"sv), Attempts::key_for("192.0.2.2"sv));
    EXPECT_EQ("unix-peer"sv, Attempts::key_for("unix-peer"sv));
    EXPECT_EQ(""sv, Attempts::key_for(""sv));
}

TEST(RpcLoginAttemptsTest, tableIsBounded)
{
    static auto constexpr Limit = size_t{ 100U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };

    auto attempts = Attempts{};
    attempts.add_failure(Attempts::key_for("10.0.0.1"sv), Limit, Now);
    addDistinctFailures(attempts, Attempts::MaxEntries, Limit, Now + std::chrono::seconds{ 1 });

    EXPECT_EQ(Attempts::MaxEntries, attempts.size());
}

TEST(RpcLoginAttemptsTest, evictionKeepsHigherFailureCountEntries)
{
    static auto constexpr Limit = size_t{ 5U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };

    auto attempts = Attempts{};
    auto const high = Attempts::key_for("10.0.0.1"sv);
    for (size_t i = 0; i < Limit - 1U; ++i) {
        attempts.add_failure(high, Limit, Now);
    }

    // Flood with single-failure addresses newer than `high`.
    addDistinctFailures(attempts, Attempts::MaxEntries, Limit, Now + std::chrono::seconds{ 1 });

    // One more failure still locks `high` out because it was not evicted.
    attempts.add_failure(high, Limit, Now + std::chrono::seconds{ 2 });
    EXPECT_TRUE(attempts.is_locked_out(high, Limit, Now + std::chrono::seconds{ 2 } + Attempts::GlobalWindow));
}

TEST(RpcLoginAttemptsTest, lockedAddressIsNeverEvicted)
{
    static auto constexpr Limit = size_t{ 2U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };

    auto attempts = Attempts{};
    auto const locked = Attempts::key_for("10.0.0.1"sv);
    attempts.add_failure(locked, Limit, Now);
    attempts.add_failure(locked, Limit, Now);
    ASSERT_TRUE(attempts.is_locked_out(locked, Limit, Now));

    // Many more addresses than fit, each failing once, later than the locked one.
    addDistinctFailures(attempts, 3U * Attempts::MaxEntries, Limit, Now + std::chrono::seconds{ 1 });
    EXPECT_EQ(Attempts::MaxEntries, attempts.size());

    // After the backstop window ends, still inside LockoutDuration: still locked.
    static_assert(Attempts::GlobalWindow < Attempts::LockoutDuration);
    EXPECT_TRUE(attempts.is_locked_out(locked, Limit, Now + std::chrono::seconds{ 1 } + Attempts::GlobalWindow));
}

TEST(RpcLoginAttemptsTest, fullTableOfLockedAddressesFallsBackToBackstop)
{
    static auto constexpr Limit = size_t{ 1U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };

    auto attempts = Attempts{};
    auto const owner = Attempts::key_for("10.9.9.8"sv);
    attempts.add_success(owner, Now);

    addDistinctFailures(attempts, Attempts::MaxEntries, Limit, Now);
    EXPECT_EQ(Attempts::MaxEntries, attempts.size());

    // No room for a new address, but the backstop still refuses it.
    auto const extra = Attempts::key_for("10.9.9.9"sv);
    attempts.add_failure(extra, Limit, Now);
    EXPECT_EQ(Attempts::MaxEntries, attempts.size());
    EXPECT_TRUE(attempts.is_locked_out(extra, Limit, Now));

    // A trusted address stays exempt until it fails while untracked.
    EXPECT_FALSE(attempts.is_locked_out(owner, Limit, Now));
    attempts.add_failure(owner, Limit, Now);
    EXPECT_TRUE(attempts.is_locked_out(owner, Limit, Now));
}

TEST(RpcLoginAttemptsTest, globalBackstopSparesTrustedAddresses)
{
    static auto constexpr Limit = size_t{ 3U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };
    auto const owner = Attempts::key_for("192.0.2.200"sv);
    auto const newcomer = Attempts::key_for("192.0.2.201"sv);

    auto attempts = Attempts{};
    attempts.add_success(owner, Now);

    // Distributed attack: every address stays under its own limit.
    for (size_t i = 0; i < Limit * Attempts::GlobalLimitFactor; ++i) {
        EXPECT_FALSE(attempts.is_locked_out(newcomer, Limit, Now));
        auto const addr = fmt::format("198.51.100.{:d}", i);
        attempts.add_failure(Attempts::key_for(addr), Limit, Now);
    }

    EXPECT_TRUE(attempts.is_locked_out(newcomer, Limit, Now));
    EXPECT_TRUE(attempts.is_locked_out(Attempts::key_for("198.51.100.0"sv), Limit, Now));
    EXPECT_FALSE(attempts.is_locked_out(owner, Limit, Now));

    // And it lasts only until the window ends.
    EXPECT_TRUE(attempts.is_locked_out(newcomer, Limit, Now + Attempts::GlobalWindow - std::chrono::seconds{ 1 }));
    EXPECT_FALSE(attempts.is_locked_out(newcomer, Limit, Now + Attempts::GlobalWindow));
}

TEST(RpcLoginAttemptsTest, backstopLastsFullWindowAfterLateBurst)
{
    static auto constexpr Limit = size_t{ 3U };
    static auto constexpr Start = Attempts::TimePoint{ std::chrono::hours{ 1 } };
    static auto constexpr BurstTime = Start + Attempts::GlobalWindow - std::chrono::seconds{ 1 };
    auto const newcomer = Attempts::key_for("192.0.2.201"sv);

    auto attempts = Attempts{};
    addDistinctFailures(attempts, 1U, Limit, Start, 0U);
    addDistinctFailures(attempts, (Limit * Attempts::GlobalLimitFactor) - 1U, Limit, BurstTime, 1U);

    EXPECT_TRUE(attempts.is_locked_out(newcomer, Limit, Start + Attempts::GlobalWindow));
    EXPECT_TRUE(attempts.is_locked_out(newcomer, Limit, BurstTime + Attempts::GlobalWindow - std::chrono::seconds{ 1 }));
    EXPECT_FALSE(attempts.is_locked_out(newcomer, Limit, BurstTime + Attempts::GlobalWindow));
}

TEST(RpcLoginAttemptsTest, trustedTableIsBounded)
{
    static auto constexpr Limit = size_t{ 1U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };

    auto attempts = Attempts{};
    auto const oldest_owner = Attempts::key_for("10.0.0.1"sv);
    attempts.add_success(oldest_owner, Now);

    auto const recent_owner = Attempts::key_for("10.0.0.2"sv);
    for (size_t i = 0; i < Attempts::MaxEntries; ++i) {
        auto const addr = fmt::format("10.2.{:d}.{:d}", i / 256U, i % 256U);
        attempts.add_success(Attempts::key_for(addr), Now + std::chrono::seconds{ i + 1U });
    }
    attempts.add_success(recent_owner, Now + std::chrono::seconds{ Attempts::MaxEntries + 1U });

    // Trip the backstop.
    attempts.add_failure(Attempts::key_for("198.51.100.1"sv), Limit, Now);
    attempts.add_failure(Attempts::key_for("198.51.100.2"sv), Limit, Now);

    EXPECT_TRUE(attempts.is_locked_out(oldest_owner, Limit, Now));
    EXPECT_FALSE(attempts.is_locked_out(recent_owner, Limit, Now));
}

TEST(RpcLoginAttemptsTest, clearResetsAllState)
{
    static auto constexpr Limit = size_t{ 2U };
    static auto constexpr Now = Attempts::TimePoint{ std::chrono::hours{ 1 } };
    auto const owner = Attempts::key_for("192.0.2.10"sv);
    auto const locked = Attempts::key_for("192.0.2.11"sv);

    auto attempts = Attempts{};
    attempts.add_success(owner, Now);
    attempts.add_failure(locked, Limit, Now);
    attempts.add_failure(locked, Limit, Now);
    attempts.add_failure(Attempts::key_for("192.0.2.12"sv), Limit, Now);
    attempts.add_failure(Attempts::key_for("192.0.2.13"sv), Limit, Now);
    ASSERT_TRUE(attempts.is_locked_out(locked, Limit, Now));
    ASSERT_TRUE(attempts.is_locked_out(Attempts::key_for("192.0.2.99"sv), Limit, Now));
    ASSERT_FALSE(attempts.is_locked_out(owner, Limit, Now));

    attempts.clear();
    EXPECT_EQ(0U, attempts.size());
    EXPECT_FALSE(attempts.is_locked_out(locked, Limit, Now));
    EXPECT_FALSE(attempts.is_locked_out(Attempts::key_for("192.0.2.99"sv), Limit, Now));

    // Trusted set was cleared too.
    addDistinctFailures(attempts, Limit * Attempts::GlobalLimitFactor, Limit, Now);
    EXPECT_TRUE(attempts.is_locked_out(owner, Limit, Now));
}

TEST(RpcLoginAttemptsTest, handlesExtremeLimitsAndZeroEpoch)
{
    static auto constexpr Epoch = Attempts::TimePoint{};
    auto const a = Attempts::key_for("192.0.2.1"sv);
    auto const b = Attempts::key_for("192.0.2.2"sv);

    auto attempts = Attempts{};
    EXPECT_FALSE(attempts.is_locked_out(a, 0U, Epoch));
    attempts.add_failure(a, 0U, Epoch);
    EXPECT_TRUE(attempts.is_locked_out(a, 0U, Epoch));
    EXPECT_FALSE(attempts.is_locked_out(b, 0U, Epoch));
    EXPECT_FALSE(attempts.is_locked_out(a, 0U, Epoch + Attempts::LockoutDuration));

    static auto constexpr MaxLimit = std::numeric_limits<size_t>::max();
    attempts.clear();
    attempts.add_failure(a, MaxLimit, Epoch);
    EXPECT_FALSE(attempts.is_locked_out(a, MaxLimit, Epoch));
    EXPECT_FALSE(attempts.is_locked_out(b, MaxLimit, Epoch));
}

} // namespace tr::test
