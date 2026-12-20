// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring> /* for strcspn() */
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/http.h>
#include <event2/listener.h>
#include <event2/util.h>

#include <fmt/chrono.h>
#include <fmt/format.h>

#include <small/map.hpp>

#define ZLIB_CONST
#include <zlib.h>

#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h" /* tr_ssha1_matches() */
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/log.h"
#include "libtransmission/macros.h"
#include "libtransmission/net.h"
#include "libtransmission/platform.h" /* tr_getWebClientDir() */
#include "libtransmission/quark.h"
#include "libtransmission/rpc-server.h"
#include "libtransmission/rpcimpl.h"
#include "libtransmission/session.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h"
#include "libtransmission/variant.h"
#include "libtransmission/web-utils.h"

struct evbuffer;

/* session_id is used to make cross-site request forgery attacks difficult.
 * Don't disable this feature unless you really know what you're doing!
 * https://en.wikipedia.org/wiki/Cross-site_request_forgery
 * https://shiflett.org/articles/cross-site-request-forgeries
 * http://www.webappsec.org/lists/websecurity/archive/2008-04/msg00037.html */
#define REQUIRE_SESSION_ID

#define MY_REALM TR_PROJ_APPNAME_TITLECASE

using namespace std::literals;

namespace
{
auto constexpr TrUnixSocketPrefix = "unix:"sv;

/* The maximum size of a unix socket path is defined per-platform based on sockaddr_un.sun_path.
 * On Windows the fallback is the length of an ipv6 address. Subtracting one at the end is for
 * double counting null terminators from sun_path and TrUnixSocketPrefix. */
#ifdef _WIN32
auto inline constexpr TrUnixAddrStrLen = size_t{ INET6_ADDRSTRLEN };
#else
auto inline constexpr TrUnixAddrStrLen = size_t{ sizeof(std::declval<struct sockaddr_un>().sun_path) +
                                                 std::size(TrUnixSocketPrefix) };
#endif

enum tr_rpc_address_type : uint8_t { TR_RPC_INET_ADDR, TR_RPC_UNIX_ADDR };

class tr_unix_addr
{
public:
    [[nodiscard]] std::string to_string() const
    {
        return std::empty(unix_socket_path_) ? std::string(TrUnixSocketPrefix) : unix_socket_path_;
    }

    [[nodiscard]] bool from_string(std::string_view src)
    {
        if (!src.starts_with(TrUnixSocketPrefix)) {
            return false;
        }

        if (std::size(src) >= TrUnixAddrStrLen) {
            tr_logAddError(
                fmt::format(
                    "Unix socket path must be fewer than {count} characters (including '{prefix}' prefix)",
                    fmt::arg("count", TrUnixAddrStrLen - 1),
                    fmt::arg("prefix", TrUnixSocketPrefix)));
            return false;
        }
        unix_socket_path_ = src;
        return true;
    }

private:
    std::string unix_socket_path_;
};
} // namespace

class tr_rpc_address
{
public:
    tr_rpc_address()
        : inet_addr_{ tr_address::any(TR_AF_INET) }
    {
    }

    [[nodiscard]] constexpr auto is_unix_addr() const noexcept
    {
        return type_ == TR_RPC_UNIX_ADDR;
    }

    [[nodiscard]] constexpr auto is_inet_addr() const noexcept
    {
        return type_ == TR_RPC_INET_ADDR;
    }

    [[nodiscard]] bool from_string(std::string_view src)
    {
        if (auto address = tr_address::from_string(src); address.has_value()) {
            type_ = TR_RPC_INET_ADDR;
            inet_addr_ = address.value();
            return true;
        }

        if (unix_addr_.from_string(src)) {
            type_ = TR_RPC_UNIX_ADDR;
            return true;
        }

        return false;
    }

    [[nodiscard]] std::string to_string(tr_port port = {}) const
    {
        if (type_ == TR_RPC_UNIX_ADDR) {
            return unix_addr_.to_string();
        }

        if (std::empty(port)) {
            return inet_addr_.display_name();
        }
        return tr_socket_address::display_name(inet_addr_, port);
    }

private:
    tr_rpc_address_type type_ = TR_RPC_INET_ADDR;
    struct tr_address inet_addr_;
    class tr_unix_addr unix_addr_;
};

namespace
{
// Cap on the request line, headers, and trailers combined, enforced by
// libevent while parsing before handle_request() runs.
auto constexpr MaxRequestHeadersSize = ev_ssize_t{ 64 * 1024 };

// Cap on a single chunk-size line before its CRLF (a 64-bit hex size needs at
// most 16 hex digits).
auto constexpr MaxChunkSizeLine = size_t{ 64 };

// Idle read/write timeout on incoming HTTP connections.
auto constexpr RequestTimeoutSeconds = 60;
auto constexpr RequestTimeoutTv = timeval{ .tv_sec = RequestTimeoutSeconds, .tv_usec = 0 };

// Minimum interval between fallback sweeps of orphaned pre-dispatch entries.
auto constexpr InspectorSweepInterval = 10s;
auto constexpr InspectorExpiryMargin = 5s;

[[nodiscard]] constexpr ev_ssize_t clamp_max_body_size(size_t const size) noexcept
{
    return static_cast<ev_ssize_t>(std::min(size, static_cast<size_t>(std::numeric_limits<ev_ssize_t>::max())));
}

[[nodiscard]] constexpr char ascii_tolower(char const ch) noexcept
{
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] constexpr bool ascii_iequals(std::string_view const lhs, std::string_view const rhs) noexcept
{
    return std::size(lhs) == std::size(rhs) &&
        std::ranges::equal(lhs, rhs, [](char const a, char const b) { return ascii_tolower(a) == ascii_tolower(b); });
}

[[nodiscard]] constexpr std::string_view trim_ows(std::string_view sv) noexcept
{
    while (!std::empty(sv) && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1U);
    }
    while (!std::empty(sv) && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1U);
    }
    return sv;
}

// Matches libevent's evhttp_method_may_have_body() for non-CONNECT methods.
[[nodiscard]] constexpr bool method_may_have_body(std::string_view const request_line) noexcept
{
    auto const method = request_line.substr(0, request_line.find(' '));
    return method == "POST"sv || method == "PUT"sv || method == "PATCH"sv || method == "GET"sv || method == "DELETE"sv ||
        method == "OPTIONS"sv;
}

// Returns true if the final comma-separated transfer-coding in `value` is "chunked".
[[nodiscard]] constexpr bool transfer_encoding_ends_in_chunked(std::string_view value) noexcept
{
    if (auto const comma = value.rfind(','); comma != std::string_view::npos) {
        value.remove_prefix(comma + 1U);
    }
    value = trim_ows(value);
    auto const token = value.substr(0, value.find_first_of(" \t;"sv));
    return ascii_iequals(token, "chunked"sv);
}

[[nodiscard]] std::optional<uint64_t> parse_content_length(std::string_view value) noexcept
{
    auto const is_c_space = [](char const ch) {
        return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' || ch == '\r';
    };
    while (!std::empty(value) && is_c_space(value.front())) {
        value.remove_prefix(1U);
    }

    if (!std::empty(value) && value.front() == '-') {
        value.remove_prefix(1U);
        auto const all_zeros = !std::empty(value) && std::ranges::all_of(value, [](char const ch) { return ch == '0'; });
        return all_zeros ? std::optional<uint64_t>{ 0U } : std::nullopt;
    }

    if (!std::empty(value) && value.front() == '+') {
        value.remove_prefix(1U);
        if (std::empty(value) || value.front() < '0' || value.front() > '9') {
            return std::nullopt;
        }
    }

    // Strip redundant leading zeros so arbitrarily padded valid lengths fit on the stack.
    while (std::size(value) > 1U && value.front() == '0' && value[1U] >= '0' && value[1U] <= '9') {
        value.remove_prefix(1U);
    }

    auto buf = std::array<char, 64>{};
    if (std::empty(value) || std::size(value) >= std::size(buf)) {
        return std::nullopt;
    }

    std::ranges::copy(value, std::begin(buf));
    buf[std::size(value)] = '\0';

    char* endp = nullptr;
    auto const parsed = evutil_strtoll(std::data(buf), &endp, 10);
    if (endp == nullptr || *endp != '\0' || parsed < 0) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(parsed);
}

