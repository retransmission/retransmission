// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/rpc-client.h"

#include <algorithm> // std::max
#include <cstdint> // int64_t
#include <ranges> // std::views::values
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <libtransmission/constants.h> // TrRpcSessionIdHeader, TrRpcVersionHeader
#include <libtransmission/env.h> // tr_env_key_exists
#include <libtransmission/macros.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h> // JsonRpc::Version, tr_rpc_request_exec
#include <libtransmission/variant.h>
#include <libtransmission/version.h> // SHORT_VERSION_STRING

namespace tr::app
{
namespace
{

[[nodiscard]] tr_variant build_request(tr_quark const method, int64_t const id, tr_variant::Map params)
{
    auto req = tr_variant::Map{ 4U };
    req.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
    req.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(method));
    req.try_emplace(TR_KEY_id, id);
    if (!std::empty(params)) {
        req.try_emplace(TR_KEY_params, std::move(params));
    }

    return tr_variant{ std::move(req) };
}

} // namespace

RpcClient::RpcClient(UiThreadFunc run_on_ui_thread)
    : verbose_{ tr_env_key_exists("TR_RPC_VERBOSE") }
    , run_on_ui_thread_{ std::move(run_on_ui_thread) }
{
}

RpcClient::~RpcClient() = default;

void RpcClient::start(tr_session* session) noexcept
{
    session_ = session;
}

void RpcClient::start(std::string url, std::optional<std::string> username, std::optional<std::string> password)
{
    url_ = std::move(url);
    username_ = std::move(username);
    password_ = std::move(password);
}

void RpcClient::stop()
{
    ++generation_;
    session_ = nullptr;
    session_id_.clear();
    url_.clear();
    username_.reset();
    password_.reset();
    network_style_ = api_compat::default_style();
    network_error_.reset();

    // Answer on the UI thread like every other reply, so no `on_done` runs inside stop().
    // Queue each callback separately so an exception in one does not affect the rest.
    for (auto pending = std::exchange(pending_, {}); auto& on_done : pending | std::views::values) {
        run_on_ui_thread_([on_done = std::move(on_done)] { on_done(unreachable_response("session stopped")); });
    }
}

tr_web& RpcClient::web()
{
    if (!web_) {
        web_ = tr_web::create(web_mediator_);
    }

    return *web_;
}

void RpcClient::fetch(
    std::string url,
    std::chrono::seconds const timeout,
    std::function<void(tr_web::FetchResponse const&)> on_done)
{
    auto on_fetched = [this, generation = generation_, on_done = std::move(on_done)](tr_web::FetchResponse const& response) {
        // Init-captured so that the member isn't const.
        // A plain capture of a const& would make every move of this closure a copy.
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL's std::map move constructor allocates
        run_on_ui_thread_([this, generation, on_done, response = tr_web::FetchResponse{ response }] {
            if (!is_stale(generation)) {
                on_done(response);
            }
        });
    };

    auto options = tr_web::FetchOptions{ std::move(url), std::move(on_fetched), nullptr, timeout };

    if (session_ != nullptr) {
        tr_sessionFetch(session_, std::move(options));
    } else {
        web().fetch(std::move(options));
    }
}

bool RpcClient::fire(sigslot::signal<>& signal, uint64_t const generation)
{
    signal();
    return is_stale(generation);
}

void RpcClient::report_network_response(
    uint64_t const generation,
    uint64_t const request,
    std::optional<std::string_view> const error)
{
    // e.g. a timeout that arrives after later requests got through says nothing about the connection now
    auto const is_newest = request > newest_answered_;
    auto const reconnecting = is_newest && network_error_.has_value() && !error.has_value();
    if (is_newest) {
        newest_answered_ = request;
        network_error_ = error.transform([](std::string_view const msg) { return std::string{ msg }; });
    }

    if (!error && fire(data_read_progress, generation)) {
        return;
    }

    if (fire(network_response, generation)) {
        return;
    }

    if (reconnecting) {
        reconnected();
    }
}

RpcResponse RpcClient::unreachable_response(std::string errmsg)
{
    auto response = RpcResponse{};
    response.network_error = true;
    response.errmsg = std::move(errmsg);
    return response;
}

