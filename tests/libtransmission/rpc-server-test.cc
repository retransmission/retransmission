#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include <event2/util.h>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/constants.h>
#include <libtransmission/macros.h>
#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpc-server.h>
#include <libtransmission/session.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/transmission.h>
#include <libtransmission/utils.h>
#include <libtransmission/variant.h>
#include <libtransmission/web-utils.h>
#include <libtransmission/web.h>

#include "session-fixtures.h"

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

class RpcFramingTest : public SessionTest
{
protected:
    void SetUp() override
    {
        port_ = pickFreePort();
        ASSERT_NE(0U, port_);

        configureRpcSettings();
        SessionTest::SetUp();
    }

    virtual void configureRpcSettings()
    {
        settings().insert_or_assign(TR_KEY_rpc_enabled, true);
        settings().insert_or_assign(TR_KEY_rpc_bind_address, "127.0.0.1"sv);
        settings().insert_or_assign(TR_KEY_rpc_port, int64_t{ port_ });
        // Loopback is not whitelisted, so any parsed request gets 403.
        settings().insert_or_assign(TR_KEY_rpc_whitelist_enabled, true);
        settings().insert_or_assign(TR_KEY_rpc_whitelist, "192.0.2.1"sv);
    }

    void TearDown() override
    {
        closeSocket();
        SessionTest::TearDown();
    }

    void closeSocket()
    {
        if (is_valid_socket(sock_)) {
            tr_net_close_socket(sock_);
            sock_ = TR_BAD_SOCKET;
        }
    }