// Bounds chunk-size lines on incoming chunked requests via an evbuffer input
// callback, keeping libevent's native socket bufferevent intact while ensuring
// unterminated or oversized chunk-size lines are rejected regardless of
// libevent version.
class RpcInputInspector
{
public:
    enum class ActionKind : uint8_t {
        Keep,
        Detach,
        Reject,
    };

    struct Action {
        ActionKind kind = ActionKind::Keep;
        size_t prefix_len = 0U;
    };

    using Clock = std::chrono::steady_clock;

    [[nodiscard]] Action on_input(struct evbuffer* const buf, struct evbuffer_cb_info const* const info, Clock::time_point now)
    {
        last_activity_ = now;

        auto const cur_len = evbuffer_get_length(buf);
        auto remaining = std::min(info->n_added, cur_len);
        auto cur_pos = cur_len - remaining;

        // Fast-path fixed-length and chunk payload bytes in O(1) without
        // walking the evbuffer chain list via evbuffer_ptr_set().
        if (state_ == State::BodyFixed || state_ == State::ChunkData) {
            auto const skip = static_cast<size_t>(std::min<uint64_t>(remaining, remaining_));
            remaining -= skip;
            cur_pos += skip;
            remaining_ -= skip;
            if (remaining_ == 0U) {
                finish_body_bytes();
            }
            if (remaining == 0U) {
                return Action{};
            }
        }

        auto ptr = evbuffer_ptr{};
        if (evbuffer_ptr_set(buf, &ptr, cur_pos, EVBUFFER_PTR_SET) != 0) {
            return Action{ .kind = ActionKind::Detach };
        }

        while (remaining > 0U) {
            auto vecs = std::array<evbuffer_iovec, 8>{};
            auto const n_extents = evbuffer_peek(
                buf,
                static_cast<ev_ssize_t>(remaining),
                &ptr,
                std::data(vecs),
                static_cast<int>(std::size(vecs)));
            if (n_extents <= 0) {
                break;
            }

            auto const count = std::min(static_cast<size_t>(n_extents), std::size(vecs));
            auto advanced = size_t{ 0U };
            for (auto i = size_t{ 0U }; i < count && remaining > 0U; ++i) {
                auto const chunk_len = std::min(vecs[i].iov_len, remaining);
                auto span = std::string_view{ static_cast<char const*>(vecs[i].iov_base), chunk_len };
                remaining -= chunk_len;
                advanced += chunk_len;

                if (auto const action = feed(span, cur_pos); action.kind != ActionKind::Keep) {
                    return action;
                }
            }

            if (remaining > 0U && evbuffer_ptr_set(buf, &ptr, advanced, EVBUFFER_PTR_ADD) != 0) {
                return Action{ .kind = ActionKind::Detach };
            }
        }

        return Action{};
    }

    void mark_has_close_cb() noexcept
    {
        has_close_cb_ = true;
    }

    void reset_for_keep_alive() noexcept
    {
        reset_for_next_request();
        line_buf_ = {};
        pending_header_value_ = {};
    }

    [[nodiscard]] bool is_expired(Clock::time_point const now) const noexcept
    {
        return !has_close_cb_ &&
            (now - last_activity_) > (std::chrono::seconds{ RequestTimeoutSeconds } + InspectorExpiryMargin);
    }

private:
    enum class State : uint8_t {
        RequestLine,
        Headers,
        BodyFixed,
        ChunkSize,
        ChunkData,
        ChunkTrailers,
    };

    enum class PendingHeader : uint8_t {
        None,
        TransferEncoding,
        ContentLength,
    };

    void reset_for_next_request() noexcept
    {
        headers_bytes_ = 0U;
        pending_header_ = PendingHeader::None;
        pending_header_value_.clear();
        line_buf_.clear();
        state_ = State::RequestLine;
    }

    void finish_body_bytes() noexcept
    {
        if (state_ == State::BodyFixed) {
            reset_for_next_request();
        } else {
            line_buf_.clear();
            state_ = State::ChunkSize;
        }
    }

    void flush_pending_header() noexcept
    {
        if (pending_header_ == PendingHeader::TransferEncoding) {
            if (transfer_encoding_ends_in_chunked(pending_header_value_)) {
                is_chunked_ = true;
            }
        } else if (pending_header_ == PendingHeader::ContentLength) {
            content_length_ = parse_content_length(pending_header_value_);
        }

        pending_header_ = PendingHeader::None;
        pending_header_value_.clear();
    }

    [[nodiscard]] Action feed(std::string_view span, size_t& cur_pos)
    {
        while (!std::empty(span)) {
            switch (state_) {
            case State::RequestLine:
            case State::Headers:
            case State::ChunkTrailers:
                {
                    auto const nl = span.find('\n');
                    auto const part = nl == std::string_view::npos ? span : span.substr(0, nl);

                    // Allow +1 byte before '\n' so a trailing '\r' split across
                    // extents at the exact MaxRequestHeadersSize boundary does
                    // not prematurely detach before '\r' is stripped.
                    if (headers_bytes_ + std::size(line_buf_) + std::size(part) >
                        static_cast<size_t>(MaxRequestHeadersSize) + 1U) {
                        return Action{ .kind = ActionKind::Detach };
                    }

                    if (nl == std::string_view::npos) {
                        line_buf_.append(part);
                        cur_pos += std::size(part);
                        return Action{};
                    }

                    auto const wire_len = std::size(line_buf_) + std::size(part) + 1U;
                    auto raw_line = std::string_view{};
                    if (std::empty(line_buf_)) {
                        raw_line = part;
                    } else {
                        line_buf_.append(part);
                        raw_line = line_buf_;
                    }

                    span.remove_prefix(nl + 1U);
                    cur_pos += nl + 1U;

                    // Matches libevent's EVBUFFER_EOL_CRLF (strips at most one '\r').
                    if (!std::empty(raw_line) && raw_line.back() == '\r') {
                        raw_line.remove_suffix(1U);
                    }

                    headers_bytes_ += std::size(raw_line);
                    if (headers_bytes_ > static_cast<size_t>(MaxRequestHeadersSize)) {
                        return Action{ .kind = ActionKind::Detach };
                    }

                    // Libevent counts the full binary line in headers_size, then
                    // parses the line as a NUL-terminated C string.
                    auto const line = raw_line.substr(0, raw_line.find('\0'));

                    if (state_ == State::RequestLine) {
                        // evhttp_is_request_connection_close() always returns 0 for
                        // EVHTTP_REQ_CONNECT, even on error replies; reject before
                        // libevent parses the method so the connection closes cleanly.
                        if (line.substr(0, line.find(' ')) == "CONNECT"sv) {
                            auto const prefix_len = cur_pos >= wire_len ? cur_pos - wire_len : size_t{ 0U };
                            return Action{ .kind = ActionKind::Reject, .prefix_len = prefix_len };
                        }

                        may_have_body_ = method_may_have_body(line);
                        is_chunked_ = false;
                        seen_transfer_encoding_ = false;
                        seen_content_length_ = false;
                        content_length_.reset();
                        pending_header_ = PendingHeader::None;
                        pending_header_value_.clear();
                        state_ = State::Headers;
                    } else if (state_ == State::Headers) {
                        if (std::empty(line)) {
                            flush_pending_header();
                            if (may_have_body_ && is_chunked_) {
                                state_ = State::ChunkSize;
                            } else if (may_have_body_ && content_length_ && *content_length_ > 0U) {
                                remaining_ = *content_length_;
                                state_ = State::BodyFixed;
                            } else {
                                reset_for_next_request();
                            }
                        } else if (!inspect_header_line(line)) {
                            auto const prefix_len = cur_pos >= wire_len ? cur_pos - wire_len : size_t{ 0U };
                            return Action{ .kind = ActionKind::Reject, .prefix_len = prefix_len };
                        }
                    } else { // State::ChunkTrailers
                        if (std::empty(line)) {
                            reset_for_next_request();
                        }
                    }

                    line_buf_.clear();
                    break;
                }

            case State::BodyFixed:
            case State::ChunkData:
                {
                    auto const count = static_cast<size_t>(std::min<uint64_t>(std::size(span), remaining_));
                    span.remove_prefix(count);
                    cur_pos += count;
                    remaining_ -= count;
                    if (remaining_ == 0U) {
                        finish_body_bytes();
                    }
                    break;
                }

            case State::ChunkSize:
                {
                    while (!std::empty(span)) {
                        auto const ch = span.front();
                        span.remove_prefix(1U);
                        ++cur_pos;
                        line_buf_.push_back(ch);

                        if (line_buf_.ends_with("\r\n"sv)) {
                            auto const raw_line = std::string_view{ line_buf_ }.substr(0, std::size(line_buf_) - 2U);
                            auto const nul_pos = raw_line.find('\0');
                            auto const line_len = nul_pos == std::string_view::npos ? std::size(raw_line) : nul_pos;

                            if (line_len > 0U) {
                                auto const line_wire_len = std::size(line_buf_);
                                line_buf_.resize(line_len);
                                char* endp = nullptr;
                                auto const chunk_size = evutil_strtoll(line_buf_.c_str(), &endp, 16);
                                if (endp == nullptr || (*endp != '\0' && *endp != ' ') || chunk_size < 0) {
                                    auto const prefix_len = cur_pos >= line_wire_len ? cur_pos - line_wire_len : size_t{ 0U };
                                    return Action{ .kind = ActionKind::Reject, .prefix_len = prefix_len };
                                }
                                if (chunk_size == 0) {
                                    state_ = State::ChunkTrailers;
                                } else {
                                    remaining_ = static_cast<uint64_t>(chunk_size);
                                    state_ = State::ChunkData;
                                }
                            }
                            line_buf_.clear();
                            break;
                        }

                        if (ch == '\n' || std::size(line_buf_) >= MaxChunkSizeLine + 2U) {
                            auto const prefix_len = cur_pos >= std::size(line_buf_) ? cur_pos - std::size(line_buf_) :
                                                                                      size_t{ 0U };
                            return Action{ .kind = ActionKind::Reject, .prefix_len = prefix_len };
                        }
                    }
                    break;
                }
            }
        }

        return Action{};
    }

