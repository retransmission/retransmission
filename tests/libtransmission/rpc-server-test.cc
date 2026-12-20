// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/constants.h>
#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/session.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/utils.h>
#include <libtransmission/web-utils.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

class RpcServerTest : public SessionTest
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

    [[nodiscard]] bool connectToServer(int const timeout_secs = 5)
    {
        closeSocket();
        auto const connected = waitFor(
            [this] {
                sock_ = socket(AF_INET, SOCK_STREAM, 0);
                if (!is_valid_socket(sock_)) {
                    return false;
                }

                auto [addr, addrlen] = tr_socket_address::to_sockaddr(
                    *tr_address::from_string("127.0.0.1"sv),
                    tr_port::from_host(port_));
                if (connect(sock_, reinterpret_cast<sockaddr const*>(&addr), addrlen) == 0) {
                    return true;
                }

                closeSocket();
                return false;
            },
            5000);
        if (!connected) {
            return false;
        }

        setSocketTimeouts(timeout_secs);
        auto const one = 1;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char const*>(&one), sizeof(one));
        return true;
    }

    void setSocketTimeouts(int const secs) const
    {
#ifdef _WIN32
        auto const timeout = static_cast<DWORD>(secs) * 1000U;
#else
        auto const timeout = timeval{ .tv_sec = secs, .tv_usec = 0 };
#endif
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout));
        setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<char const*>(&timeout), sizeof(timeout));
    }

    [[nodiscard]] bool waitReadable(int const msecs) const
    {
#ifdef _WIN32
        auto pfd = WSAPOLLFD{ .fd = sock_, .events = POLLRDNORM, .revents = 0 };
        return WSAPoll(&pfd, 1U, msecs) > 0;
#else
        auto pfd = pollfd{ .fd = sock_, .events = POLLIN, .revents = 0 };
        return poll(&pfd, 1U, msecs) > 0;
#endif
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

    // Waits for the server to answer or hang up.
    [[nodiscard]] Reply readReply(std::string& response) const
    {
        auto buf = std::array<char, 4096>{};
        for (;;) {
            auto const n = recv(sock_, std::data(buf), static_cast<int>(std::size(buf)), 0);
            if (n > 0) {
                response.append(std::data(buf), static_cast<size_t>(n));
                if (response.contains("\r\n"sv)) {
                    return Reply::Response;
                }
                continue;
            }

            if (!std::empty(response)) {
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
    }

    // Reads one complete HTTP/1.1 response with a Content-Length header from `buffered` / `sock_`.
    [[nodiscard]] bool readFullHttpResponse(std::string& buffered, std::string& headers, std::string& body) const
    {
        auto buf = std::array<char, 4096>{};
        auto header_end = std::string::npos;
        while ((header_end = buffered.find("\r\n\r\n"sv)) == std::string::npos) {
            auto const n = recv(sock_, std::data(buf), static_cast<int>(std::size(buf)), 0);
            if (n <= 0) {
                return false;
            }
            buffered.append(std::data(buf), static_cast<size_t>(n));
        }

        headers = buffered.substr(0, header_end);
        auto const body_start = header_end + 4U;

        auto content_length = size_t{ 0U };
        auto walk = std::string_view{ headers };
        auto line = std::string_view{};
        while (tr_strv_sep(&walk, &line, '\n')) {
            if (auto const parsed = tr_httpParseHeaderLine(line); parsed && tr_strlower(parsed->first) == "content-length"sv) {
                if (auto const len = tr_num_parse<size_t>(parsed->second); len) {
                    content_length = *len;
                }
            }
        }

        while (std::size(buffered) < body_start + content_length) {
            auto const n = recv(sock_, std::data(buf), static_cast<int>(std::size(buf)), 0);
            if (n <= 0) {
                return false;
            }
            buffered.append(std::data(buf), static_cast<size_t>(n));
        }

        body = buffered.substr(body_start, content_length);
        buffered.erase(0, body_start + content_length);
        return true;
    }

    // The parser rejects oversized input (400 or 413) before handle_request() runs (403).
    void expectParserRejection(std::string_view const timeout_msg, std::string initial = {}) const
    {
        auto const reply = initial.contains("\r\n"sv) ? Reply::Response : readReply(initial);
        ASSERT_NE(Reply::Timeout, reply) << timeout_msg;
        if (reply == Reply::Response) {
            EXPECT_TRUE(initial.starts_with("HTTP/1.1 400"sv) || initial.starts_with("HTTP/1.1 413"sv)) << initial;
        }
    }

    void sendAndExpectRejection(std::string_view const request, std::string_view const timeout_msg) const
    {
        sendAll(request);
        expectParserRejection(timeout_msg);
    }

    uint16_t port_ = 0U;
    tr_socket_t sock_ = TR_BAD_SOCKET;
};

class RpcServerWhitelistedTest : public RpcServerTest
{
protected:
    void configureRpcSettings() override
    {
        RpcServerTest::configureRpcSettings();
        settings().insert_or_assign(TR_KEY_rpc_whitelist, "127.0.0.1"sv);
        settings().insert_or_assign(TR_KEY_rpc_host_whitelist_enabled, false);
    }
};

} // namespace

TEST_F(RpcServerTest, smallRequestReachesWhitelistCheck)
{
    ASSERT_TRUE(connectToServer());

    sendAll("GET /transmission/rpc HTTP/1.1\r\nHost: localhost\r\n\r\n"sv);

    auto response = std::string{};
    ASSERT_EQ(Reply::Response, readReply(response));
    EXPECT_TRUE(response.starts_with("HTTP/1.1 403"sv)) << response;
}

TEST_F(RpcServerTest, oversizedRequestLineIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "GET /"sv };
    request.append(size_t{ 1024U } * 1024U, 'a');
    sendAndExpectRejection(request, "server kept buffering the unterminated request line"sv);
}