    [[nodiscard]] static uint16_t pickFreePort()
    {
        auto const sock = socket(AF_INET, SOCK_STREAM, 0);
        if (!is_valid_socket(sock)) {
            return 0U;
        }

        auto [addr, addrlen] = tr_socket_address::to_sockaddr(*tr_address::from_string("127.0.0.1"sv), {});
        auto port = uint16_t{};
        if (bind(sock, reinterpret_cast<sockaddr const*>(&addr), addrlen) == 0 &&
            getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &addrlen) == 0) {
            if (auto const bound = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&addr)); bound) {
                port = bound->port().host();
            }
        }
        tr_net_close_socket(sock);
        return port;
    }

    // OpenBSD 8.0's blocking connect() can sleep forever, so wait with select().
    [[nodiscard]] static bool connectWithTimeout(
        tr_socket_t const sock,
        sockaddr const* const addr,
        socklen_t const addrlen) noexcept
    {
        if (evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(sock)) != 0) {
            return false;
        }

        if (connect(sock, addr, addrlen) != 0) {
            if (sockerrno != TR_IF_WIN32(WSAEWOULDBLOCK, EINPROGRESS)) {
                return false;
            }

            auto writable = fd_set{};
            FD_ZERO(&writable);
            FD_SET(sock, &writable);
            auto failed = writable; // where Windows reports a refused connection
            auto timeout = timeval{ .tv_sec = 5, .tv_usec = 0 };
            if (select(static_cast<int>(sock) + 1, nullptr, &writable, &failed, &timeout) <= 0 || !FD_ISSET(sock, &writable)) {
                return false;
            }

            auto err = 0;
            auto errlen = socklen_t{ sizeof(err) };
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errlen) != 0 || err != 0) {
                return false;
            }
        }

        // SO_RCVTIMEO and SO_SNDTIMEO need a blocking socket
        auto nonblocking = TR_IF_WIN32(u_long{ 0U }, 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        return TR_IF_WIN32(ioctlsocket, ioctl)(sock, FIONBIO, &nonblocking) == 0;
    }

    [[nodiscard]] bool connectToServer()
    {
        closeSocket();
        buffered_.clear();
        auto const connected = waitFor(
            [this] {
                sock_ = socket(AF_INET, SOCK_STREAM, 0);
                if (!is_valid_socket(sock_)) {
                    return false;
                }

                auto [addr, addrlen] = tr_socket_address::to_sockaddr(
                    *tr_address::from_string("127.0.0.1"sv),
                    tr_port::from_host(port_));
                if (connectWithTimeout(sock_, reinterpret_cast<sockaddr const*>(&addr), addrlen)) {
                    return true;
                }

                closeSocket();
                return false;
            },
            15000); // the server retries a failed bind after 5 seconds
        if (!connected) {
            return false;
        }

        auto const timeout = TR_IF_WIN32(DWORD{ 5000U }, (timeval{ .tv_sec = 5, .tv_usec = 0 }));
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout));
        setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout));
        auto const one = 1;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char const*>(&one), sizeof(one));
        return true;
    }

    // Sends as much of `data` as the server takes; it may close the connection part way.
    void sendAll(std::string_view data) const
    {
#ifdef MSG_NOSIGNAL
        auto constexpr Flags = MSG_NOSIGNAL;
#else
        auto constexpr Flags = 0;
#endif
        while (!std::empty(data)) {
            auto const chunk = std::min(std::size(data), size_t{ 65536U });
            auto const n = send(sock_, std::data(data), static_cast<int>(chunk), Flags);
            if (n <= 0) {
                return;
            }
            data.remove_prefix(static_cast<size_t>(n));
        }
    }

    enum class Reply : uint8_t {
        Response,
        Closed,
        Timeout,
    };

    // Appends the server's next bytes to `buffered_`.
    [[nodiscard]] Reply readMore()
    {
        auto buf = std::array<char, 4096>{};
        auto const n = recv(sock_, std::data(buf), static_cast<int>(std::size(buf)), 0);
        if (n > 0) {
            buffered_.append(std::data(buf), static_cast<size_t>(n));
            return Reply::Response;
        }
        if (n == 0) {
            return Reply::Closed;
        }

        auto const err = sockerrno;
#ifdef _WIN32
        auto const timed_out = err == WSAETIMEDOUT || err == WSAEWOULDBLOCK;
#else
        auto const timed_out = err == EAGAIN || err == EWOULDBLOCK;
#endif
        return timed_out ? Reply::Timeout : Reply::Closed;
    }

    // Reads one complete response that has a Content-Length header.
    void expectResponse(std::string_view const status, std::string_view const body_substr = {})
    {
        while (!buffered_.contains("\r\n\r\n"sv)) {
            ASSERT_EQ(Reply::Response, readMore()) << buffered_;
        }

        auto const headers = buffered_.substr(0U, buffered_.find("\r\n\r\n"sv));
        auto const body_start = std::size(headers) + 4U;

        auto content_length = size_t{ 0U };
        auto walk = std::string_view{ headers };
        auto line = std::string_view{};
        while (tr_strv_sep(&walk, &line, '\n')) {
            if (auto const parsed = tr_httpParseHeaderLine(line); parsed && tr_strlower(parsed->first) == "content-length"sv) {
                content_length = tr_num_parse<size_t>(parsed->second).value_or(0U);
            }
        }

        while (std::size(buffered_) < body_start + content_length) {
            ASSERT_EQ(Reply::Response, readMore()) << buffered_;
        }

        auto const body = buffered_.substr(body_start, content_length);
        buffered_.erase(0U, body_start + content_length);
        EXPECT_TRUE(headers.starts_with(fmt::format("HTTP/1.1 {}", status))) << headers;
        EXPECT_TRUE(body.contains(body_substr)) << body;
    }

    // The parser rejects bad input (400 or 413) before handle_request() runs (403).
    // If the server closes with unread input, the client may only see a reset.
    void expectParserRejection()
    {
        while (!buffered_.contains("\r\n"sv)) {
            auto const reply = readMore();
            ASSERT_NE(Reply::Timeout, reply) << "server kept the connection open";
            if (reply == Reply::Closed) {
                return;
            }
        }

        EXPECT_TRUE(buffered_.starts_with("HTTP/1.1 400"sv) || buffered_.starts_with("HTTP/1.1 413"sv)) << buffered_;
    }

    [[nodiscard]] static std::string makeRequest(
        std::string_view const request_line,
        std::string_view const headers = {},
        std::string_view const body = {})
    {
        return fmt::format("{} HTTP/1.1\r\nHost: localhost\r\n{}\r\n{}", request_line, headers, body);
    }

    [[nodiscard]] static std::string makeChunkedPost(std::string_view const body)
    {
        return makeRequest(PostRpc, "Transfer-Encoding: chunked\r\n"sv, body);
    }

    static auto constexpr GetRpc = "GET /transmission/rpc"sv;
    static auto constexpr PostRpc = "POST /transmission/rpc"sv;

    std::string buffered_;
    uint16_t port_ = 0U;
    tr_socket_t sock_ = TR_BAD_SOCKET;
};

class RpcFramingWhitelistedTest : public RpcFramingTest
{
protected:
    void configureRpcSettings() override
    {
        RpcFramingTest::configureRpcSettings();
        settings().insert_or_assign(TR_KEY_rpc_whitelist, "127.0.0.1"sv);
        settings().insert_or_assign(TR_KEY_rpc_host_whitelist_enabled, false);
    }

    [[nodiscard]] std::string sessionIdHeader() const
    {
        return fmt::format("{}: {}\r\n", TrRpcSessionIdHeader, session_->sessionId());
    }

    [[nodiscard]] std::string makeSessionGet() const
    {
        auto const headers = fmt::format("{}Content-Length: {}\r\n", sessionIdHeader(), std::size(SessionGet));
        return makeRequest(PostRpc, headers, SessionGet);
    }

    static auto constexpr SessionGet = R"({"method":"session-get"})"sv;
    static auto constexpr Success = R"("result":"success")"sv;
};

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