    [[nodiscard]] bool inspect_header_line(std::string_view const line)
    {
        if (line.front() == ' ' || line.front() == '\t') {
            if (pending_header_ != PendingHeader::None) {
                pending_header_value_.push_back(' ');
                pending_header_value_.append(trim_ows(line));
            }
            return true;
        }

        flush_pending_header();

        auto const parsed = tr_httpParseHeaderLine(line);
        if (!parsed) {
            return false;
        }

        if (ascii_iequals(parsed->first, "Transfer-Encoding"sv)) {
            if (seen_content_length_) {
                return false;
            }
            seen_transfer_encoding_ = true;
            pending_header_ = PendingHeader::TransferEncoding;
            pending_header_value_ = parsed->second;
        } else if (ascii_iequals(parsed->first, "Content-Length"sv)) {
            if (seen_content_length_ || seen_transfer_encoding_) {
                return false;
            }
            seen_content_length_ = true;
            pending_header_ = PendingHeader::ContentLength;
            pending_header_value_ = parsed->second;
        }

        return true;
    }

    State state_ = State::RequestLine;
    PendingHeader pending_header_ = PendingHeader::None;
    bool may_have_body_ = false;
    bool is_chunked_ = false;
    bool seen_transfer_encoding_ = false;
    bool seen_content_length_ = false;
    bool has_close_cb_ = false;
    size_t headers_bytes_ = 0U;
    std::optional<uint64_t> content_length_;
    uint64_t remaining_ = 0U;
    Clock::time_point last_activity_ = Clock::now();
    std::string line_buf_;
    std::string pending_header_value_;
};
} // namespace

class tr_rpc_input_inspectors
{
public:
    void attach(struct evhttp* const httpd)
    {
        evhttp_set_bevcb(httpd, &make_bufferevent_cb, this);
    }

    void on_request(struct evhttp_request* const req, struct evhttp_connection* const con)
    {
        evhttp_connection_set_closecb(con, &on_con_close_cb, this);

        auto* const bev = evhttp_connection_get_bufferevent(con);
        if (bev == nullptr) {
            return;
        }

        // Disable the read timeout while writing the reply so slow downloads
        // exceeding RequestTimeoutSeconds are not aborted by evhttp_write_buffer()'s
        // close-detection EV_READ, and cap unread pipelined bytes until the
        // reply finishes.
        bufferevent_set_timeouts(bev, nullptr, &RequestTimeoutTv);
        bufferevent_setwatermark(bev, EV_READ, 0U, static_cast<size_t>(MaxRequestHeadersSize));
        evhttp_request_set_on_complete_cb(req, &on_request_complete_cb, nullptr);

        auto* const inbuf = bufferevent_get_input(bev);
        auto const it = inspectors_.find(inbuf);
        if (it == inspectors_.end()) {
            // The inspector detached before dispatch (e.g. parser discrepancy
            // or a pipelined chunk-size rejection); do not reuse the connection.
            evhttp_add_header(evhttp_request_get_output_headers(req), "Connection", "close");
            return;
        }

        it->second.mark_has_close_cb();
        if (evbuffer_get_length(inbuf) == 0U) {
            it->second.reset_for_keep_alive();
        }
    }

    void clear() noexcept
    {
        inspectors_.clear();
    }

private:
    using Clock = RpcInputInspector::Clock;

    static struct bufferevent* make_bufferevent_cb(struct event_base* const base, void* const arg)
    {
        auto* const bev = bufferevent_socket_new(base, -1, 0);
        if (bev == nullptr) {
            return nullptr;
        }

        auto* const self = static_cast<tr_rpc_input_inspectors*>(arg);
        auto* const inbuf = bufferevent_get_input(bev);
        self->inspectors_.erase(inbuf);
        evbuffer_add_cb(inbuf, &on_input_cb, self);
        return bev;
    }

    static void on_input_cb(struct evbuffer* const buf, struct evbuffer_cb_info const* const info, void* const arg)
    {
        static_cast<tr_rpc_input_inspectors*>(arg)->on_input(buf, info);
    }

    static void on_con_close_cb(struct evhttp_connection* const con, void* const arg)
    {
        if (auto* const bev = evhttp_connection_get_bufferevent(con); bev != nullptr) {
            static_cast<tr_rpc_input_inspectors*>(arg)->inspectors_.erase(bufferevent_get_input(bev));
        }
    }

    static void on_request_complete_cb(struct evhttp_request* const req, void* /*arg*/)
    {
        if (auto* const con = evhttp_request_get_connection(req); con != nullptr) {
            if (auto* const bev = evhttp_connection_get_bufferevent(con); bev != nullptr) {
                bufferevent_set_timeouts(bev, &RequestTimeoutTv, &RequestTimeoutTv);
                bufferevent_setwatermark(bev, EV_READ, 0U, 0U);
            }
        }
    }

