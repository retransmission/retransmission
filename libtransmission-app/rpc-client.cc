// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/rpc-client.h"

#include <algorithm> // std::max
#include <atomic>
#include <cstdint> // int64_t
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <libtransmission/constants.h> // TrRpcSessionIdHeader, TrRpcVersionHeader
#include <libtransmission/env.h> // tr_env_key_exists
#include <libtransmission/macros.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h> // JsonRpc::Version, tr_rpc_request_exec_async
#include <libtransmission/variant.h>
#include <libtransmission/version.h> // TR_USER_AGENT
#include <libtransmission/web.h>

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

void RpcClient::start(tr_session* const session) noexcept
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
    pending_.clear();
}

tr_web& RpcClient::web()
{
    if (!web_) {
        static auto* const default_mediator = new tr_web::Mediator{};
        web_ = tr_web::create(*default_mediator);
    }

    return *web_;
}

void RpcClient::fetch(std::string url, std::chrono::seconds const timeout, std::function<void(tr_web::FetchResponse)> on_done)
{
    // `gate` drops the reply if this client is destroyed before the fetch finishes
    auto on_fetched =
        [this, gate = ui_gate_, generation = generation_, on_done = std::move(on_done)](tr_web::FetchResponse const& response) {
            UiGate::post(gate, [this, generation, on_done, response = std::make_shared<tr_web::FetchResponse>(response)] {
                if (!is_stale(generation)) {
                    on_done(std::move(*response));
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

void RpcClient::report_network_response(uint64_t const request, std::optional<RequestError> error)
{
    auto const generation = generation_;
    auto const answered = !error;
    auto reconnecting = false;

    // e.g. a timeout that arrives after later requests got through says nothing about the connection now
    if (request > newest_answered_) {
        newest_answered_ = request;
        reconnecting = answered && has_network_error();
        network_error_ = std::move(error);
    }

    network_response(answered);
    if (reconnecting && !is_stale(generation)) {
        reconnected();
    }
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
    auto const id = next_id_++;
    if (on_done) {
        pending_.insert_or_assign(id, std::move(on_done));
    }

    if (!is_started()) {
        // answer on the UI thread anyway, so no callback runs inside exec()
        UiGate::post(ui_gate_, [this, id] {
            answer(id, { .args = {}, .error = RequestError{ .kind = RequestError::Kind::NotConnected } });
        });
        return;
    }

    auto req = build_request(method, id, std::move(args));
    if (session_ != nullptr) {
        send_embedded_request(std::move(req), id);
    } else {
        send_remote_request(std::make_shared<tr_variant const>(std::move(req)), id);
    }
}

void RpcClient::send_embedded_request(tr_variant&& req, int64_t const id)
{
    if (verbose_) {
        fmt::print("{:s}:{:d} sending req:\n{:s}\n", __FILE__, __LINE__, tr_variant_serde::json().to_string(req));
    }

    // Queued, because running the request here would make the UI thread wait for the session lock.
    // `gate` drops the reply if this client is destroyed first.
    tr_rpc_request_exec_async(session_, std::move(req), [this, gate = ui_gate_, id](tr_variant response) {
        auto result = parse_response_data(response);
        UiGate::post(gate, [this, id, result = std::move(result)] mutable { answer(id, std::move(result)); });
    });
}

void RpcClient::send_remote_request(std::shared_ptr<tr_variant const> req, int64_t const id, bool const is_resend)
{
    auto const generation = generation_;
    if (fire(data_send_progress, generation)) {
        return;
    }

    auto body = std::string{};
    {
        auto styled = req->clone(); // the closure keeps `req`, for a resend in another style
        api_compat::convert(styled, network_style_);
        body = tr_variant_serde::json().compact().to_string(styled);
    }
    body.shrink_to_fit(); // the writer leaves room for six times as much

    auto options = tr_web::FetchOptions{
        url_,
        [this,
         req = is_resend ? std::shared_ptr<tr_variant const>{} : std::move(req),
         generation,
         id,
         is_resend,
         request = ++request_count_](tr_web::FetchResponse const& response) mutable {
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

            auto retry_req = status == 409 && new_session_id && !is_resend ? std::move(req) :
                                                                             std::shared_ptr<tr_variant const>{};
            req.reset();

            UiGate::post(
                ui_gate_,
                [this,
                 generation,
                 id,
                 is_resend,
                 request,
                 req = std::move(retry_req),
                 transport_error = std::move(transport_error),
                 new_session_id,
                 is_tr5,
                 status,
                 parsed] mutable {
                    // a reply from before stop() belongs to the previous server
                    if (is_stale(generation)) {
                        return;
                    }

                    auto result = RpcResponse{};

                    // A 413 first: the server may close the connection on the rest of the upload.
                    // Take no session id or RPC style: a 413 doesn't carry their headers.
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
                            result.error = RequestError{ .kind = RequestError::Kind::UnexpectedReply, .http_status = status };
                        }
                    }

                    auto const is_network_error = result.error && result.error->is_network_error();
                    report_network_response(request, is_network_error ? result.error : std::nullopt);
                    answer(id, std::move(result));
                });
        },
        nullptr,
    };

    options.body = std::move(body);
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
    }

    return ret;
}

std::optional<RequestError> detail::transport_error(tr_web::FetchResponse const& response)
{
    using Failure = tr_web::FetchResponse::Failure;
    using Kind = RequestError::Kind;

    // `errmsg` last, since the failures with a kind of their own have it too
    if (response.did_timeout) {
        return RequestError{ .kind = Kind::TimedOut };
    }

    if (response.failure == Failure::CouldNotConnect) {
        return RequestError{ .kind = Kind::CouldNotConnect };
    }

    if (response.failure == Failure::ConnectionLost) {
        return RequestError{ .kind = Kind::ConnectionLost };
    }

    if (response.errmsg) {
        return RequestError{ .kind = Kind::Transport, .message = *response.errmsg };
    }

    return {};
}

} // namespace tr::app
