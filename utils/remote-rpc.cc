// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <libtransmission/api-compat.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>
#include <libtransmission/variant.h>
#include <libtransmission/web.h>

#include "remote.h"

using namespace std::literals;

using namespace tr::Values;

namespace tr::remote
{
namespace
{
namespace header_utils
{
void warn_if_unsupported_rpc_version(std::string_view const semver)
{
    static auto constexpr ExpectedMajor = TrRpcVersionSemverMajor;
    auto const major_str = semver.substr(0, semver.find('.'));
    if (auto const major = tr_num_parse<int>(major_str); major && *major > ExpectedMajor) {
        fmt::print(
            stderr,
            "Warning: Server RPC version is {:s}, which may be incompatible with our version {:s}.\n",
            semver,
            TrRpcVersionSemver);
    }
}
} // namespace header_utils

// Pull the session id (needed to retry a 409) and the RPC-version header out
// of a response, mirroring what the old curl header callback used to do.
void update_config_from_response(tr_web::FetchResponse const& response, RemoteConfig& config)
{
    if (auto const id = response.header(TrRpcSessionIdHeader); id) {
        config.session_id = std::string{ *id };
    }

    if (auto const version = response.header(TrRpcVersionHeader); version) {
        config.network_style = api_compat::Style::Tr5;
        header_utils::warn_if_unsupported_rpc_version(*version);
    }
}

void filter_ids(tr_variant::Map const& result, RemoteConfig& config)
{
    auto const* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    std::set<int64_t> ids;

    size_t pos = 0;
    bool negate = false;
    std::string_view arg;

    if (config.filter[pos] == '~') {
        ++pos;
        negate = true;
    }
    if (std::size(config.filter) > pos + 1 && config.filter[pos + 1] == ':') {
        arg = &config.filter[pos + 2];
    }

    for (auto const& t_var : *torrents) {
        auto const* const t = t_var.get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        auto const tor_id = t->value_if<int64_t>(TR_KEY_id).value_or(-1);
        if (tor_id < 0) {
            continue;
        }

        bool include = negate;
        auto const status = get_status_string(*t);
        switch (config.filter[pos]) {
        case 'i': // Status = Idle
            if (status == "Idle") {
                include = !include;
            }
            break;
        case 'd': // Downloading (Status is Downloading or Up&Down)
            if (status.contains("Down"sv)) {
                include = !include;
            }
            break;
        case 'u': // Uploading (Status is Uploading, Up&Down or Seeding
            if (status.contains("Up"sv) || status == "Seeding") {
                include = !include;
            }
            break;
        case 'l': // label
            if (auto* l = t->find_if<tr_variant::Vector>(TR_KEY_labels); l != nullptr) {
                for (auto const& label_var : *l) {
                    if (auto sv = label_var.value_if<std::string_view>(); sv && arg == *sv) {
                        include = !include;
                        break;
                    }
                }
            }
            break;
        case 'n': // Torrent name substring
            if (auto name = t->value_if<std::string_view>(TR_KEY_name); !name) {
                continue;
            } else if (name->contains(arg)) {
                include = !include;
            }
            break;
        case 'r': // Minimal ratio
            if (auto ratio = t->value_if<double>(TR_KEY_upload_ratio); !ratio) {
                continue;
            } else if (Ratio::from_double(*ratio).is_infinite() || *ratio >= std::stof(std::string{ arg })) {
                include = !include;
            }
            break;
        case 'w': // Not all torrent wanted
            if (auto total_size = t->value_if<int64_t>(TR_KEY_total_size).value_or(-1); total_size < 0) {
                continue;
            } else if (auto size_when_done = t->value_if<int64_t>(TR_KEY_size_when_done).value_or(-1); size_when_done < 0) {
                continue;
            } else if (total_size > size_when_done) {
                include = !include;
            }
            break;
        default:
            break;
        }

        if (include) {
            ids.insert(tor_id);
        }
    }

    auto& res = config.torrent_ids;
    res.clear();
    for (auto const& i : ids) {
        res += std::to_string(i) + ",";
    }
    if (res.empty()) {
        res = ","; // no selected torrents
    }
}

[[nodiscard]] int process_response(char const* rpcurl, std::string_view const response, RemoteConfig& config)
{
    if (config.json) {
        fmt::print("{:s}\n", response);
        return EXIT_SUCCESS;
    }

    if (config.debug) {
        fmt::print(stderr, "got response (len {:d}):\n--------\n{:s}\n--------\n", std::size(response), response);
    }

    auto parsed = tr_variant_serde::json().inplace().parse(response);
    if (!parsed) {
        fmt::print(stderr, "Unable to parse response '{}'\n", response);
        return EXIT_FAILURE;
    }
    api_compat::convert_incoming_data(*parsed);

    auto const* const top = parsed->get_if<tr_variant::Map>();
    if (top == nullptr) {
        fmt::print(stderr, "Response was not a JSON object\n");
        return EXIT_FAILURE;
    }

    if (auto const jsonrpc = top->value_if<std::string_view>(TR_KEY_jsonrpc); jsonrpc != JsonRpc::Version) {
        fmt::print(stderr, "Response was not JSON-RPC {:s}\n", JsonRpc::Version);
        return EXIT_FAILURE;
    }

    if (auto const* const errmap = top->find_if<tr_variant::Map>(TR_KEY_error)) {
        auto errmsg = std::optional<std::string_view>{};

        if (auto const* const data = errmap->find_if<tr_variant::Map>(TR_KEY_data)) {
            errmsg = data->value_if<std::string_view>(TR_KEY_error_string);
        }

        if (!errmsg) {
            errmsg = errmap->value_if<std::string_view>(TR_KEY_message);
        }

        fmt::print("Error: {:s}\n", errmsg.value_or("unknown error"sv));
        return EXIT_FAILURE;
    }

    auto empty_result = tr_variant::Map{};
    auto* result = top->find_if<tr_variant::Map>(TR_KEY_result);
    result = result != nullptr ? result : &empty_result;

    switch (top->value_if<int64_t>(TR_KEY_id).value_or(ID_NOOP)) {
    case ID_SESSION:
        print_session(*result);
        break;

    case ID_STATS:
        print_session_stats(*result);
        break;

    case ID_DETAILS:
        print_details(*result);
        break;

    case ID_FILES:
        print_file_list(*result);
        break;

    case ID_PEERS:
        print_peers(*result);
        break;

    case ID_LIST:
        print_torrent_list(*result);
        break;

    case ID_TRACKERS:
        print_trackers(*result);
        break;

    case ID_PORTTEST:
        print_port_test(*result);
        break;

    case ID_PIECES:
        print_pieces(*result);
        break;

    case ID_GROUPS:
        print_groups(*result);
        break;

    case ID_FILTER:
        filter_ids(*result, config);
        break;

    case ID_BLOCKLIST:
        print_blocklist_size(*result);
        break;

    case ID_TORRENT_ADD:
        if (auto* b = result->find_if<tr_variant::Map>(TR_KEY_torrent_added)) {
            if (auto const id = b->value_if<int64_t>(TR_KEY_id)) {
                config.torrent_ids = std::to_string(*id);
            }
        }
        [[fallthrough]];

    default:
        fmt::print("{:s} returned a successful response\n", rpcurl);
        break;
    }

    return EXIT_SUCCESS;
}

namespace flush_utils
{
[[nodiscard]] long get_timeout_secs(std::string_view req)
{
    if (req.contains(R"("method":"blocklist-update")") || req.contains(R"("method":"blocklist_update")")) {
        return 300L;
    }

    return 60L; /* default value */
}

// Lazily create the shared tr_web used for every request in this run.
[[nodiscard]] tr_web& web_for(RemoteConfig& config)
{
    if (!config.web) {
        config.web = tr_web::create(config.web_mediator);
    }

    return *config.web;
}

// Issue one RPC request and block until tr_web hands back the response.
[[nodiscard]] tr_web::FetchResponse blocking_fetch(RemoteConfig& config, std::string const& url, std::string const& payload)
{
    auto promise = std::make_shared<std::promise<tr_web::FetchResponse>>();
    auto future = promise->get_future();

    auto options = tr_web::FetchOptions{
        url,
        [promise](tr_web::FetchResponse const& response) { promise->set_value(response); },
        nullptr,
        std::chrono::seconds{ get_timeout_secs(payload) },
    };

    options.body = payload;

    // match the old curl setup: negotiate whatever auth scheme the server
    // offers and always allow an (optional) .netrc lookup
    options.auth_scheme = tr_web::FetchOptions::AuthScheme::Any;
    options.netrc_file = config.netrc;
    options.verbose = config.debug;

    if (config.use_ssl) {
        // most RPC servers sit behind a self-signed cert
        options.ssl_verify = false;
    }

    if (!std::empty(config.unix_socket_path)) {
        options.unix_socket_path = config.unix_socket_path;
    }

    if (!std::empty(config.session_id)) {
        options.headers.insert_or_assign(std::string{ TrRpcSessionIdHeader }, config.session_id);
    }

    if (auto const& auth = config.auth; !std::empty(auth)) {
        if (auto const colon = auth.find(':'); colon != std::string::npos) {
            options.username = auth.substr(0, colon);
            options.password = auth.substr(colon + 1U);
        } else {
            options.username = auth;
        }
    }

    web_for(config).fetch(std::move(options));
    return future.get();
}
} // namespace flush_utils
} // namespace

int flush(char const* rpcurl, tr_variant* const var, RemoteConfig& config)
{
    using namespace flush_utils;

    api_compat::convert(*var, config.network_style);
    auto const payload = tr_variant_serde::json().compact().to_string(*var);
    auto const scheme = config.use_ssl ? "https"sv : "http"sv;
    auto const rpcurl_http = fmt::format("{:s}://{:s}", scheme, rpcurl);

    if (config.debug) {
        fmt::print(stderr, "posting:\n--------\n{:s}\n--------\n", payload);
    }

    auto const response = blocking_fetch(config, rpcurl_http, payload);

    // pull the session id / rpc version out of the response headers
    update_config_from_response(response, config);

    auto status = EXIT_SUCCESS;
    switch (response.status) {
    case 200:
        status |= process_response(rpcurl, response.body, config);
        break;

    case 204:
        if (!config.json) {
            fmt::print("{:s} acknowledged notification\n", rpcurl);
        }
        break;

    case 409:
        // Session id failed. update_config_from_response() has already pulled
        // the new session id from this response's headers, so try again.
        status |= flush(rpcurl, var, config);
        break;

    case 0:
        // no HTTP response: connection failure or timeout
        fmt::print(stderr, "Unable to send request to '{}'\n", rpcurl_http);
        status |= EXIT_FAILURE;
        break;

    default:
        fmt::print(stderr, "Unexpected response: {:s}\n", response.body);
        status |= EXIT_FAILURE;
        break;
    }

    var->clear();

    return status;
}
} // namespace tr::remote