    void on_input(struct evbuffer* const buf, struct evbuffer_cb_info const* const info)
    {
        if (info->n_added == 0U) {
            return;
        }

        auto const now = Clock::now();
        if (std::size(inspectors_) > 64U && (now - last_sweep_) >= InspectorSweepInterval) {
            last_sweep_ = now;
            std::erase_if(inspectors_, [now](auto const& item) { return item.second.is_expired(now); });
        }

        auto [it, inserted] = inspectors_.try_emplace(buf);
        auto const action = it->second.on_input(buf, info, now);
        if (action.kind == RpcInputInspector::ActionKind::Keep) {
            return;
        }

        // Remove our callback before mutating `buf` so the rejection write
        // cannot re-enter this callback.
        evbuffer_remove_cb(buf, &on_input_cb, this);
        inspectors_.erase(it);

        if (action.kind == RpcInputInspector::ActionKind::Reject) {
            inject_rejection(buf, action.prefix_len);
        }
    }

    static void inject_rejection(struct evbuffer* const buf, size_t const prefix_len)
    {
        auto const buf_len = evbuffer_get_length(buf);
        if (prefix_len > 0U && prefix_len < buf_len) {
            if (auto* const tmp = evbuffer_new(); tmp != nullptr) {
                evbuffer_remove_buffer(buf, tmp, prefix_len);
                evbuffer_drain(buf, evbuffer_get_length(buf));
                evbuffer_add_buffer(buf, tmp);
                evbuffer_free(tmp);
            } else {
                evbuffer_drain(buf, buf_len);
            }
        } else if (prefix_len == 0U) {
            evbuffer_drain(buf, buf_len);
        }

        // Inject an invalid line so evhttp immediately fails the request
        // (HTTP 400 on a request or header line, HTTP 413 on a chunk-size
        // line) and closes the connection.
        evbuffer_add(buf, "!\r\n", 3U);
    }

    Clock::time_point last_sweep_ = Clock::now();
    std::unordered_map<struct evbuffer*, RpcInputInspector> inspectors_;
};