TEST_F(RpcServerTest, unixSocketAddressKeepsWhitelistSettings)
{
    auto settings = tr_sessionGetSettings(session_);
    settings.insert_or_assign(TR_KEY_rpc_enabled, false); // so that nothing binds the path
    settings.insert_or_assign(TR_KEY_rpc_bind_address, "unix:rpc.sock"sv);
    settings.insert_or_assign(TR_KEY_rpc_whitelist_enabled, true);
    settings.insert_or_assign(TR_KEY_rpc_host_whitelist_enabled, true);
    tr_sessionSet(session_, settings);

    auto const kept = tr_sessionGetSettings(session_);
    EXPECT_EQ(true, kept.value_if<bool>(TR_KEY_rpc_whitelist_enabled));
    EXPECT_EQ(true, kept.value_if<bool>(TR_KEY_rpc_host_whitelist_enabled));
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

TEST_F(RpcFramingTest, smallRequestReachesWhitelistCheck)
{
    ASSERT_TRUE(connectToServer());
    sendAll(makeRequest(GetRpc));
    expectResponse("403"sv);
}

TEST_F(RpcFramingTest, oversizedInputIsRejected)
{
    auto const digits = std::string(size_t{ 1024U } * 1024U, '0');
    auto many_headers = std::string{};
    for (auto i = 0; i < 4000; ++i) {
        many_headers.append("X-Header: 0123456789abcdef\r\n"sv);
    }

    auto const cases = std::to_array<std::pair<std::string_view, std::string>>({
        { "unterminated request line"sv, "GET /" + digits },
        { "unterminated header"sv, fmt::format("{} HTTP/1.1\r\nX-Pad: {}", GetRpc, digits) },
        { "many headers"sv, makeRequest(GetRpc, many_headers) },
        { "body"sv, makeRequest(PostRpc, "Content-Length: 1073741824\r\n"sv, "{}"sv) },
        { "unterminated chunk-size line"sv, makeChunkedPost(digits) },
        { "65-byte chunk-size line"sv, makeChunkedPost(std::string(64U, '0') + "5\r\nhello\r\n0\r\n\r\n") },
        { "second chunk-size line"sv, makeChunkedPost("5\r\nhello\r\n" + digits) },
        { "chunk-size line after a NUL"sv, makeChunkedPost("\0\r\n\r\n"s + digits) },
        { "trailers"sv, makeChunkedPost("0\r\nX-Trailer: " + digits) },
    });
    for (auto const& [name, request] : cases) {
        SCOPED_TRACE(name);
        ASSERT_TRUE(connectToServer());
        sendAll(request);
        expectParserRejection();
    }
}

TEST_F(RpcFramingTest, unterminatedChunkSizeLineInSmallWritesIsRejected)
{
    ASSERT_TRUE(connectToServer());

    sendAll(makeChunkedPost({}));
    for (auto i = 0; i < 6; ++i) {
        sendAll("0000000000000000"sv);
        std::this_thread::sleep_for(5ms);
    }

    expectParserRejection();
}

// Accepting only plain framing keeps the inspector in step with every libevent version.
TEST_F(RpcFramingTest, unusualFramingIsRejected)
{
    auto const cases = std::to_array<std::string>({
        makeRequest(PostRpc, "Transfer-Encoding: gzip, chunked\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding: chunked, gzip\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding:\tchunked\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding:\r\n chunked\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding: chunked\r\n , gzip\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding: chunked\r\nTransfer-Encoding: gzip\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding: chunked\r\nContent-Length: 5\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding: chunked\0, gzip\r\n"sv),
        makeRequest(PostRpc, "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n"sv),
        makeRequest(PostRpc, "Content-Length: 5\r\nContent-Length: 5\r\n"sv),
        makeRequest(PostRpc, "Content-Length:\r\n 5\r\n"sv),
        makeRequest(PostRpc, "Content-Length: -0\r\n"sv),
        makeRequest(PostRpc, "Content-Length: +5\r\n"sv),
        makeRequest(PostRpc, "Content-Length: 5, 5\r\n"sv),
        makeRequest(PostRpc, "Content-Length: 18446744073709551616\r\n"sv),
        makeRequest(PostRpc, "Content-Length:\r\n"sv),
        makeRequest(PostRpc, "Transfer-Encoding: chunked\r\n\0X: y\r\n"sv),
        makeRequest(GetRpc, "Transfer-Encoding: chunked\r\n"sv),
        makeRequest(GetRpc, "Content-Length: 5\r\n"sv),
        makeRequest("PROPFIND /transmission/rpc"sv, "Transfer-Encoding: chunked\r\n"sv),
        makeRequest("CONNECT example.com:80"sv),
    });
    for (auto const& request : cases) {
        SCOPED_TRACE(request);
        ASSERT_TRUE(connectToServer());
        sendAll(request);
        expectResponse("400"sv);
    }

    for (auto const body : { "5\nhello\r\n0\r\n\r\n"sv, "0x5\r\n"sv, "-0\r\n"sv, "5;ext\r\n"sv }) {
        SCOPED_TRACE(body);
        ASSERT_TRUE(connectToServer());
        sendAll(makeChunkedPost(body));
        expectResponse("413"sv);
    }
}

TEST_F(RpcFramingTest, plainFramingIsAccepted)
{
    ASSERT_TRUE(connectToServer());

    for (
        auto const& request : {
            makeRequest(GetRpc, "Content-Length: 0\r\n"sv),
            makeRequest(PostRpc, fmt::format("Content-Length: {}6\r\n", std::string(64U, '0')), "a\r\nb\r\n"sv),
            makeRequest(PostRpc, "transfer-encoding: CHUNKED\r\n"sv, "5 \r\nhello\r\n0\r\n\r\n"sv),
            // A chunk that arrives in several reads
            makeChunkedPost(fmt::format("30d40\r\n{}\r\n0\r\n\r\n", std::string(200000U, ' '))),
            makeRequest(PostRpc, "X-Folded: a\r\n b\r\nContent-Length: 5\r\n"sv, "hello"sv),
        }) {
        SCOPED_TRACE(request);
        sendAll(request);
        expectResponse("403"sv);
    }

    // Still in step with libevent, so the limit holds.
    sendAll(makeChunkedPost(std::string(1024U, '0')));
    expectParserRejection();
}

TEST_F(RpcFramingTest, pipelinedRequestLargerThanReadCapIsAnswered)
{
    ASSERT_TRUE(connectToServer());

    auto const large_body = std::string(size_t{ 1024U } * 1024U, ' ');
    auto const large_post = makeRequest(PostRpc, fmt::format("Content-Length: {}\r\n", std::size(large_body)), large_body);
    sendAll(makeRequest(GetRpc) + large_post + large_post);
    expectResponse("403"sv);
    expectResponse("403"sv);
    expectResponse("403"sv);
}

TEST_F(RpcFramingTest, badRequestBehindPipelinedRequestIsRejected)
{
    ASSERT_TRUE(connectToServer());

    sendAll(makeRequest(GetRpc) + makeChunkedPost(std::string(1024U, '0')));
    expectResponse("403"sv);
    expectParserRejection();
}

TEST_F(RpcFramingWhitelistedTest, validChunkedPostAndKeepAliveSucceed)
{
    ASSERT_TRUE(connectToServer());

    // Two chunks and a trailer
    auto const chunk1 = R"({"method":"session-)"sv;
    auto const chunk2 = R"(get"})"sv;
    sendAll(makeRequest(
        PostRpc,
        sessionIdHeader() + "Transfer-Encoding: chunked\r\n",
        fmt::format(
            "{:x}\r\n{}\r\n{:x}\r\n{}\r\n0\r\nX-Trailer: ok\r\n\r\n",
            std::size(chunk1),
            chunk1,
            std::size(chunk2),
            chunk2)));
    expectResponse("200"sv, Success);

    // Later requests on the same connection
    sendAll(makeSessionGet());
    expectResponse("200"sv, Success);

    sendAll(makeRequest(GetRpc, sessionIdHeader()));
    expectResponse("405"sv);

    sendAll(makeChunkedPost(std::string(1024U, '0')));
    expectParserRejection();
}