void RpcClient::answer(int64_t const id, RpcResponse response)
{
    // out of `pending_` first: `on_done` may call exec() or stop()
    if (auto const node = pending_.extract(id); node) {
        node.mapped()(std::move(response));
    }
}

void RpcClient::exec(tr_quark const method, tr_variant::Map args, ResponseFunc on_done)
{
    if (!is_started()) {
        // Not started. Answer on the UI thread like every other reply, so a
        // caller never sees its callback run inside exec().
        if (on_done) {
            run_on_ui_thread_(
                [on_done = std::move(on_done)] mutable { on_done(unreachable_response("not connected to a session")); });
        }
        return;
    }

    auto const id = next_id_++;
    auto req = build_request(method, id, std::move(args));
    if (on_done) {
        pending_.try_emplace(id, std::move(on_done));
    }

    try {
        if (session_ != nullptr) {
            send_embedded_request(std::move(req), id);
        } else {
            api_compat::convert(req, network_style_);
            auto body = tr_variant_serde::json().compact().to_string(req);
            send_remote_request(std::move(body), id);
        }
    } catch (...) {
        pending_.erase(id);
        throw;
    }
}

void RpcClient::exec(tr_quark const method, tr_variant* args, ResponseFunc on_done)
{
    if (args != nullptr) {
        if (auto const* const args_map = args->get_if<tr_variant::Map>()) {
            exec(method, args_map->clone(), std::move(on_done));
            return;
        }
    }

    exec(method, tr_variant::Map{}, std::move(on_done));
}

void RpcClient::send_embedded_request(tr_variant&& req, int64_t const id)
{
    if (verbose_) {
        fmt::print("{:s}:{:d} sending req:\n{:s}\n", __FILE__, __LINE__, tr_variant_serde::json().to_string(req));
    }

    // runs inside this call for a sync method, or later on the libtransmission thread
    tr_rpc_request_exec(session_, std::move(req), [this, id](tr_variant response) {
        api_compat::convert_incoming_data(response);
        auto result = parse_response_data(response);
        result.http_status = 200;

        // answer() drops the reply to a request that stop() already answered
        run_on_ui_thread_([this, id, result = std::move(result)] mutable { answer(id, std::move(result)); });
    });
}