TEST_F(RpcServerTest, oversizedHeaderIsRejectedBeforeWhitelistCheck)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "GET /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nX-Pad: "sv };
    request.append(size_t{ 1024U } * 1024U, 'a');
    sendAndExpectRejection(request, "server kept buffering the unterminated header"sv);
}

TEST_F(RpcServerTest, manyHeadersOverLimitAreRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "GET /transmission/rpc HTTP/1.1\r\nHost: localhost\r\n"sv };
    for (auto i = 0; i < 4000; ++i) {
        request.append("X-Header: 0123456789abcdef\r\n"sv);
    }
    request.append("\r\n"sv);
    sendAndExpectRejection(request, "server kept buffering headers past the limit"sv);
}

TEST_F(RpcServerTest, oversizedBodyIsRejected)
{
    ASSERT_TRUE(connectToServer());

    sendAndExpectRejection(
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1073741824\r\n\r\n"
        R"({"method":"session-get"})"sv,
        "server waited for the oversized body"sv);
}

TEST_F(RpcServerTest, unterminatedChunkSizeLineIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    request.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request, "server kept buffering the unterminated chunk-size line"sv);
}

TEST_F(RpcServerTest, chunkSizeLineOneByteOverLimitIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    request.append(size_t{ 64U }, '0');
    request.append("5\r\nhello\r\n0\r\n\r\n"sv);
    sendAndExpectRejection(request, "server accepted a 65-byte chunk-size line"sv);
}

TEST_F(RpcServerTest, unterminatedChunkSizeLineInSmallWritesIsRejected)
{
    ASSERT_TRUE(connectToServer());

    sendAll("POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv);
    for (auto i = 0; i < 16; ++i) {
        sendAll("0000000000000000"sv);
        std::this_thread::sleep_for(5ms);
    }

    expectParserRejection("server kept buffering incremental chunk-size bytes"sv);
}

TEST_F(RpcServerTest, oversizedSecondChunkSizeLineIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n"sv
    };
    request.append(size_t{ 1024U }, '0');
    sendAndExpectRejection(request, "server kept buffering the second chunk-size line"sv);
}

TEST_F(RpcServerTest, oversizedChunkedTrailersAreRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nX-Trailer: "sv
    };
    request.append(size_t{ 128U } * 1024U, 'a');
    sendAndExpectRejection(request, "server kept buffering oversized chunked trailers"sv);
}

TEST_F(RpcServerTest, bareLfChunkSizeLineIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    for (auto i = 0; i < 1000; ++i) {
        request.append("0\n"sv);
    }
    sendAndExpectRejection(request, "server kept buffering bare-LF chunk-size lines"sv);
}

TEST_F(RpcServerTest, getWithUnterminatedChunkSizeLineIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "GET /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    request.append(size_t{ 1024U }, '0');
    sendAndExpectRejection(request, "server kept buffering GET chunk-size line"sv);
}

TEST_F(RpcServerTest, nulPrefixedChunkSizeLineDoesNotBypassLimit)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    request.append("\0\r\n\r\n"sv);
    request.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request, "NUL-prefixed chunk-size line bypassed the limit"sv);
}