TEST_F(RpcFramingWhitelistedTest, chunkSizeLineAtExactLimitSplitAcrossWritesSucceeds)
{
    ASSERT_TRUE(connectToServer());

    sendAll(makeRequest(
        PostRpc,
        sessionIdHeader() + "Transfer-Encoding: chunked\r\n",
        fmt::format("{:064x}\r", std::size(SessionGet))));
    std::this_thread::sleep_for(5ms);
    sendAll(fmt::format("\n{}\r\n0\r\n\r\n", SessionGet));
    expectResponse("200"sv, Success);
}

TEST_F(RpcFramingWhitelistedTest, runtimeMaxRequestBodySizeUpdateAndClamp)
{
    // Lowering the limit at runtime rejects a body above the new cap.
    session_->set_max_request_body_size(size_t{ 8U });
    blockingRunInSessionThread([] {});

    ASSERT_TRUE(connectToServer());
    sendAll(makeSessionGet());
    expectParserRejection();

    // Values above ev_ssize_t's maximum still allow normal requests.
    session_->set_max_request_body_size(std::numeric_limits<size_t>::max());
    blockingRunInSessionThread([] {});

    ASSERT_TRUE(connectToServer());
    sendAll(makeSessionGet());
    expectResponse("200"sv, Success);
}

} // namespace tr::test