namespace
{
// zlib 1.3: 2.7x faster than `Z_DEFAULT_COMPRESSION` on a big `torrent_get` reply, ~6% bigger.
// Not `Z_BEST_SPEED`: zlib-ng's level 1 uses static Huffman codes and comes out ~40% bigger than its level 2.
int constexpr RpcDeflateLevel = 2;

// Prevent clickjacking on the browser-facing WebUI and RPC responses.
// https://github.com/transmission/transmission/issues/8726
// https://cheatsheetseries.owasp.org/cheatsheets/Clickjacking_Defense_Cheat_Sheet.html.
void add_clickjacking_prevention_headers(struct evkeyvalq* headers)
{
    // Send X-Frame-Options for older browsers + CSP frame-ancestors for newer ones
    evhttp_add_header(headers, "X-Frame-Options", "SAMEORIGIN");
    evhttp_add_header(headers, "Content-Security-Policy", "frame-ancestors 'self'");
}

void send_simple_response(struct evhttp_request* req, int code, char const* text = nullptr)
{
    char const* code_text = tr_webGetResponseStr(code);
    struct evbuffer* body = evbuffer_new();

    evbuffer_add_printf(body, "<h1>%d: %s</h1>", code, code_text);

    if (text != nullptr) {
        evbuffer_add_printf(body, "%s", text);
    }

    evhttp_send_reply(req, code, code_text, body);

    evbuffer_free(body);
}

// ---

[[nodiscard]] constexpr char const* mimetype_guess(std::string_view path)
{
    // these are the ones we need for serving the web client's files...
    auto constexpr Types = std::to_array<std::pair<std::string_view, char const*>>({
        { ".css"sv, "text/css" },
        { ".gif"sv, "image/gif" },
        { ".html"sv, "text/html" },
        { ".ico"sv, "image/vnd.microsoft.icon" },
        { ".js"sv, "application/javascript" },
        { ".png"sv, "image/png" },
        { ".svg"sv, "image/svg+xml" },
    });

    for (auto const& [suffix, mime_type] : Types) {
        if (path.ends_with(suffix)) {
            return mime_type;
        }
    }

    return "application/octet-stream";
}

enum class ContentEncoding : uint8_t {
    Gzip,
    Identity,
};

namespace accept_encoding_helpers
{
[[nodiscard]] std::optional<double> parse_qvalue(std::string_view qvalue)
{
    qvalue = tr_strv_strip(qvalue);

    // https://www.rfc-editor.org/info/rfc9110/#section-12.4.2-2
    // If no "q" parameter is present, the default weight is 1.
    if (qvalue.empty()) {
        return 1.;
    }

    // Only quality score is valid here
    if (!qvalue.starts_with("q="sv)) {
        return {};
    }
    qvalue.remove_prefix(2U);

    auto remainder = std::string_view{};
    auto const ret = tr_num_parse<double>(qvalue, &remainder);

    // https://www.rfc-editor.org/info/rfc9110/#section-12.4.2-2
    // The weight is normalized to a real number in the range 0 through 1
    // N.B. Negated range test so that NaN is rejected too.
    // NOLINTNEXTLINE(readability-simplify-boolean-expr): https://github.com/llvm/llvm-project/issues/243399
    if (!ret || !remainder.empty() || !(*ret >= 0. && *ret <= 1.)) {
        return {};
    }
    return ret;
}

std::span<std::string_view const> get_tokens(ContentEncoding const encoding)
{
    static auto constexpr GzipTokens = std::to_array({ "gzip"sv, "x-gzip"sv });
    static auto constexpr IdentityToken = std::to_array({ "identity"sv });

    switch (encoding) {
    case ContentEncoding::Gzip:
        return GzipTokens;
    case ContentEncoding::Identity:
        return IdentityToken;
    }
    return {};
}

} // namespace accept_encoding_helpers

struct parse_accept_encoding_result {
    ContentEncoding encoding;
    bool identity_acceptable;
};

[[nodiscard]] std::optional<parse_accept_encoding_result> parse_accept_encoding(struct evhttp_request* const req)
{
    using namespace accept_encoding_helpers;
    static auto constexpr DefaultRet = parse_accept_encoding_result{
        .encoding = ContentEncoding::Identity,
        .identity_acceptable = true,
    };

    auto const input_headers = evhttp_request_get_input_headers(req);
    auto const encodings = evhttp_find_header(input_headers, "Accept-Encoding");

    // https://www.rfc-editor.org/info/rfc9110/#section-12.5.3-10.1
    // If no Accept-Encoding header field is in the request, any content coding
    // is considered acceptable by the user agent.
    //
    // N.B. Send identity anyway: clients that omit the header, such as curl
    // without --compressed, often cannot decode gzip.
    if (encodings == nullptr) {
        return DefaultRet;
    }

    // https://www.rfc-editor.org/info/rfc9110/#section-12.5.3-12
    // An Accept-Encoding header field with a field value that is empty implies
    // that the user agent does not want any content coding in response.
    if (tr_strv_is_empty_or_blank(encodings)) {
        return DefaultRet;
    }

    static auto constexpr WildcardToken = "*"sv;

    auto qvalue_map = small::map<ContentEncoding, double>{};
    for (auto const encoding : std::string_view{ encodings } | std::views::split(',')) {
        auto const lowercase = tr_strlower(std::string_view{ encoding });
        auto walk = std::string_view{ lowercase };
        auto const token = tr_strv_strip(tr_strv_sep(&walk, ';'));

        auto const qvalue = parse_qvalue(walk);
        if (!qvalue) {
            return {};
        }

        for (auto const target : { ContentEncoding::Gzip, ContentEncoding::Identity }) {
            auto const target_tokens = get_tokens(target);
            auto const qvalue_iter = qvalue_map.find(target);
            auto const has_qvalue = qvalue_iter != qvalue_map.end();

            if ((!has_qvalue || *qvalue > qvalue_iter->second) &&
                std::ranges::find(target_tokens, token) != target_tokens.end()) {
                qvalue_map.insert_or_assign(target, *qvalue);
                break;
            }

            // https://www.rfc-editor.org/info/rfc9110/#section-12.5.3-6
            // The asterisk "*" symbol in an Accept-Encoding field matches any available
            // content coding not explicitly listed in the field.
            //
            // N.B. Negated so that explicitly listed content coding takes precedence.
            if (!has_qvalue && token == WildcardToken) {
                qvalue_map.try_emplace(target, -*qvalue);
            }
        }
    }

    if (auto const top = std::ranges::max_element(qvalue_map, {}, [](auto const keyval) { return std::fabs(keyval.second); });
        top != qvalue_map.end()) {
        auto const identity_iter = qvalue_map.find(ContentEncoding::Identity);
        auto const identity_acceptable = identity_iter == qvalue_map.end() || std::fabs(identity_iter->second) > 0.;

        if (auto const [encoding, qvalue] = *top; std::fabs(qvalue) > 0.) {
            return parse_accept_encoding_result{ .encoding = encoding, .identity_acceptable = identity_acceptable };
        }

        // Every weight is 0: fall back to identity unless it is refused.
        if (!identity_acceptable) {
            return {};
        }
    }

    // https://www.rfc-editor.org/info/rfc9110/#section-12.5.3-12
    // If a non-empty Accept-Encoding header field is present in a request and none
    // of the available representations for the response have a content coding that
    // is listed as acceptable, the origin server SHOULD send a response without
    // any content coding unless the identity coding is indicated as unacceptable.
    return DefaultRet;
}

void send_not_acceptable_response(struct evhttp_request* const req)
{
    static auto constexpr HttpErrorNotAcceptable = 406;

    if (auto const con = evhttp_request_get_connection(req)) {
#if LIBEVENT_VERSION_NUMBER >= 0x02020001
        char const* remote_host = nullptr;
#else
        char* remote_host = nullptr;
#endif
        auto remote_port = ev_uint16_t{};
        evhttp_connection_get_peer(con, &remote_host, &remote_port);
        tr_logAddWarn(fmt::format("rejected request from {host} (unsupported Accept-Encoding)", fmt::arg("host", remote_host)));
    }
    send_simple_response(req, HttpErrorNotAcceptable, "gzip;q=1, identity;q=0.9");
}

[[nodiscard]] evbuffer* make_response(
    struct evhttp_request* const req,
    std::string_view const content,
    ContentEncoding const encoding,
    bool const identity_acceptable,
    int const deflate_level)
{
    using namespace accept_encoding_helpers;

    auto* const out = evbuffer_new();

    switch (encoding) {
    case ContentEncoding::Gzip:
        {
            auto strm = z_stream{};
            // 15 + 16 => window bits 31 = gzip wrapper (15 alone = zlib, -15 = raw deflate)
            deflateInit2(&strm, deflate_level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY);
            auto const max_compressed_len = static_cast<size_t>(deflateBound(&strm, std::size(content)));

            auto iov = evbuffer_iovec{};
            evbuffer_reserve_space(out, static_cast<ev_ssize_t>(std::max(std::size(content), max_compressed_len)), &iov, 1);

            strm.next_in = reinterpret_cast<Bytef const*>(std::data(content));
            strm.avail_in = static_cast<uInt>(std::size(content));
            strm.next_out = static_cast<Bytef*>(iov.iov_base);
            strm.avail_out = static_cast<uInt>(iov.iov_len);
            auto const rc = deflate(&strm, Z_FINISH);
            auto const compressed_len = strm.total_out;
            deflateEnd(&strm);

            if (rc == Z_STREAM_END && 0 < compressed_len && (compressed_len < std::size(content) || !identity_acceptable)) {
                auto const output_headers = evhttp_request_get_output_headers(req);
                iov.iov_len = compressed_len;
                evhttp_add_header(output_headers, "Content-Encoding", "gzip");
                evbuffer_commit_space(out, &iov, 1);
                break;
            }
        }

        if (!identity_acceptable) {
            evbuffer_free(out);
            send_not_acceptable_response(req);
            return nullptr;
        }

        [[fallthrough]];
    case ContentEncoding::Identity:
        evbuffer_add(out, std::data(content), std::size(content));
        break;
    }
    // no default label: the switch must handle all `ContentEncoding` values

    return out;
}

void add_time_header(struct evkeyvalq* headers, char const* key, time_t now)
{
    // RFC 2616 says this must follow RFC 1123's date format, so use gmtime instead of localtime
    evhttp_add_header(headers, key, fmt::format("{:%a %b %d %T %Y%n}", fmt::gmtime(now)).c_str());
}

void serve_file(struct evhttp_request* req, std::string_view const filename)
{
    auto* const output_headers = evhttp_request_get_output_headers(req);
    if (auto const cmd = evhttp_request_get_command(req); cmd != EVHTTP_REQ_GET) {
        evhttp_add_header(output_headers, "Allow", "GET");
        send_simple_response(req, HTTP_BADMETHOD);
        return;
    }

    auto const encoding = parse_accept_encoding(req);
    if (!encoding) {
        send_not_acceptable_response(req);
        return;
    }

    auto content = std::vector<char>{};

    if (auto error = tr_error{}; !tr_file_read(filename, content, &error)) {
        send_simple_response(req, HTTP_NOTFOUND, fmt::format("{} ({})", filename, error.message()).c_str());
        return;
    }

    auto const now = tr_time();
    add_time_header(output_headers, "Date", now);
    add_time_header(output_headers, "Expires", now + (24 * 60 * 60));
    evhttp_add_header(output_headers, "Content-Type", mimetype_guess(filename));
    evhttp_add_header(output_headers, "Vary", "Accept-Encoding");

    auto* const response = make_response(
        req,
        std::string_view{ std::data(content), std::size(content) },
        encoding->encoding,
        encoding->identity_acceptable,
        Z_DEFAULT_COMPRESSION); // browsers cache these for a day, so size beats `RpcDeflateLevel`'s speed
    if (response == nullptr) {
        return;
    }

    evhttp_send_reply(req, HTTP_OK, "OK", response);
    evbuffer_free(response);
}

void handle_web_client(struct evhttp_request* req, tr_rpc_server const* server)
{
    if (std::empty(server->web_client_dir_)) {
        send_simple_response(
            req,
            HTTP_NOTFOUND,
            "<p>Couldn't find " TR_PROJ_APPNAME_TITLECASE
            "'s web interface files!</p>"
            "<p>Users: to tell " TR_PROJ_APPNAME_TITLECASE
            " where to look, "
            "set the TRANSMISSION_WEB_HOME environment "
            "variable to the folder where the web interface's "
            "index.html is located.</p>"
            "<p>Package Builders: install the files in one of the folders "
            "that tr_getWebClientDir() in libtransmission/platform.cc searches.</p>");
        return;
    }

    // convert the URL path component into a filesystem path, e.g.
    // "/transmission/web/images/favicon.png" ->
    // "/usr/share/retransmission/public_html/images/favicon.png"
    auto subpath = std::string_view{ evhttp_request_get_uri(req) };

    // remove the web base path eg "/transmission/web/"
    {
        auto const& base_path = server->url();
        static auto constexpr Web = TrHttpServerWebRelativePath;
        subpath = subpath.substr(std::size(base_path) + std::size(Web));
    }

    // remove any trailing query / fragment
    subpath = subpath.substr(0, subpath.find_first_of("?#"sv));

    // if the query is empty, use the default
    if (std::empty(subpath)) {
        static auto constexpr DefaultPage = "index.html"sv;
        subpath = DefaultPage;
    }

    if (subpath.contains(".."sv)) {
        if (auto* const con = evhttp_request_get_connection(req); con != nullptr) {
#if LIBEVENT_VERSION_NUMBER >= 0x02020001
            char const* remote_host = nullptr;
#else
            char* remote_host = nullptr;
#endif
            auto remote_port = ev_uint16_t{};
            evhttp_connection_get_peer(con, &remote_host, &remote_port);
            tr_logAddWarn(
                fmt::format(
                    "Rejected request from {host} (possible directory traversal attack)",
                    fmt::arg("host", remote_host)));
        }
        send_simple_response(req, HTTP_NOTFOUND);
    } else {
        serve_file(req, tr_pathbuf{ server->web_client_dir_, '/', subpath });
    }
}

void handle_rpc_from_json(struct evhttp_request* req, tr_rpc_server const* const server, std::string_view const json)
{
    auto const accept_encoding = parse_accept_encoding(req);
    if (!accept_encoding) {
        send_not_acceptable_response(req);
        return;
    }

    tr_rpc_request_exec(
        server->session,
        json,
        // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
        [req, encoding = *accept_encoding, httpd = std::weak_ptr{ server->httpd }](tr_variant&& content) {
            // freeing the httpd freed req too; stop_server() and this
            // callback both run on the session thread, so no race
            if (httpd.expired()) {
                return;
            }

            if (!content.has_value()) {
                evhttp_send_reply(req, HTTP_NOCONTENT, "OK", nullptr);
                return;
            }

            auto* const output_headers = evhttp_request_get_output_headers(req);
            auto* const response = make_response(
                req,
                tr_variant_serde::json().compact().to_string(content),
                encoding.encoding,
                encoding.identity_acceptable,
                RpcDeflateLevel);
            if (response == nullptr) {
                return;
            }

            evhttp_add_header(output_headers, "Content-Type", "application/json; charset=UTF-8");
            evhttp_send_reply(req, HTTP_OK, "OK", response);
            evbuffer_free(response);
        });
}

void handle_rpc(struct evhttp_request* req, tr_rpc_server const* const server)
{
    if (auto const cmd = evhttp_request_get_command(req); cmd == EVHTTP_REQ_POST) {
        auto* const input_buffer = evhttp_request_get_input_buffer(req);
        auto const json = std::string_view{ reinterpret_cast<char const*>(evbuffer_pullup(input_buffer, -1)),
                                            evbuffer_get_length(input_buffer) };
        handle_rpc_from_json(req, server, json);
        return;
    }

    send_simple_response(req, HTTP_BADMETHOD);
}

[[nodiscard]] bool is_address_allowed(tr_rpc_server const* server, char const* address)
{
    if (!server->is_whitelist_enabled()) {
        return true;
    }

    // Convert IPv4-mapped address to IPv4 address
    // so that it can match with IPv4 whitelist entries
    auto native = std::string{};
    if (auto ipv4_mapped = tr_address::from_string(address); ipv4_mapped) {
        if (auto addr = ipv4_mapped->from_ipv4_mapped(); addr) {
            native = addr->display_name();
        }
    }
    auto const addr = std::empty(native) ? std::string_view{ address } : std::string_view{ native };

    auto const& src = server->whitelist_;
    return std::ranges::any_of(src, [addr](auto const& s) { return tr_wildmat(addr, s); });
}

[[nodiscard]] bool isIPAddressWithOptionalPort(char const* host)
{
    auto address = sockaddr_storage{};
    int address_len = sizeof(address);

    /* TODO: move to net.{c,h} */
    return evutil_parse_sockaddr_port(host, reinterpret_cast<sockaddr*>(&address), &address_len) != -1;
}

[[nodiscard]] bool isHostnameAllowed(tr_rpc_server const* server, evhttp_request* const req)
{
    /* If password auth is enabled, any hostname is permitted. */
    if (server->is_password_enabled()) {
        return true;
    }

    /* If whitelist is disabled, no restrictions. */
    if (!server->settings_.is_host_whitelist_enabled) {
        return true;
    }

    auto const* const host = evhttp_request_get_host(req);

    /* No host header, invalid request. */
    if (host == nullptr) {
        return false;
    }

    /* IP address is always acceptable. */
    if (isIPAddressWithOptionalPort(host)) {
        return true;
    }

    /* Host header might include the port. */
    auto const hostname = std::string_view{ host, strcspn(host, ":") };

    /* localhost is always acceptable. */
    if (hostname == "localhost"sv || hostname == "localhost."sv) {
        return true;
    }

    auto const& src = server->host_whitelist_;
    return std::ranges::any_of(src, [&hostname](auto const& str) { return tr_wildmat(hostname, str); });
}

[[nodiscard]] bool test_session_id(tr_rpc_server const* server, evhttp_request* const req)
{
    auto const* const input_headers = evhttp_request_get_input_headers(req);
    char const* const session_id = evhttp_find_header(input_headers, std::data(TrRpcSessionIdHeader));
    return session_id != nullptr && server->session->sessionId() == session_id;
}

[[nodiscard]] bool is_authorized(tr_rpc_server const* server, char const* auth_header)
{
    if (!server->is_password_enabled()) {
        return true;
    }

    // https://datatracker.ietf.org/doc/html/rfc7617
    // `Basic ${base64(username)}:${base64(password)}`

    auto constexpr Prefix = "Basic "sv;
    auto auth = std::string_view{ auth_header != nullptr ? auth_header : "" };
    if (!auth.starts_with(Prefix)) {
        return false;
    }

    auth.remove_prefix(std::size(Prefix));
    auto const decoded_str = tr_base64_decode(auth);
    auto decoded = std::string_view{ decoded_str };
    auto const username = tr_strv_sep(&decoded, ':');
    auto const password = decoded;
    return server->username() == username && tr_ssha1_matches(server->settings().salted_password, password);
}

void handle_request(struct evhttp_request* req, void* arg)
{
    auto constexpr HttpErrorUnauthorized = 401;
    auto constexpr HttpErrorForbidden = 403;

    if (req == nullptr) {
        return;
    }

    auto* const con = evhttp_request_get_connection(req);
    if (con == nullptr) {
        return;
    }

    auto* server = static_cast<tr_rpc_server*>(arg);
    server->input_inspectors_->on_request(req, con);

#if LIBEVENT_VERSION_NUMBER >= 0x02020001
    char const* remote_host = nullptr;
#else
    char* remote_host = nullptr;
#endif
    auto remote_port = ev_uint16_t{};
    evhttp_connection_get_peer(con, &remote_host, &remote_port);

    auto* const output_headers = evhttp_request_get_output_headers(req);
    evhttp_add_header(output_headers, "Server", MY_REALM);
    add_clickjacking_prevention_headers(output_headers);

    if (server->is_anti_brute_force_enabled() && server->login_attempts_ >= server->settings().anti_brute_force_limit) {
        tr_logAddWarn(
            fmt::format("Rejected request from {host} (brute force protection active)", fmt::arg("host", remote_host)));
        send_simple_response(req, HttpErrorForbidden);
        return;
    }

    if (!is_address_allowed(server, remote_host)) {
        tr_logAddWarn(fmt::format("Rejected request from {host} (IP not whitelisted)", fmt::arg("host", remote_host)));
        send_simple_response(req, HttpErrorForbidden);
        return;
    }

    auto const* const input_headers = evhttp_request_get_input_headers(req);
    if (auto const cmd = evhttp_request_get_command(req); cmd == EVHTTP_REQ_OPTIONS) {
        send_simple_response(req, HTTP_OK);
        return;
    }

    if (!is_authorized(server, evhttp_find_header(input_headers, "Authorization"))) {
        tr_logAddWarn(fmt::format("Rejected request from {host} (failed authentication)", fmt::arg("host", remote_host)));
        evhttp_add_header(output_headers, "WWW-Authenticate", "Basic realm=\"" MY_REALM "\"");
        if (server->is_anti_brute_force_enabled()) {
            ++server->login_attempts_;
        }

        send_simple_response(req, HttpErrorUnauthorized);
        return;
    }

    server->login_attempts_ = 0;

    // eg '/transmission/web/' and '/transmission/rpc'
    auto const& base_path = server->url();
    auto const web_base_path = tr_urlbuf{ base_path, TrHttpServerWebRelativePath };
    auto const rpc_base_path = tr_urlbuf{ base_path, TrHttpServerRpcRelativePath };
    auto const deprecated_web_path = tr_urlbuf{ base_path, "web" /*no trailing slash*/ };

    auto const uri = std::string_view{ evhttp_request_get_uri(req) };

    if (!uri.starts_with(base_path) || uri == deprecated_web_path) {
        evhttp_add_header(output_headers, "Location", web_base_path.c_str());
        send_simple_response(req, HTTP_MOVEPERM, nullptr);
    } else if (uri.starts_with(web_base_path)) {
        handle_web_client(req, server);
    } else if (!isHostnameAllowed(server, req)) {
        static auto constexpr Body =
            "<p>" TR_PROJ_APPNAME_TITLECASE
            " received your request, but the hostname was unrecognized.</p>"
            "<p>To fix this, choose one of the following options:"
            "<ul>"
            "<li>Enable password authentication, then any hostname is allowed.</li>"
            "<li>Add the hostname you want to use to the whitelist in settings.</li>"
            "</ul></p>"
            "<p>If you're editing settings.json, see the 'rpc_host_whitelist' and 'rpc_host_whitelist_enabled' entries.</p>"
            "<p>This requirement has been added to help prevent "
            "<a href=\"https://en.wikipedia.org/wiki/DNS_rebinding\">DNS Rebinding</a> "
            "attacks.</p>";
        tr_logAddWarn(fmt::format("Rejected request from {host} (Host not whitelisted)", fmt::arg("host", remote_host)));
        send_simple_response(req, 421, Body);
    } else if (
        !uri.starts_with(rpc_base_path.sv()) ||
        (uri.size() != rpc_base_path.size() && uri.substr(rpc_base_path.size()) != "/"sv)) {
        tr_logAddWarn(fmt::format("Unknown URI from {host}: '{uri}'", fmt::arg("host", remote_host), fmt::arg("uri", uri)));
        // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
        send_simple_response(req, HTTP_NOTFOUND, uri.data());
    }
#ifdef REQUIRE_SESSION_ID
    else if (!test_session_id(server, req)) {
        auto const session_id = std::string{ server->session->sessionId() };
        evhttp_add_header(output_headers, std::data(TrRpcSessionIdHeader), session_id.c_str());

        evhttp_add_header(output_headers, std::data(TrRpcVersionHeader), std::data(TrRpcVersionSemver));

        auto const body = fmt::format(
            "<p>Your request had an invalid session_id header.</p>"
            "<p>To fix this, follow these steps:"
            "<ol><li> When reading a response, get its {0:s} header and remember it"
            "<li> Add the updated header to your outgoing requests"
            "<li> When you get this 409 error message, resend your request with the updated header"
            "</ol></p>"
            "<p>This requirement has been added to help prevent "
            "<a href=\"https://en.wikipedia.org/wiki/Cross-site_request_forgery\">CSRF</a> "
            "attacks.</p>"
            "<p><code>{0:s}: {1:s}</code></p>",
            TrRpcSessionIdHeader,
            session_id);
        send_simple_response(req, 409, body.c_str());
    }
#endif
    else {
        handle_rpc(req, server);
    }
}

auto constexpr ServerStartRetryCount = 10;
auto constexpr ServerStartRetryDelayIncrement = 5s;
auto constexpr ServerStartRetryMaxDelay = 60s;

[[nodiscard]] bool bindUnixSocket(
    [[maybe_unused]] struct event_base* base,
    [[maybe_unused]] struct evhttp* httpd,
    [[maybe_unused]] char const* path,
    [[maybe_unused]] tr_mode_t socket_mode)
{
#ifdef _WIN32
    tr_logAddError(
        fmt::format(
            "Unix sockets are unsupported on Windows. Please change '{key}' in your settings.",
            fmt::arg("key", tr_quark_get_string_view(TR_KEY_rpc_bind_address))));
    return false;
#else
    auto addr = sockaddr_un{};
    addr.sun_family = AF_UNIX;
    *fmt::format_to_n(addr.sun_path, sizeof(addr.sun_path) - 1, "{:s}", path + std::size(TrUnixSocketPrefix)).out = '\0';

    unlink(addr.sun_path);

    struct evconnlistener* lev = evconnlistener_new_bind(
        base,
        nullptr,
        nullptr,
        LEV_OPT_CLOSE_ON_FREE,
        -1,
        reinterpret_cast<sockaddr const*>(&addr),
        sizeof(addr));

    if (lev == nullptr) {
        return false;
    }

    if (chmod(addr.sun_path, socket_mode) != 0) {
        tr_logAddWarn(
            fmt::format("Couldn't set RPC socket mode to {mode:#o}, defaulting to 0755", fmt::arg("mode", socket_mode)));
    }

    return evhttp_bind_listener(httpd, lev) != nullptr;
#endif
}

void start_server(tr_rpc_server* server);

auto rpc_server_start_retry(tr_rpc_server* server)
{
    if (!server->start_retry_timer) {
        server->start_retry_timer = server->session->timerMaker().create([server] { start_server(server); });
    }

    ++server->start_retry_counter;
    auto const interval = std::min(ServerStartRetryDelayIncrement * server->start_retry_counter, ServerStartRetryMaxDelay);
    server->start_retry_timer->start_single_shot(std::chrono::duration_cast<std::chrono::milliseconds>(interval));
    return interval;
}

void rpc_server_start_retry_cancel(tr_rpc_server* server)
{
    server->start_retry_timer.reset();
    server->start_retry_counter = 0;
}

[[nodiscard]] int tr_evhttp_bind_socket(struct evhttp* httpd, char const* address, ev_uint16_t port)
{
#ifdef _WIN32
    struct addrinfo* result = nullptr;
    struct addrinfo hints = {};
    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;

    if (getaddrinfo(address, std::to_string(port).c_str(), &hints, &result) != 0) {
        return evhttp_bind_socket(httpd, address, port);
    }

    auto const fd = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (!is_valid_socket(fd)) {
        freeaddrinfo(result);
        return evhttp_bind_socket(httpd, address, port);
    }
    evutil_make_socket_nonblocking(static_cast<evutil_socket_t>(fd));
    evutil_make_listen_socket_reuseable(static_cast<evutil_socket_t>(fd));

    // Making dual stack
    if (result->ai_family == AF_INET6) {
        int off = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&off), sizeof(off));
    }
    // Set keep alive
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char*>(&on), sizeof(on));
    if (bind(fd, result->ai_addr, static_cast<int>(result->ai_addrlen)) != 0 || listen(fd, 128) == -1) {
        closesocket(fd);
        freeaddrinfo(result);
        return evhttp_bind_socket(httpd, address, port);
    }
    if (evhttp_accept_socket(httpd, static_cast<evutil_socket_t>(fd)) == 0) {
        freeaddrinfo(result);
        return 0;
    }
    // Fallback
    closesocket(fd);
    freeaddrinfo(result);