TEST_F(RpcServerTest, nulInHeadersDoesNotBypassChunkSizeLimit)
{
    // NUL in Transfer-Encoding value truncates the value in libevent.
    ASSERT_TRUE(connectToServer());
    auto request1 = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked"sv };
    request1.append("\0, x\r\n\r\n"sv);
    request1.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request1, "NUL-truncated Transfer-Encoding value bypassed the limit"sv);

    // NUL at the start of a header line ends headers early in libevent.
    ASSERT_TRUE(connectToServer());
    auto request2 = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"sv };
    request2.append("\0X-After: 1\r\n"sv);
    request2.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request2, "NUL-prefixed header line bypassed the limit"sv);
}

TEST_F(RpcServerTest, multiValueTransferEncodingChunkSizeLineIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"sv
    };
    request.append(size_t{ 1024U }, '0');
    sendAll(request);

    // libevent 2.1.13 enters chunked mode and rejects (413/400/closed);
    // libevent 2.1.12 treats "gzip, chunked" as non-chunked (403 on req 1, then rejects trailing bytes).
    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    if (readFullHttpResponse(buffered, headers, body) && headers.starts_with("HTTP/1.1 403"sv)) {
        expectParserRejection("server kept buffering trailing bytes after multi-value TE"sv, std::move(buffered));
    } else {
        auto initial = std::empty(headers) ? std::move(buffered) : std::move(headers);
        expectParserRejection("server kept buffering multi-value TE chunk-size line"sv, std::move(initial));
    }
}

TEST_F(RpcServerTest, leadingZeroContentLengthDoesNotBypassChunkSizeLimit)
{
    ASSERT_TRUE(connectToServer());

    auto const body1 = "a\r\nb\r\n"sv;
    auto const padded_len = std::string(size_t{ 64U }, '0') + std::to_string(std::size(body1));
    sendAll(
        fmt::format(
            "POST /transmission/rpc HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Content-Length: {}\r\n"
            "\r\n"
            "{}",
            padded_len,
            body1));

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 403"sv)) << headers;
    EXPECT_FALSE(headers.contains("Connection: close"sv)) << headers;

    auto req2 = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    req2.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(req2, "chunked request after leading-zero Content-Length bypassed the limit"sv);
}

TEST_F(RpcServerTest, connectWithExpectAndPipelinedChunkedRequestIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "CONNECT example.com:80 HTTP/1.1\r\n"
        "Host: example.com:80\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Expect: foo\r\n"
        "\r\n"
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"sv
    };
    request.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request, "CONNECT request allowed pipelined chunk-size line to bypass the limit"sv);
}

TEST_F(RpcServerTest, negativeZeroAndDuplicateContentLengthDoNotBypassLimit)
{
    auto const neg_zero = "-"s + std::string(size_t{ 65U }, '0');

    // Single negative-zero Content-Length stays synced on keep-alive and guards Request 2.
    ASSERT_TRUE(connectToServer());
    sendAll(
        fmt::format(
            "POST /transmission/rpc HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Content-Length: {}\r\n"
            "\r\n",
            neg_zero));

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 403"sv)) << headers;
    EXPECT_FALSE(headers.contains("Connection: close"sv)) << headers;

    auto req2 = std::string{ "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv };
    req2.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(req2, "chunked request after negative-zero Content-Length bypassed the limit"sv);

    // Duplicate Content-Length is rejected on Request 1 before Request 2 can be parsed.
    ASSERT_TRUE(connectToServer());
    auto dup_req = fmt::format(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: {}\r\n"
        "Content-Length: 999999999\r\n"
        "\r\n"
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n",
        neg_zero);
    dup_req.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(dup_req, "duplicate Content-Length request was not rejected"sv);
}

TEST_F(RpcServerTest, transferEncodingWithContentLengthDoesNotBypassLimit)
{
    // Single request with Transfer-Encoding: chunked + Content-Length (both orders).
    for (
        auto const header_block : {
            "Transfer-Encoding: chunked\r\nContent-Length: 5\r\n"sv,
            "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n"sv,
        }) {
        ASSERT_TRUE(connectToServer());
        auto request = fmt::format("POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\n{}\r\n", header_block);
        request.append(size_t{ 1024U } * 1024U, '0');
        sendAndExpectRejection(request, "TE+CL request allowed chunk-size line to bypass the limit"sv);
    }

    // Multi-value TE + Content-Length pipelined with a chunked Request 2.
    ASSERT_TRUE(connectToServer());
    auto request = std::string{
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: gzip, chunked\r\n"
        "Content-Length: 18\r\n"
        "\r\n"
        "7fffffffffffffff\r\n"
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"sv
    };
    request.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request, "TE+CL pipelined request was not rejected"sv);
}

