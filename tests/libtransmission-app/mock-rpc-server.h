// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <event2/http.h>

#include <fmt/format.h>

#include <libtransmission/constants.h> // TrDefaultHttpServerBasePath, TrHttpServerRpcRelativePath, TrRpcSessionIdHeader, TrRpcVersionHeader
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h> // TrRpcVersionSemver
#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/variant.h>

#include "../libtransmission/loopback-server.h"

// A minimal in-process stand-in for retransmission-daemon's RPC endpoint. It does
// just enough to exercise an RPC client's remote transport end to end: the
// CSRF handshake (reply 409 with an TR_PROJ_SHARED_RPC_SESSION_ID_HEADER that the
// client must echo back), optionally advertising the Tr5 RPC version, followed
// by a valid success response. It records every request body so tests can assert
// on the wire format. Everything stays on 127.0.0.1, so there's nothing to flake.
class MockRpcServer
{
public:
    explicit MockRpcServer(bool advertise_tr5, bool require_auth = false, std::string body_override = {})
        : require_auth_{ require_auth }
        , advertise_tr5_{ advertise_tr5 }
        , body_override_{ std::move(body_override) }
    {
        http_->setHandler([this](evhttp_request* const req) { handle(req); });
    }

    // the RPC endpoint, e.g. for `RpcClient::start()`
    [[nodiscard]] std::string url() const
    {
        return http_->url(fmt::format("{:s}{:s}", TrDefaultHttpServerBasePath, TrHttpServerRpcRelativePath));
    }

    [[nodiscard]] uint16_t port() const noexcept
    {
        return http_->port();
    }

    // Answers later RPC requests with `body`, or with an empty result if `body` is empty.
    void set_body_override(std::string body)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        body_override_ = std::move(body);
    }

    // Answers every GET with `body`, as a plain web server would. RPC requests are POSTs.
    void serve_on_get(std::string body)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        get_body_ = std::move(body);
    }

    // From now on, takes only a new session id, as a restarted daemon would.
    void restart(bool const advertise_tr5)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        advertise_tr5_ = advertise_tr5;
        session_id_ = "restarted-session-id";
    }

    // From now on, answers 409 to every session id, as behind a proxy that drops the header.
    void reject_session_ids()
    {
        auto const lock = std::scoped_lock{ mutex_ };
        reject_session_ids_ = true;
    }

    // From now on, records each request but answers none, as a server that hangs would.
    void answer_nothing()
    {
        answer_only({});
    }

    // Answers the next RPC requests with `bodies`, one each in order, then none, as answer_nothing() does.
    // An empty body is an empty result.
    void answer_only(std::deque<std::string> bodies)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        next_bodies_ = std::move(bodies);
    }

    [[nodiscard]] std::vector<std::string> request_bodies() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return bodies_;
    }

    [[nodiscard]] std::string last_content_type() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return content_type_;
    }

    [[nodiscard]] std::string last_user_agent() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return user_agent_;
    }

    [[nodiscard]] bool saw_authorization() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return saw_authorization_;
    }

