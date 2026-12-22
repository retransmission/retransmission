// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/rpc-client.h"

#include <algorithm> // std::max
#include <atomic>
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
#include <libtransmission/version.h> // TR_USER_AGENT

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

struct RpcClient::UiGate {
    explicit UiGate(UiThreadFunc run_on_ui_thread) noexcept
        : hook{ std::move(run_on_ui_thread) }
    {
    }

    // Queues `fn` on the UI thread unless the client owning `gate` has already been destroyed.
    template<typename Fn>
    static void post(std::shared_ptr<UiGate> const& gate, Fn&& fn)
    {
        if (!gate->alive.load(std::memory_order_acquire)) {
            return;
        }

        gate->hook([gate, fn = std::forward<Fn>(fn)] mutable {
            if (gate->alive.load(std::memory_order_acquire)) {
                fn();
            }
        });
    }

    UiThreadFunc const hook;
    std::atomic<bool> alive{ true };
};

RpcClient::RpcClient(UiThreadFunc run_on_ui_thread)
    : verbose_{ tr_env_key_exists("TR_RPC_VERBOSE") }
    , ui_gate_{ std::make_shared<UiGate>(std::move(run_on_ui_thread)) }
{
}

RpcClient::~RpcClient()
{
    ui_gate_->alive.store(false, std::memory_order_release);
}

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
        UiGate::post(ui_gate_, [on_done = std::move(on_done)] {
            on_done(unreachable_response(RequestError::Kind::SessionStopped));
        });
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
    // `gate` drops the reply if this client is destroyed before the fetch finishes
    auto on_fetched =
        [this, gate = ui_gate_, generation = generation_, on_done = std::move(on_done)](tr_web::FetchResponse const& response) {
            UiGate::post(gate, [this, generation, on_done, response = std::make_shared<tr_web::FetchResponse>(response)] {
                if (!is_stale(generation)) {
                    on_done(*response);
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

bool RpcClient::report_network_response(uint64_t const generation, uint64_t const request, std::optional<RequestError> error)
{
    // e.g. a timeout that arrives after later requests got through says nothing about the connection now
    auto const is_network_error = error.has_value();
    auto const is_newest = request > newest_answered_;
    auto const reconnecting = is_newest && network_error_.has_value() && !is_network_error;
    if (is_newest) {
        newest_answered_ = request;
        network_error_ = std::move(error);
    }

    if (!is_network_error && fire(data_read_progress, generation)) {
        return false;
    }

    if (fire(network_response, generation)) {
        return false;
    }

    return reconnecting;
}

RpcResponse RpcClient::unreachable_response(RequestError::Kind const kind)
{
    auto response = RpcResponse{};
    response.error = RequestError{ .kind = kind };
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
        // not started; answer on the UI thread anyway, so no callback runs inside exec()
        if (on_done) {
            UiGate::post(ui_gate_, [on_done = std::move(on_done)] mutable {
                on_done(unreachable_response(RequestError::Kind::NotConnected));
            });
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
            send_remote_request(std::make_shared<tr_variant const>(std::move(req)), id);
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

    // Runs inside this call for a sync method, or later on the libtransmission thread.
    // `gate` drops the reply if this client is destroyed first.
    tr_rpc_request_exec(session_, std::move(req), [this, gate = ui_gate_, id](tr_variant response) {
        api_compat::convert_incoming_data(response);
        auto result = parse_response_data(response);

        // answer() drops the reply to a request that stop() already answered
        UiGate::post(gate, [this, id, result = std::move(result)] mutable { answer(id, std::move(result)); });
    });
}

void RpcClient::send_remote_request(std::shared_ptr<tr_variant const> req, int64_t const id, bool const is_resend)
{
    auto const generation = generation_;
    if (fire(data_send_progress, generation)) {
        return;
    }

    auto options = tr_web::FetchOptions{
        url_,
        [this, req, generation, id, is_resend, request = ++request_count_](tr_web::FetchResponse const& response) {
            // on tr_web's worker thread: parse here, then hop to the UI thread for everything else
            auto const status = response.status;

            auto new_session_id = std::optional<std::string>{};
            if (auto const session_id = response.header(TrRpcSessionIdHeader); session_id) {
                new_session_id = std::string{ *session_id };
            }

            auto const is_tr5 = response.header(TrRpcVersionHeader).has_value();
            auto transport_error = detail::transport_error(response);

            auto parsed = std::shared_ptr<tr_variant>{};
            if (!transport_error && status == 200) {
                if (auto var = tr_variant_serde::json().parse(response.body); var) {
                    api_compat::convert_incoming_data(*var);
                    parsed = std::make_shared<tr_variant>(std::move(*var));
                }
            }

            UiGate::post(
                ui_gate_,
                [this,
                 generation,
                 id,
                 is_resend,
                 request,
                 req,
                 transport_error = std::move(transport_error),
                 new_session_id,
                 is_tr5,
                 status,
                 parsed] mutable {
                    // a reply from before stop() belongs to the previous server, and stop() answered its caller
                    if (is_stale(generation)) {
                        return;
                    }

                    auto result = RpcResponse{};
                    result.http_status = status;

                    try {
                        // A 413 first: the server may close the connection on the rest of the upload.
                        // Take no session id or RPC style: a 413 won't carry the headers below.
                        if (status == 413) {
                            result.error = RequestError{ .kind = RequestError::Kind::RequestTooLarge };
                        } else {
                            if (new_session_id) {
                                session_id_ = *new_session_id;
                            }

                            // once only: behind a proxy that drops our session id, every try gets a 409
                            if (status == 409 && new_session_id && !is_resend) {
                                // the server may have been replaced by an older one, which names no RPC version
                                network_style_ = is_tr5 ? api_compat::Style::Tr5 : api_compat::default_style();

                                // session id expired; we've captured the new one, so resend.
                                // The server did answer, so an older request's late error stays stale.
                                newest_answered_ = std::max(newest_answered_, request);
                                send_remote_request(std::move(req), id, /*is_resend=*/true);
                                return;
                            }

                            // a handler may stop this client, e.g. to ask the user for credentials
                            if (status == 401 && fire(auth_required, generation)) {
                                return;
                            }

                            if (transport_error) {
                                result.error = std::move(transport_error);
                            } else if (parsed) {
                                result = parse_response_data(*parsed);
                            } else {
                                result.error = RequestError{ .kind = RequestError::Kind::UnexpectedReply,
                                                             .http_status = status };
                            }
                        }

                        auto const is_network_error = result.error && result.error->is_network_error();
                        auto const reconnecting = report_network_response(
                            generation,
                            request,
                            is_network_error ? result.error : std::nullopt);
                        if (is_stale(generation)) {
                            return;
                        }

                        answer(id, std::move(result));
                        if (reconnecting && !is_stale(generation)) {
                            reconnected();
                        }
                    } catch (...) {
                        // if a signal handler threw before answer(), the request ends unanswered
                        pending_.erase(id);
                        throw;
                    }
                });
        },
        nullptr,
    };

    auto styled = req->clone(); // the closure keeps `req`, for a resend in another style
    api_compat::convert(styled, network_style_);
    options.body = tr_variant_serde::json().compact().to_string(styled);
    options.auth_scheme = tr_web::FetchOptions::AuthScheme::Any;
    options.headers.insert_or_assign("Content-Type", "application/json; charset=UTF-8");
    options.headers.insert_or_assign("User-Agent", TR_USER_AGENT);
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
    static auto constexpr HttpOk = 200;

    auto ret = RpcResponse{};
    ret.http_status = HttpOk;

    auto* const response_map = response.get_if<tr_variant::Map>();
    auto* const result = response_map != nullptr ? response_map->find_if<tr_variant::Map>(TR_KEY_result) : nullptr;
    auto* const error_map = response_map != nullptr ? response_map->find_if<tr_variant::Map>(TR_KEY_error) : nullptr;

    if (result != nullptr) {
        ret.args = std::make_shared<tr_variant>(std::move(*result));
        return ret;
    }

    if (error_map == nullptr) {
        ret.error = RequestError{ .kind = RequestError::Kind::UnexpectedReply, .http_status = HttpOk };
        return ret;
    }

    auto& error = ret.error.emplace();
    if (auto const errmsg = error_map->value_if<std::string_view>(TR_KEY_message); errmsg) {
        error.message = *errmsg;
    }

    if (auto* const data = error_map->find_if<tr_variant::Map>(TR_KEY_data)) {
        if (auto const errstr = data->value_if<std::string_view>(TR_KEY_error_string); errstr) {
            error.message = *errstr;
        }

        if (auto* const data_result = data->find_if<tr_variant::Map>(TR_KEY_result)) {
            ret.args = std::make_shared<tr_variant>(std::move(*data_result));
        }
    }

    return ret;
}

std::optional<RequestError> detail::transport_error(tr_web::FetchResponse const& response)
{
    using Kind = RequestError::Kind;

    // ahead of `errmsg`, which a timeout has too
    if (response.did_timeout) {
        return RequestError{ .kind = Kind::TimedOut };
    }

    if (response.errmsg) {
        return RequestError{ .kind = Kind::Transport, .message = *response.errmsg };
    }

    if (response.status == 0) {
        return RequestError{ .kind = response.did_connect ? Kind::ConnectionLost : Kind::CouldNotConnect };
    }

    return {};
}

} // namespace tr::app