TEST_F(RpcServerTest, multiValueTransferEncodingSplitPipelinedChunkedRequestIsRejected)
{
    ASSERT_TRUE(connectToServer());

    // Write 1: multi-value TE plus the first byte of a pipelined Request 2.
    sendAll(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: gzip, chunked\r\n"
        "\r\n"
        "P"sv);

    // libevent 2.1.12 treats "gzip, chunked" as non-chunked and answers 403
    // immediately while buffering 'P' for Request 2; libevent 2.1.13+ enters
    // chunked mode and waits for the rest of the chunk-size line.
    // Poll instead of timing out recv() so the socket stays usable on Winsock.
    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    auto got_reply1 = false;
    if (waitReadable(250)) {
        got_reply1 = readFullHttpResponse(buffered, headers, body);
        if (got_reply1) {
            EXPECT_TRUE(headers.starts_with("HTTP/1.1 403"sv)) << headers;
        }
    }

    auto write2 = std::string{
        "OST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"sv
    };
    write2.append(size_t{ 1024U } * 1024U, '0');
    sendAll(write2);

    if (!got_reply1 && readFullHttpResponse(buffered, headers, body) && headers.starts_with("HTTP/1.1 403"sv)) {
        expectParserRejection("split pipelined chunked request after multi-value TE was not rejected"sv, std::move(buffered));
    } else {
        auto initial = got_reply1 || std::empty(headers) ? std::move(buffered) : std::move(headers);
        expectParserRejection("split pipelined chunked request after multi-value TE was not rejected"sv, std::move(initial));
    }
}

TEST_F(RpcServerTest, bareLfChunkSizeWithPipelinedChunkedRequestIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "14 \n"
        "AAAAAAAAAAAAAAAAAAAA0 \n"
        "\n"
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "X: 7fffffffffffffff\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"sv
    };
    request.append(size_t{ 1024U } * 1024U, '0');
    sendAndExpectRejection(request, "bare-LF chunk-size line allowed pipelined chunked request to bypass the limit"sv);
}

TEST_F(RpcServerTest, multiValueTransferEncodingPipelinedWithBadChunkedRequestIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: gzip, chunked\r\n\r\n"
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv
    };
    request.append(size_t{ 1024U } * 1024U, '0');
    sendAll(request);

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    if (readFullHttpResponse(buffered, headers, body) && headers.starts_with("HTTP/1.1 403"sv)) {
        // On libevent 2.1.12, the inspector detached on the multi-value TE mismatch,
        // so the server must close the connection rather than parse Request 2 unguarded.
        expectParserRejection("pipelined chunked request after multi-value TE was not rejected"sv, std::move(buffered));
    } else {
        auto initial = std::empty(headers) ? std::move(buffered) : std::move(headers);
        expectParserRejection("multi-value TE pipelined request was not rejected"sv, std::move(initial));
    }
}

TEST_F(RpcServerTest, pipelinedBadChunkedRequestIsRejectedEvenWithTrailingBytes)
{
    ASSERT_TRUE(connectToServer());

    auto request = std::string{
        "GET /transmission/rpc HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "POST /transmission/rpc HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"sv
    };
    request.append(size_t{ 1024U }, '0');
    sendAll(request);
    // Send extra bytes while Reply 1 is in flight to ensure the rejection trigger is preserved.
    sendAll("0000000000000000"sv);

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 403"sv)) << headers;

    expectParserRejection("pipelined oversized chunk-size request was not rejected"sv, std::move(buffered));
}

TEST_F(RpcServerTest, contentLengthObsFoldFollowedByBadChunkedRequestIsRejected)
{
    ASSERT_TRUE(connectToServer());

    auto const body1 = "0123456789abcdef"sv;
    auto request = fmt::format(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length:\r\n"
        " {}\r\n"
        "\r\n"
        "{}"
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n",
        std::size(body1),
        body1);
    request.append(size_t{ 1024U }, '0');
    sendAll(request);

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 403"sv)) << headers;

    expectParserRejection("chunked request after obs-folded Content-Length was not rejected"sv, std::move(buffered));
}