#endif
    return evhttp_bind_socket(httpd, address, port);
}

void start_server(tr_rpc_server* server)
{
    if (server->httpd) {
        return;
    }

    auto* const base = server->session->event_base();
    auto* const httpd = evhttp_new(base);

    evhttp_set_allowed_methods(httpd, EVHTTP_REQ_GET | EVHTTP_REQ_POST | EVHTTP_REQ_OPTIONS);

    auto const address = server->get_bind_address();
    auto const port = server->port();

    bool const success = server->bind_address_->is_unix_addr() ?
        bindUnixSocket(base, httpd, address.c_str(), server->settings().socket_mode) :
        (tr_evhttp_bind_socket(httpd, address.c_str(), port.host()) != -1);

    auto const addr_port_str = server->bind_address_->to_string(port);

    if (!success) {
        evhttp_free(httpd);

        if (server->start_retry_counter < ServerStartRetryCount) {
            auto const retry_delay = rpc_server_start_retry(server);
            auto const seconds = std::chrono::duration_cast<std::chrono::seconds>(retry_delay).count();
            tr_logAddDebug(fmt::format("Couldn't bind to {}, retrying in {} seconds", addr_port_str, seconds));
            return;
        }

        tr_logAddError(
            fmt::format(
                "Couldn't bind to {address}, giving up (retry limit {count} reached)",
                fmt::arg("address", addr_port_str),
                fmt::arg("count", ServerStartRetryCount)));
    } else {
        evhttp_set_gencb(httpd, handle_request, server);
        server->input_inspectors_->attach(httpd);

        evhttp_set_max_headers_size(httpd, MaxRequestHeadersSize);
        evhttp_set_max_body_size(httpd, clamp_max_body_size(server->get_max_request_body_size()));
        evhttp_set_timeout(httpd, RequestTimeoutSeconds);
        // N.B. One may be tempted to set EVHTTP_SERVER_LINGERING_CLOSE so that browsers display the
        // HTTP 413 page properly. DO NOT set this as it opens the door to DoS attacks that keeps
        // the connection alive indefinitely. Setting timeouts using evhttp_set_timeout or its siblings
        // only partially mitigates the attack. GHSA-hrw7-9gf2-gw65

        server->httpd.reset(httpd, &evhttp_free);

        tr_logAddInfo(fmt::format("Listening for RPC and Web requests on '{address}'", fmt::arg("address", addr_port_str)));
    }

    rpc_server_start_retry_cancel(server);
}