void RpcClient::send_remote_request(std::string body, int64_t const id)
{
    auto const generation = generation_;
    if (fire(data_send_progress, generation)) {
        return;
    }

    auto options = tr_web::FetchOptions{
        url_,
        [this, body, generation, id, request = ++request_count_](tr_web::FetchResponse const& response) mutable {
            // this runs on tr_web's worker thread. Parse here (per design), then
            // hop all shared-state handling and the callback to the UI thread.
            auto const status = response.status;

            auto new_session_id = std::optional<std::string>{};
            if (auto const session_id = response.header(TrRpcSessionIdHeader); session_id) {
                new_session_id = std::string{ *session_id };
            }

            auto const is_tr5 = response.header(TrRpcVersionHeader).has_value();

            // captured for a human-readable message when the transport failed
            // and no error message was provided
            auto const did_timeout = response.did_timeout;
            auto const did_connect = response.did_connect;

            auto parsed = std::shared_ptr<tr_variant>{};
            if (!response.errmsg && status == 200) {
                if (auto var = tr_variant_serde::json().parse(response.body); var) {
                    api_compat::convert_incoming_data(*var);
                    parsed = std::make_shared<tr_variant>(std::move(*var));
                }
            }

            run_on_ui_thread_([this,
                               generation,
                               id,
                               request,
                               body = std::move(body),
                               errmsg = response.errmsg,
                               new_session_id,
                               is_tr5,
                               did_timeout,
                               did_connect,
                               status,
                               parsed] mutable {
                // A reply from before stop() belongs to the previous server: it must not
                // change this client's state, fire signals or resend. stop() answered its caller.
                if (is_stale(generation)) {
                    return;
                }

                auto result = RpcResponse{};
                result.http_status = status;

                try {
                    if (status == 413) {
                        // take no session id or RPC style: a 413 won't carry the headers below
                        result.errmsg = fmt::format(
                            "request body larger than configured limit in the server, consider increasing '{}' in the server settings",
                            tr_quark_get_string_view(TR_KEY_rpc_max_request_body_size));
                        result.network_error = true;
                        report_network_response(generation, request);
                        answer(id, std::move(result));
                        return;
                    }

                    if (new_session_id) {
                        session_id_ = *new_session_id;
                    }

                    if (is_tr5) {
                        network_style_ = api_compat::Style::Tr5;
                    }

                    if (status == 409 && new_session_id) {
                        // session id expired; we've captured the new one, so resend.
                        // The server did answer, so an older request's late error stays stale.
                        newest_answered_ = std::max(newest_answered_, request);
                        send_remote_request(std::move(body), id);
                        return;
                    }

                    // a handler may stop this client, e.g. to ask the user for credentials
                    if (status == 401 && fire(auth_required, generation)) {
                        return;
                    }

                    auto network_err = std::optional<std::string_view>{};
                    if (errmsg) {
                        result.network_error = true;
                        result.errmsg = *errmsg;
                        network_err = result.errmsg;
                    } else if (status == 0) {
                        result.network_error = true;
                        if (did_timeout) {
                            result.errmsg = "request timed out";
                        } else if (!did_connect) {
                            result.errmsg = "couldn't connect to the server";
                        } else {
                            result.errmsg = "the connection was lost";
                        }
                        network_err = result.errmsg;
                    } else if (parsed) {
                        result = parse_response_data(*parsed);
                        result.http_status = status;
                    } else {
                        result.errmsg = fmt::format("unexpected response (HTTP {:d})", status);
                        network_err = result.errmsg;
                    }

                    report_network_response(generation, request, network_err);
                    answer(id, std::move(result));
                } catch (...) {
                    // if a signal handler threw before answer(), the request ends unanswered
                    pending_.erase(id);
                    throw;
                }
            });
        },
        nullptr,
    };

    options.body = std::move(body); // the closure keeps its own copy, for a resend
    options.auth_scheme = tr_web::FetchOptions::AuthScheme::Any;
    options.headers.insert_or_assign("Content-Type", "application/json; charset=UTF-8");
    options.headers.insert_or_assign("User-Agent", TR_PROJ_APPNAME_TITLECASE "/" SHORT_VERSION_STRING);
    options.max_file_size = 0U;

    if (!std::empty(session_id_)) {
        options.headers.insert_or_assign(std::string{ TrRpcSessionIdHeader }, session_id_);
    }

    if (username_) {
        options.username = *username_;
        options.password = password_;
    }

    if (verbose_) {
        fmt::print("{:s}:{:d} POST {:s}\n{:s}\n", __FILE__, __LINE__, url_, *options.body);
    }

    web().fetch(std::move(options));
}

RpcResponse RpcClient::parse_response_data(tr_variant& response)
{
    auto ret = RpcResponse{};

    ret.success = false;
    ret.errmsg = "unknown error";

    if (auto* const response_map = response.get_if<tr_variant::Map>()) {
        if (auto* const result = response_map->find_if<tr_variant::Map>(TR_KEY_result)) {
            ret.success = true;
            ret.errmsg.clear();
            ret.args = std::make_shared<tr_variant>(std::move(*result));
        }

        if (auto* const error_map = response_map->find_if<tr_variant::Map>(TR_KEY_error)) {
            if (auto const errmsg = error_map->value_if<std::string_view>(TR_KEY_message); errmsg) {
                ret.errmsg = std::string{ *errmsg };
            }

            if (auto* const data = error_map->find_if<tr_variant::Map>(TR_KEY_data)) {
                if (auto const errstr = data->value_if<std::string_view>(TR_KEY_error_string); errstr) {
                    ret.errmsg = std::string{ *errstr };
                }

                if (auto* const result = data->find_if<tr_variant::Map>(TR_KEY_result)) {
                    ret.args = std::make_shared<tr_variant>(std::move(*result));
                }
            }
        }
    }

    return ret;
}

} // namespace tr::app