private:
    using Headers = std::vector<std::pair<std::string, std::string>>;

    void handle(evhttp_request* const req)
    {
        auto* const in_headers = evhttp_request_get_input_headers(req);
        auto* const in_buf = evhttp_request_get_input_buffer(req);
        auto const len = evbuffer_get_length(in_buf);
        auto req_body = std::string{};
        if (len > 0) {
            req_body.assign(reinterpret_cast<char const*>(evbuffer_pullup(in_buf, -1)), len);
        }

        auto const* const content_type = evhttp_find_header(in_headers, "Content-Type");
        auto const* const user_agent = evhttp_find_header(in_headers, "User-Agent");
        auto const* const authorization = evhttp_find_header(in_headers, "Authorization");
        auto const* const session_id = evhttp_find_header(in_headers, std::data(TrRpcSessionIdHeader));

        auto const lock = std::scoped_lock{ mutex_ };
        bodies_.push_back(std::move(req_body));
        if (content_type != nullptr) {
            content_type_ = content_type;
        }
        if (user_agent != nullptr) {
            user_agent_ = user_agent;
        }
        if (authorization != nullptr) {
            saw_authorization_ = true;
        }

        if (next_bodies_ && std::empty(*next_bodies_)) {
            return; // the request stays open until this server is destroyed
        }

        if (evhttp_request_get_command(req) == EVHTTP_REQ_GET && !std::empty(get_body_)) {
            tr::test::LoopbackServer::reply(req, HTTP_OK, "OK", get_body_);
        } else if (require_auth_ && authorization == nullptr) {
            // challenge with Basic so libcurl knows how to retry with credentials
            auto const headers = Headers{ { "WWW-Authenticate", R"(Basic realm="transmission")" } };
            tr::test::LoopbackServer::reply(req, 401, "Unauthorized", {}, headers);
        } else if (reject_session_ids_ || session_id == nullptr || session_id != session_id_) {
            // CSRF handshake: reject and hand back a session id to retry with.
            auto headers = Headers{ { std::string{ TrRpcSessionIdHeader }, session_id_ } };
            if (advertise_tr5_) {
                headers.emplace_back(TrRpcVersionHeader, TrRpcVersionSemver);
            }
            tr::test::LoopbackServer::reply(req, 409, "Conflict", {}, headers);
        } else {
            static auto constexpr Body = std::string_view{ R"({"jsonrpc":"2.0","id":1,"result":{}})" };
            auto const headers = Headers{ { "Content-Type", "application/json" } };
            auto next_body = std::string{};
            auto reply_body = std::string_view{ body_override_ };
            if (next_bodies_) {
                next_body = std::move(next_bodies_->front());
                next_bodies_->pop_front();
                reply_body = next_body;
            }
            tr::test::LoopbackServer::reply(req, HTTP_OK, "OK", std::empty(reply_body) ? Body : reply_body, headers);
        }
    }

    bool const require_auth_;

    mutable std::mutex mutex_;
    bool advertise_tr5_;
    std::string session_id_ = "test-session-id";
    std::string body_override_;
    std::optional<std::deque<std::string>> next_bodies_; // nullopt: answers every request
    std::string get_body_;
    bool reject_session_ids_ = false;
    bool saw_authorization_ = false;
    std::vector<std::string> bodies_;
    std::string content_type_;
    std::string user_agent_;

    // last, so its thread stops before the members its handler uses go
    std::unique_ptr<tr::test::LoopbackServer> const http_ = tr::test::LoopbackServer::create();
};

// what a test checks in one request body
struct Request {
    std::string method;
    std::vector<std::string> fields;
    std::vector<tr_torrent_id_t> ids; // the torrents that the request's `ids` names by number
    std::vector<std::string> hashes; // those it names by hash
    tr_variant::Map params;
};

[[nodiscard]] inline Request parse_request(std::string_view const body)
{
    auto req = Request{};
    auto var = tr_variant_serde::json().parse(body);
    auto* const map = var ? var->get_if<tr_variant::Map>() : nullptr;
    if (map == nullptr) {
        return req;
    }

    req.method = map->value_if<std::string_view>(TR_KEY_method).value_or(std::string_view{});
    if (auto* const params = map->find_if<tr_variant::Map>(TR_KEY_params); params != nullptr) {
        if (auto const* const fields = params->find_if<tr_variant::Vector>(TR_KEY_fields); fields != nullptr) {
            for (auto const& field : *fields) {
                req.fields.emplace_back(field.value_if<std::string_view>().value_or(std::string_view{}));
            }
        }
        if (auto const* const ids = params->find_if<tr_variant::Vector>(TR_KEY_ids); ids != nullptr) {
            for (auto const& id : *ids) {
                if (auto const hash = id.value_if<std::string_view>()) {
                    req.hashes.emplace_back(*hash);
                } else {
                    req.ids.push_back(static_cast<tr_torrent_id_t>(id.value_if<int64_t>().value_or(0)));
                }
            }
        }
        req.params = std::move(*params);
    }
    return req;
}