void stop_server(tr_rpc_server* server)
{
    auto const lock = server->session->unique_lock();

    rpc_server_start_retry_cancel(server);

    auto& httpd = server->httpd;
    if (!httpd) {
        return;
    }

    auto const address = server->get_bind_address();

    httpd.reset();
    server->input_inspectors_->clear();

    if (server->bind_address_->is_unix_addr()) {
        unlink(address.c_str() + std::size(TrUnixSocketPrefix));
    }

    tr_logAddInfo(
        fmt::format(
            "Stopped listening for RPC and Web requests on '{address}'",
            fmt::arg("address", server->bind_address_->to_string(server->port()))));
}

void restart_server(tr_rpc_server* const server)
{
    if (server->is_enabled()) {
        stop_server(server);
        start_server(server);
    }
}

[[nodiscard]] auto parse_whitelist(std::string_view whitelist)
{
    auto list = std::vector<std::string>{};

    auto item = std::string_view{};
    while (tr_strv_sep(&whitelist, &item, ",;"sv)) {
        item = tr_strv_strip(item);
        if (!std::empty(item)) {
            list.emplace_back(item);
            tr_logAddInfo(fmt::format("Added '{entry}' to host whitelist", fmt::arg("entry", item)));
        }
    }

    return list;
}

} // namespace

