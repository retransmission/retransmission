// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <compare>
#include <cstdint> // int64_t, uint8_t, uint64_t
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant> // std::monostate

#include <sigslot/signal.hpp>

#include <libtransmission/api-compat.h>
#include <libtransmission/quark.h>
#include <libtransmission/variant.h>
#include <libtransmission/web.h>

struct tr_session;

namespace tr::app
{

// Why a request failed. Each client maps `kind` to its own sentence, filled from the fields that kind names.
struct RequestError {
    enum class Kind : uint8_t {
        // the request was turned down
        Refused, // `message`: the session refused the request, for this reason
        RequestTooLarge, // HTTP 413: the request is over the server's `rpc_max_request_body_size`

        // what to add isn't a torrent, as this client found before sending it
        NotATorrent, // a file, or text that names nothing addable
        NotBitTorrent, // a magnet link for something other than BitTorrent

        // the network errors: the session couldn't be reached, or didn't answer in JSON-RPC
        NotConnected, // the client isn't started
        SessionStopped, // `RpcClient::stop()` came before the reply
        TimedOut,
        CouldNotConnect,
        ConnectionLost,
        Transport, // `message`: the transport failed, for this reason, e.g. curl's
        UnexpectedReply, // `http_status`: the server's reply isn't a JSON-RPC response
    };

    Kind kind = Kind::Refused;
    long http_status = 0; // `UnexpectedReply`'s
    // `Refused`'s and `Transport`'s, untranslated; empty when the session gave no reason
    std::string message = {}; // NOLINT(readability-redundant-member-init): lets designated initializers omit it

    // whether the session couldn't be reached or didn't answer in JSON-RPC,
    // rather than turning the request down
    [[nodiscard]] constexpr bool is_network_error() const noexcept
    {
        return kind != Kind::Refused && kind != Kind::RequestTooLarge && kind != Kind::NotATorrent &&
            kind != Kind::NotBitTorrent;
    }

    [[nodiscard]] auto operator<=>(RequestError const&) const = default;
};

struct RpcResponse {
    std::shared_ptr<tr_variant> args;
    std::optional<RequestError> error; // set when the request failed
    long http_status = 0; // HTTP status, or 0 for no response, or 200 for embedded

    [[nodiscard]] constexpr bool success() const noexcept
    {
        return !error;
    }

    // `args` as a map, or nullptr when the reply carries none, e.g. a network error
    [[nodiscard]] tr_variant::Map const* args_map() const noexcept
    {
        return args ? args->get_if<tr_variant::Map>() : nullptr;
    }

    // `args` as a map if the request succeeded. An error reply can carry `args` too, its `data.result`.
    [[nodiscard]] tr_variant::Map const* result_map() const noexcept
    {
        return success() ? args_map() : nullptr;
    }
};

// RPC client which speaks either to an embedded (in-process) session
// (tr_rpc_request_exec) or to a remote one (tr_web). Every response callback and signal is delivered
// on the UI thread by way of the injected `run_on_ui_thread` hook,
// so callers never see the libtransmission or curl worker threads.
class RpcClient
{
public:
    // Invoked with the response of a single request, always on the UI thread.
    using ResponseFunc = std::function<void(RpcResponse)>;

    // Marshals a function onto the UI thread, e.g. `Toolkit::run_on_ui_thread()`.
    // It must run `fn` on the thread that calls exec() and stop(),
    // because `fn` uses the client's state without locking.
    // It must queue `fn`, never run it inside the call, even on that thread:
    // a caller records a request's handle after exec() returns.
    // A function the client queued does nothing once the client is destroyed.
    using UiThreadFunc = std::function<void(std::function<void()>)>;

    explicit RpcClient(UiThreadFunc run_on_ui_thread);
    ~RpcClient();
    RpcClient(RpcClient&&) = delete;
    RpcClient(RpcClient const&) = delete;
    RpcClient& operator=(RpcClient&&) = delete;
    RpcClient& operator=(RpcClient const&) = delete;

    // Use an embedded session
    void start(tr_session* session) noexcept;

    // Use the remote server at `url` (scheme://host:port/path).
    void start(std::string url, std::optional<std::string> username = {}, std::optional<std::string> password = {});

    // Resets our internal url/session bookkeeping. does not stop a tr_session.
    // Answers every request still awaiting its reply with a "session stopped" network
    // error, in the order exec() was called, on the UI thread after this returns.
    // A reply that arrives later is dropped.
    void stop();

    // whether the client has an embedded session or a remote url
    [[nodiscard]] constexpr bool is_started() const noexcept
    {
        return session_ != nullptr || !std::empty(url_);
    }