TEST_F(RpcServerWhitelistedTest, validChunkedPostAndKeepAliveSucceed)
{
    ASSERT_TRUE(connectToServer());

    auto const session_id = std::string{ session_->sessionId() };
    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};

    // Request 1: multi-chunk POST with a trailer header.
    auto const chunk1 = R"({"method":"session-)"sv;
    auto const chunk2 = R"(get"})"sv;
    auto const req1 = fmt::format(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "{}: {}\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "{:x}\r\n{}\r\n"
        "{:x}\r\n{}\r\n"
        "0\r\n"
        "X-Trailer: ok\r\n"
        "\r\n",
        TrRpcSessionIdHeader,
        session_id,
        std::size(chunk1),
        chunk1,
        std::size(chunk2),
        chunk2);
    sendAll(req1);

    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 200"sv)) << headers;
    EXPECT_TRUE(body.contains(R"("result":"success")")) << body;

    // Request 2: fixed Content-Length POST on the same keep-alive connection.
    auto const payload = R"({"method":"session-get"})"sv;
    auto const req2 = fmt::format(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "{}: {}\r\n"
        "Content-Length: {}\r\n"
        "\r\n"
        "{}",
        TrRpcSessionIdHeader,
        session_id,
        std::size(payload),
        payload);
    sendAll(req2);

    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 200"sv)) << headers;
    EXPECT_TRUE(body.contains(R"("result":"success")")) << body;

    // Request 3: bodyless GET on the same keep-alive connection (405 Method Not Allowed on /rpc).
    auto const req3 = fmt::format(
        "GET /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "{}: {}\r\n"
        "\r\n",
        TrRpcSessionIdHeader,
        session_id);
    sendAll(req3);

    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 405"sv)) << headers;

    // Request 4: oversized chunk-size line on the same keep-alive connection is still rejected.
    auto req4 = fmt::format(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "{}: {}\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n",
        TrRpcSessionIdHeader,
        session_id);
    req4.append(size_t{ 1024U }, '0');
    sendAndExpectRejection(req4, "keep-alive chunked request was not rejected"sv);
}

TEST_F(RpcServerWhitelistedTest, chunkSizeLineAtExactLimitSplitAcrossWritesSucceeds)
{
    ASSERT_TRUE(connectToServer());

    auto const session_id = std::string{ session_->sessionId() };
    auto const payload = R"({"method":"session-get"})"sv;
    auto const hex_len = fmt::format("{:x}", std::size(payload));
    auto const padded_size = std::string(size_t{ 64U } - std::size(hex_len), '0') + hex_len;
    ASSERT_EQ(64U, std::size(padded_size));

    auto const part1 = fmt::format(
        "POST /transmission/rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "{}: {}\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "{}\r",
        TrRpcSessionIdHeader,
        session_id,
        padded_size);
    auto const part2 = fmt::format("\n{}\r\n0\r\n\r\n", payload);

    sendAll(part1);
    std::this_thread::sleep_for(5ms);
    sendAll(part2);

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 200"sv)) << headers;
    EXPECT_TRUE(body.contains(R"("result":"success")")) << body;
}

TEST_F(RpcServerWhitelistedTest, runtimeMaxRequestBodySizeUpdateAndClamp)
{
    auto const session_id = std::string{ session_->sessionId() };

    // Lowering the limit at runtime rejects a body above the new cap.
    session_->set_max_request_body_size(64U);
    blockingRunInSessionThread([] {});

    ASSERT_TRUE(connectToServer());
    auto const large_body = std::string(128U, ' ');
    sendAndExpectRejection(
        fmt::format(
            "POST /transmission/rpc HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "{}: {}\r\n"
            "Content-Length: {}\r\n"
            "\r\n"
            "{}",
            TrRpcSessionIdHeader,
            session_id,
            std::size(large_body),
            large_body),
        "runtime body size cap was not enforced"sv);

    // Values above ev_ssize_t::max() clamp cleanly and still allow normal requests.
    session_->set_max_request_body_size(std::numeric_limits<size_t>::max());
    blockingRunInSessionThread([] {});

    ASSERT_TRUE(connectToServer());
    auto const payload = R"({"method":"session-get"})"sv;
    sendAll(
        fmt::format(
            "POST /transmission/rpc HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "{}: {}\r\n"
            "Content-Length: {}\r\n"
            "\r\n"
            "{}",
            TrRpcSessionIdHeader,
            session_id,
            std::size(payload),
            payload));

    auto buffered = std::string{};
    auto headers = std::string{};
    auto body = std::string{};
    ASSERT_TRUE(readFullHttpResponse(buffered, headers, body));
    EXPECT_TRUE(headers.starts_with("HTTP/1.1 200"sv)) << headers;
    EXPECT_TRUE(body.contains(R"("result":"success")")) << body;
}

} // namespace tr::test