void tr_rpc_server::set_enabled(bool is_enabled)
{
    settings_.is_enabled = is_enabled;

    session->run_in_session_thread([this] {
        if (!settings_.is_enabled) {
            stop_server(this);
        } else {
            start_server(this);
        }
    });
}

void tr_rpc_server::set_port(tr_port port)
{
    if (settings_.port == port) {
        return;
    }

    settings_.port = port;

    if (is_enabled()) {
        session->run_in_session_thread(&restart_server, this);
    }
}

void tr_rpc_server::set_url(std::string_view url)
{
    settings_.url = url;
    tr_logAddDebug(fmt::format("setting our URL to '{:s}'", url));
}

void tr_rpc_server::set_whitelist(std::string_view whitelist)
{
    settings_.whitelist_str = whitelist;
    whitelist_ = parse_whitelist(whitelist);
}

// --- PASSWORD

void tr_rpc_server::set_username(std::string username)
{
    settings_.username = std::move(username);
    tr_logAddDebug(fmt::format("setting our username to '{:s}'", settings_.username));
}

void tr_rpc_server::set_password(std::string_view password)
{
    auto const is_salted = tr_ssha1_test(password);
    settings_.salted_password = is_salted ? password : tr_ssha1(password);
    tr_logAddDebug(fmt::format("setting our salted password to '{:s}'", settings_.salted_password));
}

void tr_rpc_server::set_password_enabled(bool enabled)
{
    settings_.authentication_required = enabled;
    tr_logAddDebug(fmt::format("setting password-enabled to '{}'", enabled));
}

std::string tr_rpc_server::get_bind_address() const
{
    return bind_address_->to_string();
}

void tr_rpc_server::set_anti_brute_force_enabled(bool enabled) noexcept
{
    settings_.is_anti_brute_force_enabled = enabled;

    if (!enabled) {
        login_attempts_ = 0;
    }
}

void tr_rpc_server::set_max_request_body_size(size_t const max_request_body_size)
{
    if (settings_.max_request_body_size == max_request_body_size) {
        return;
    }

    settings_.max_request_body_size = max_request_body_size;

    auto const limit = clamp_max_body_size(max_request_body_size);
    session->run_in_session_thread([this, limit] {
        if (httpd) {
            evhttp_set_max_body_size(httpd.get(), limit);
        }
    });
}

// --- LIFECYCLE

tr_rpc_server::tr_rpc_server(tr_session* session_in, Settings&& settings)
    : web_client_dir_{ tr_getWebClientDir(session_in) }
    , bind_address_{ std::make_unique<class tr_rpc_address>() }
    , input_inspectors_{ std::make_unique<class tr_rpc_input_inspectors>() }
    , session{ session_in }
{
    load(std::move(settings));
}

void tr_rpc_server::load(Settings&& settings)
{
    settings_ = std::move(settings);

    if (std::string& path = settings_.url; !path.ends_with('/')) {
        path = fmt::format("{:s}/", path);
    }

    host_whitelist_ = parse_whitelist(settings_.host_whitelist_str);
    set_password_enabled(settings_.authentication_required);
    set_whitelist(settings_.whitelist_str);
    set_username(settings_.username);
    set_password(settings_.salted_password);

    if (!bind_address_->from_string(settings_.bind_address_str)) {
        // NOTE: bind_address_ is default initialized to INADDR_ANY
        tr_logAddWarn(
            fmt::format(
                "The '{key}' setting is '{value}' but must be an IPv4 or IPv6 address or a Unix socket path. Using default value '0.0.0.0'",
                fmt::arg("key", tr_quark_get_string_view(TR_KEY_rpc_bind_address)),
                fmt::arg("value", settings_.bind_address_str)));
    }

    if (bind_address_->is_unix_addr()) {
        set_whitelist_enabled(false);
        settings_.is_host_whitelist_enabled = false;
    }
    if (this->is_enabled()) {
        auto const& base_path = url();
        auto const rpc_uri = bind_address_->to_string(port()) + base_path;
        tr_logAddInfo(fmt::format("Serving RPC and Web requests on {address}", fmt::arg("address", rpc_uri)));
        session->run_in_session_thread(start_server, this);

        if (this->is_whitelist_enabled()) {
            tr_logAddInfo("Whitelist enabled");
        }

        if (this->is_password_enabled()) {
            tr_logAddInfo("Password required");
        } else if (!this->is_whitelist_enabled()) {
            tr_logAddWarn(
                "The RPC server has no password and its IP whitelist is disabled. "
                "Anyone who can reach it has full control. "
                "Consider enabling 'rpc_whitelist_enabled' or "
                "setting 'rpc_authentication_required' and 'rpc_password'.");
        }
    } else {
        session->run_in_session_thread(stop_server, this);
    }

    if (!std::empty(web_client_dir_)) {
        tr_logAddInfo(fmt::format("Serving RPC and Web requests from '{path}'", fmt::arg("path", web_client_dir_)));
    }
}

// stop_server can throw on OOM, but a destructor must not propagate;
// terminating is the correct behavior here.
// NOLINTNEXTLINE(bugprone-exception-escape)
tr_rpc_server::~tr_rpc_server()
{
    stop_server(this);
}