    // the remote server's url, or empty when there isn't one
    [[nodiscard]] constexpr std::string const& url() const noexcept
    {
        return url_;
    }

    // The network error of the newest remote request answered, if it had one. The network
    // errors that `exec()` and `stop()` answer with don't count. Empty after `stop()`.
    [[nodiscard]] constexpr std::optional<RequestError> const& network_error() const noexcept
    {
        return network_error_;
    }

    [[nodiscard]] constexpr bool has_network_error() const noexcept
    {
        return network_error_.has_value();
    }

    // Queues `fn` on the UI thread. Safe to call from any thread.
    void run_on_ui_thread(std::function<void()> fn) const
    {
        run_on_ui_thread_(std::move(fn));
    }

    // Issue a request. `on_done` runs on the UI thread when it completes.
    // A request no session can answer, because the client isn't started or
    // because stop() came before the reply, reaches `on_done` only as a network
    // error, without firing signals or changing client state. So every
    // request gets exactly one reply, and a caller may count on it, unless this
    // client is destroyed first or a signal handler throws while handling the reply.
    void exec(tr_quark method, tr_variant::Map args, ResponseFunc on_done);
    void exec(tr_quark method, tr_variant* args, ResponseFunc on_done);

    // Downloads `url` from this process: through an embedded session, which has the user's
    // proxy, bind address and cookies, or else with this client's own connection.
    // `on_done` runs on the UI thread, unless `stop()` comes first.
    void fetch(std::string url, std::chrono::seconds timeout, std::function<void(tr_web::FetchResponse const&)> on_done);

    // Signals, fired on the UI thread. Connect with connect_scoped().
    sigslot::signal<> network_response; // after each remote reply, which may set or clear `network_error()`
    sigslot::signal<> reconnected; // after `network_response`, when a reply ends a network error
    sigslot::signal<> auth_required;
    sigslot::signal<> data_read_progress;
    sigslot::signal<> data_send_progress;

private:
    // Sends request `id`, whose `on_done` is in `pending_` if it has one.
    void send_embedded_request(tr_variant&& req, int64_t id);
    void send_remote_request(std::string body, int64_t id);

    // Hands request `id` its reply, if `pending_` holds its `on_done`.
    void answer(int64_t id, RpcResponse response);

    [[nodiscard]] tr_web& web();

    // whether `generation` predates the last stop()
    [[nodiscard]] constexpr bool is_stale(uint64_t const generation) const noexcept
    {
        return generation != generation_;
    }

    // the reply to a request no session can answer
    [[nodiscard]] static RpcResponse unreachable_response(RequestError::Kind kind);

    // `response`, an HTTP 200 body, as a reply; a network error unless it's a JSON-RPC response
    [[nodiscard]] static RpcResponse parse_response_data(tr_variant& response);

    // Fires `signal`. Returns true if a handler stopped the client.
    [[nodiscard]] bool fire(sigslot::signal<>& signal, uint64_t generation);

    // Sets `network_error()` to `error` if `request` is the newest answered yet, then fires
    // `data_read_progress` (unless `error`), `network_response`, and maybe `reconnected`,
    // stopping if any handler stops the client.
    void report_network_response(uint64_t generation, uint64_t request, std::optional<RequestError> error = {});

    tr::api_compat::Style network_style_ = tr::api_compat::default_style();
    tr_session* session_ = nullptr;
    std::string session_id_;
    std::string url_;
    std::optional<std::string> username_;
    std::optional<std::string> password_;
    uint64_t generation_ = {}; // incremented by stop()
    uint64_t request_count_ = {}; // numbers each remote request
    uint64_t newest_answered_ = {}; // the newest request answered; a reply to an older one leaves `network_error_` alone
    int64_t next_id_ = {}; // never reset, so a late reply's id matches no later request
    std::map<int64_t, ResponseFunc> pending_; // the `on_done` of each request awaiting its reply, by request id
    std::optional<RequestError> network_error_;
    bool const verbose_;

    std::shared_ptr<std::monostate const> const alive_ = std::make_shared<std::monostate const>();
    UiThreadFunc const run_on_ui_thread_; // after alive_, which it watches

    // Declared last so they're destroyed first: the curl thread must stop
    // before the signals it may fire.
    tr_web::Mediator web_mediator_;
    std::unique_ptr<tr_web> web_;
};

namespace detail
{

// The network error of a remote reply whose HTTP exchange failed, if it did.
// Public for tests; clients get it from `RpcClient`.
[[nodiscard]] std::optional<RequestError> transport_error(tr_web::FetchResponse const& response);

} // namespace detail

} // namespace tr::app
