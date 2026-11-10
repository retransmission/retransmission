// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <cstdint> // int64_t
#include <future>
#include <initializer_list>
#include <iterator> // std::inserter
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility> // std::move
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/rpc-server.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/variant.h>
#include <libtransmission/values.h>

#include "test-fixtures.h"

struct tr_session;

using namespace std::literals;

namespace tr::test
{

using RpcTest = SessionTest;

namespace
{
// true when a TCP connection to 127.0.0.1:`port` is accepted
[[nodiscard]] bool canConnectToLoopback(uint16_t const port)
{
    auto const sock = socket(PF_INET, SOCK_STREAM, 0);
    if (!is_valid_socket(sock)) {
        return false;
    }

    auto sin = sockaddr_in{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = htons(port);
    auto const connected = connect(sock, reinterpret_cast<sockaddr const*>(&sin), sizeof(sin)) == 0;
    tr_net_close_socket(sock);
    return connected;
}

[[nodiscard]] std::string makeRequest(tr_session* session, std::string_view const jsonreq)
{
    auto serde = tr_variant_serde::json().inplace();

    if (auto request = serde.parse(jsonreq)) {
        auto response = tr_variant{};
        tr_rpc_request_exec(session, std::move(*request), [&response](tr_variant&& resp) { response = std::move(resp); });
        return serde.to_string(response);
    }

    return {};
}

// the response to a `method` request with `params`
[[nodiscard]] tr_variant::Map rpcCall(tr_session* const session, tr_quark const method, tr_variant::Map params)
{
    auto request = tr_variant::Map{ 4U };
    request.try_emplace(TR_KEY_id, 12345);
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(method));
    request.try_emplace(TR_KEY_params, std::move(params));

    auto response = tr_variant{};
    tr_rpc_request_exec(session, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* const response_map = response.get_if<tr_variant::Map>();
    return response_map != nullptr ? std::move(*response_map) : tr_variant::Map{};
}

// the first torrent in a `torrent_get` response for `keys`
[[nodiscard]] tr_variant::Map torrentGetFirst(tr_session* const session, std::initializer_list<tr_quark> const keys)
{
    auto fields = tr_variant::Vector{};
    for (auto const key : keys) {
        fields.emplace_back(tr_quark_get_string_view(key));
    }

    auto params = tr_variant::Map{ 1U };
    params.try_emplace(TR_KEY_fields, std::move(fields));

    auto response = rpcCall(session, TR_KEY_torrent_get, std::move(params));
    auto* const result = response.find_if<tr_variant::Map>(TR_KEY_result);
    if (result == nullptr) {
        return {};
    }

    auto* const torrents = result->find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr || std::empty(*torrents)) {
        return {};
    }

    auto* const first = torrents->front().get_if<tr_variant::Map>();
    return first != nullptr ? std::move(*first) : tr_variant::Map{};
}

// `key` in the first object of the `list_key` array in `response`'s result
[[nodiscard]] std::optional<int64_t> firstResultInt(
    tr_variant::Map const& response,
    tr_quark const list_key,
    tr_quark const key)
{
    auto const* const result = response.find_if<tr_variant::Map>(TR_KEY_result);
    auto const* const list = result != nullptr ? result->find_if<tr_variant::Vector>(list_key) : nullptr;
    auto const* const first = list != nullptr && !std::empty(*list) ? list->front().get_if<tr_variant::Map>() : nullptr;
    return first != nullptr ? first->value_if<int64_t>(key) : std::nullopt;
}

struct OutOfRangeCase {
    tr_quark key;
    int64_t in_range;
    int64_t out_of_range; // a valid value other than `in_range` if cast to the setting's type
};

// Sets each case's `in_range` value and then its `out_of_range` value,
// expecting `get` to return `in_range` after both.
template<typename Set, typename Get>
void expectOutOfRangeIgnored(std::span<OutOfRangeCase const> const cases, Set const& set, Get const& get)
{
    for (auto const& [key, in_range, out_of_range] : cases) {
        auto const key_sv = tr_quark_get_string_view(key);
        set(key, in_range);
        EXPECT_EQ(get(key), in_range) << key_sv;
        set(key, out_of_range);
        EXPECT_EQ(get(key), in_range) << key_sv << " set to " << out_of_range;
    }
}
} // namespace

TEST_F(RpcTest, EmptyRequest)
{
    static auto constexpr Request = ""sv;

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, Request, [&response](tr_variant&& resp) { response = std::move(resp); });

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const* const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    EXPECT_EQ(result, nullptr);
    auto const* const error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    auto const error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, -32700); // don't use constants here in case they are wrong
    auto const error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Parse error"sv);
    auto const id = response_map->value_if<std::nullptr_t>(TR_KEY_id);
    EXPECT_TRUE(id);
}

TEST_F(RpcTest, NotArrayOrObject)
{
    auto requests = std::vector<tr_variant>{};
    requests.emplace_back(12345);
    requests.emplace_back(0.5);
    requests.emplace_back("12345"sv);
    requests.emplace_back(nullptr);
    requests.emplace_back(true);

    for (auto& req : requests) {
        auto response = tr_variant{};
        tr_rpc_request_exec(session_, std::move(req), [&response](tr_variant&& resp) { response = std::move(resp); });

        auto const* const response_map = response.get_if<tr_variant::Map>();
        ASSERT_NE(response_map, nullptr);
        auto const result = response_map->find(TR_KEY_result);
        EXPECT_EQ(result, std::end(*response_map));
        auto const* const error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
        ASSERT_NE(error, nullptr);
        auto const error_code = error->value_if<int64_t>(TR_KEY_code);
        ASSERT_TRUE(error_code);
        EXPECT_EQ(*error_code, -32600); // don't use constants here in case they are wrong
        auto const error_message = error->value_if<std::string_view>(TR_KEY_message);
        ASSERT_TRUE(error_message);
        EXPECT_EQ(*error_message, "Invalid Request"sv);
        auto const error_data = error->find_if<tr_variant::Map>(TR_KEY_data);
        ASSERT_NE(error_data, nullptr);
        auto const error_string = error_data->value_if<std::string_view>(TR_KEY_error_string);
        ASSERT_TRUE(error_string);
        EXPECT_EQ(*error_string, "request must be an Array or Object"sv);
        auto const id = response_map->value_if<std::nullptr_t>(TR_KEY_id);
        EXPECT_TRUE(id);
    }
}

TEST_F(RpcTest, JsonRpcWrongVersion)
{
    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_id, 12345);
    request.try_emplace(TR_KEY_jsonrpc, "1.0");
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const result = response_map->find(TR_KEY_result);
    EXPECT_EQ(result, std::end(*response_map));
    auto const* const error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    auto const error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, -32600); // don't use constants here in case they are wrong
    auto const error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Invalid Request"sv);
    auto const error_data = error->find_if<tr_variant::Map>(TR_KEY_data);
    ASSERT_NE(error_data, nullptr);
    auto const error_string = error_data->value_if<std::string_view>(TR_KEY_error_string);
    ASSERT_TRUE(error_string);
    EXPECT_EQ(*error_string, "JSON-RPC version is not 2.0"sv);
    auto const id = response_map->value_if<std::nullptr_t>(TR_KEY_id);
    EXPECT_TRUE(id);
}

TEST_F(RpcTest, idSync)
{
    auto ids = std::vector<tr_variant>{};
    ids.emplace_back(12345);
    ids.emplace_back(0.5);
    ids.emplace_back("12345"sv);
    ids.emplace_back(nullptr);

    for (auto const& request_id : ids) {
        auto request = tr_variant::Map{ 3U };
        request.try_emplace(TR_KEY_id, request_id.clone());
        request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

        auto const* const response_map = response.get_if<tr_variant::Map>();
        ASSERT_NE(response_map, nullptr);
        auto const* const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
        EXPECT_NE(result, nullptr);
        auto const error = response_map->find(TR_KEY_error);
        EXPECT_EQ(error, std::end(*response_map));
        switch (request_id.index()) {
        case tr_variant::IntIndex:
            EXPECT_EQ(request_id.value_if<int64_t>(), response_map->value_if<int64_t>(TR_KEY_id));
            break;
        case tr_variant::DoubleIndex:
            EXPECT_EQ(request_id.value_if<double>(), response_map->value_if<double>(TR_KEY_id));
            break;
        case tr_variant::StringIndex:
        case tr_variant::StringViewIndex:
            EXPECT_EQ(request_id.value_if<std::string_view>(), response_map->value_if<std::string_view>(TR_KEY_id));
            break;
        case tr_variant::NullIndex:
            EXPECT_EQ(request_id.value_if<std::nullptr_t>(), response_map->value_if<std::nullptr_t>(TR_KEY_id));
            break;
        default:
            break;
        }
    }
}

TEST_F(RpcTest, idWrongType)
{
    auto ids = std::vector<tr_variant>{};
    ids.emplace_back(tr_variant::Map{});
    ids.emplace_back(tr_variant::Vector{});
    ids.emplace_back(true);

    for (auto const& request_id : ids) {
        auto request = tr_variant::Map{ 3U };
        request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));
        request.try_emplace(TR_KEY_id, request_id.clone());

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

        auto const* const response_map = response.get_if<tr_variant::Map>();
        ASSERT_NE(response_map, nullptr);
        auto const result = response_map->find(TR_KEY_result);
        EXPECT_EQ(result, std::end(*response_map));
        auto const error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
        ASSERT_NE(error, nullptr);
        auto const error_code = error->value_if<int64_t>(TR_KEY_code);
        ASSERT_TRUE(error_code);
        EXPECT_EQ(*error_code, -32600); // don't use constants here in case they are wrong
        auto const error_message = error->value_if<std::string_view>(TR_KEY_message);
        ASSERT_TRUE(error_message);
        EXPECT_EQ(*error_message, "Invalid Request"sv);
        auto const error_data = error->find_if<tr_variant::Map>(TR_KEY_data);
        ASSERT_NE(error_data, nullptr);
        auto const error_string = error_data->value_if<std::string_view>(TR_KEY_error_string);
        ASSERT_TRUE(error_string);
        EXPECT_EQ(*error_string, "id type must be String, Number, or Null"sv);
        auto const id = response_map->value_if<std::nullptr_t>(TR_KEY_id);
        EXPECT_TRUE(id);
    }
}

TEST_F(RpcTest, tagSyncLegacy)
{
    auto request = tr_variant::Map{ 2U };
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));
    request.try_emplace(TR_KEY_tag, 12345);

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const result = response_map->value_if<std::string_view>(TR_KEY_result);
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, "success"sv);
    auto const tag = response_map->value_if<int64_t>(TR_KEY_tag);
    ASSERT_TRUE(tag);
    EXPECT_EQ(*tag, 12345);
}

TEST_F(RpcTest, idAsync)
{
    auto ids = std::vector<tr_variant>{};
    ids.emplace_back(12345);
    ids.emplace_back(0.5);
    ids.emplace_back("12345"sv);
    ids.emplace_back(nullptr);

    for (auto const& request_id : ids) {
        auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
        EXPECT_NE(nullptr, tor);

        auto params_map = tr_variant::Map{ 2U };
        params_map.try_emplace(TR_KEY_name, "512_test");
        params_map.try_emplace(TR_KEY_path, "files-filled-with-zeroes/512");

        auto request = tr_variant::Map{ 4U };
        request.try_emplace(TR_KEY_id, request_id.clone());
        request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_rename_path));
        request.try_emplace(TR_KEY_params, std::move(params_map));

        auto promise = std::promise<tr_variant>{};
        auto future = promise.get_future();
        tr_rpc_request_exec(session_, std::move(request), [&promise](tr_variant&& resp) {
            promise.set_value(std::move(resp));
        });
        auto const response = future.get();

        auto const* const response_map = response.get_if<tr_variant::Map>();
        ASSERT_NE(response_map, nullptr);
        auto const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
        EXPECT_NE(result, nullptr);
        auto const error = response_map->find(TR_KEY_error);
        EXPECT_EQ(error, std::end(*response_map));
        switch (request_id.index()) {
        case tr_variant::IntIndex:
            EXPECT_EQ(request_id.value_if<int64_t>(), response_map->value_if<int64_t>(TR_KEY_id));
            break;
        case tr_variant::DoubleIndex:
            EXPECT_EQ(request_id.value_if<double>(), response_map->value_if<double>(TR_KEY_id));
            break;
        case tr_variant::StringIndex:
        case tr_variant::StringViewIndex:
            EXPECT_EQ(request_id.value_if<std::string_view>(), response_map->value_if<std::string_view>(TR_KEY_id));
            break;
        case tr_variant::NullIndex:
            EXPECT_EQ(request_id.value_if<std::nullptr_t>(), response_map->value_if<std::nullptr_t>(TR_KEY_id));
            break;
        default:
            break;
        }

        // cleanup
        tr_torrentRemove(tor, false);
        EXPECT_TRUE(waitFor([this] { return std::empty(session_->torrents()); }, 5s));
    }
}

TEST_F(RpcTest, tagAsyncLegacy)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    EXPECT_NE(nullptr, tor);

    auto arguments_map = tr_variant::Map{ 2U };
    arguments_map.try_emplace(TR_KEY_name, "512_test");
    arguments_map.try_emplace(TR_KEY_path, "files-filled-with-zeroes/512");

    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_arguments, std::move(arguments_map));
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_rename_path));
    request.try_emplace(TR_KEY_tag, 12345);

    auto promise = std::promise<tr_variant>{};
    auto future = promise.get_future();
    tr_rpc_request_exec(session_, std::move(request), [&promise](tr_variant&& resp) { promise.set_value(std::move(resp)); });
    auto const response = future.get();

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const result = response_map->value_if<std::string_view>(TR_KEY_result);
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, "success"sv);
    auto const tag = response_map->value_if<int64_t>(TR_KEY_tag);
    ASSERT_TRUE(tag);
    EXPECT_EQ(*tag, 12345);

    // cleanup
    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, NotificationSync)
{
    auto request = tr_variant::Map{ 2U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    EXPECT_FALSE(response.has_value());
}

TEST_F(RpcTest, NotificationAsync)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    EXPECT_NE(nullptr, tor);

    auto params_map = tr_variant::Map{ 2U };
    params_map.try_emplace(TR_KEY_path, "files-filled-with-zeroes/512");
    params_map.try_emplace(TR_KEY_name, "512_test");

    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_rename_path));
    request.try_emplace(TR_KEY_params, std::move(params_map));

    auto promise = std::promise<tr_variant>{};
    auto future = promise.get_future();
    tr_rpc_request_exec(session_, std::move(request), [&promise](tr_variant&& resp) { promise.set_value(std::move(resp)); });
    auto const response = future.get();

    EXPECT_FALSE(response.has_value());

    // cleanup
    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, tagNoHandler)
{
    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, "sdgdhsgg");
    request.try_emplace(TR_KEY_id, 12345);

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const jsonrpc = response_map->value_if<std::string_view>(TR_KEY_jsonrpc);
    ASSERT_TRUE(jsonrpc);
    EXPECT_EQ(*jsonrpc, JsonRpc::Version);
    auto const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    EXPECT_EQ(result, nullptr);
    auto const error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    auto const error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, JsonRpc::Error::METHOD_NOT_FOUND);
    auto const error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Method not found"sv);
    auto const id = response_map->value_if<int64_t>(TR_KEY_id);
    ASSERT_TRUE(id);
    EXPECT_EQ(*id, 12345);
}

TEST_F(RpcTest, tagNoHandlerLegacy)
{
    auto request = tr_variant::Map{ 2U };
    request.try_emplace(TR_KEY_method, "sdgdhsgg");
    request.try_emplace(TR_KEY_tag, 12345);

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const result = response_map->value_if<std::string_view>(TR_KEY_result);
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, "no method name"sv);
    auto const tag = response_map->value_if<int64_t>(TR_KEY_tag);
    ASSERT_TRUE(tag);
    EXPECT_EQ(*tag, 12345);
}

TEST_F(RpcTest, batch)
{
    auto request_vec = tr_variant::Vector{};
    request_vec.reserve(8U);

    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));
    request.try_emplace(TR_KEY_id, 12345);
    request_vec.emplace_back(std::move(request));

    request = tr_variant::Map{ 2U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_set));
    request_vec.emplace_back(std::move(request));

    request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));
    request.try_emplace(TR_KEY_id, "12345"sv);
    request_vec.emplace_back(std::move(request));

    request = tr_variant::Map{ 1U };
    request.try_emplace(tr_quark_new("foo"sv), "boo"sv);
    request_vec.emplace_back(std::move(request));

    request_vec.emplace_back(1);

    request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, "dnfsojnsdkjf");
    request.try_emplace(TR_KEY_id, 12345);
    request_vec.emplace_back(std::move(request));

    request = tr_variant::Map{ 1U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, "dnfsojnsdkjf");
    request_vec.emplace_back(std::move(request));

    request = tr_variant::Map{ 2U };
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));
    request.try_emplace(TR_KEY_tag, 12345);
    request_vec.emplace_back(std::move(request));

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request_vec), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* const response_vec_ptr = response.get_if<tr_variant::Vector>();
    ASSERT_NE(response_vec_ptr, nullptr);
    auto const& response_vec = *response_vec_ptr;

    ASSERT_EQ(std::size(response_vec), 6U);

    auto const* response_map = response_vec[0].get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const* result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    EXPECT_NE(result, nullptr);
    auto error_it = response_map->find(TR_KEY_error);
    EXPECT_EQ(error_it, std::end(*response_map));
    auto id_int = response_map->value_if<int64_t>(TR_KEY_id);
    ASSERT_TRUE(id_int);
    EXPECT_EQ(*id_int, 12345);

    response_map = response_vec[1].get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    EXPECT_NE(result, nullptr);
    error_it = response_map->find(TR_KEY_error);
    EXPECT_EQ(error_it, std::end(*response_map));
    auto id_str = response_map->value_if<std::string_view>(TR_KEY_id);
    ASSERT_TRUE(id_str);
    EXPECT_EQ(*id_str, "12345"sv);

    response_map = response_vec[2].get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto result_it = response_map->find(TR_KEY_result);
    EXPECT_EQ(result_it, std::end(*response_map));
    auto error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    auto error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, -32600); // don't use constants here in case they are wrong
    auto error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Invalid Request"sv);
    auto id_null = response_map->value_if<std::nullptr_t>(TR_KEY_id);
    EXPECT_TRUE(id_null);

    response_map = response_vec[3].get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    result_it = response_map->find(TR_KEY_result);
    EXPECT_EQ(result_it, std::end(*response_map));
    error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, -32600); // don't use constants here in case they are wrong
    error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Invalid Request"sv);
    auto error_data = error->find_if<tr_variant::Map>(TR_KEY_data);
    ASSERT_NE(error_data, nullptr);
    auto error_string = error_data->value_if<std::string_view>(TR_KEY_error_string);
    ASSERT_TRUE(error_string);
    EXPECT_EQ(*error_string, "request must be an Object"sv);
    id_null = response_map->value_if<std::nullptr_t>(TR_KEY_id);
    EXPECT_TRUE(id_null);

    response_map = response_vec[4].get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    result_it = response_map->find(TR_KEY_result);
    EXPECT_EQ(result_it, std::end(*response_map));
    error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, -32601); // don't use constants here in case they are wrong
    error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Method not found"sv);
    id_int = response_map->value_if<int64_t>(TR_KEY_id);
    ASSERT_TRUE(id_int);
    EXPECT_EQ(*id_int, 12345);

    response_map = response_vec[5].get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    result_it = response_map->find(TR_KEY_result);
    EXPECT_EQ(result_it, std::end(*response_map));
    error = response_map->find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(error, nullptr);
    error_code = error->value_if<int64_t>(TR_KEY_code);
    ASSERT_TRUE(error_code);
    EXPECT_EQ(*error_code, -32600); // don't use constants here in case they are wrong
    error_message = error->value_if<std::string_view>(TR_KEY_message);
    ASSERT_TRUE(error_message);
    EXPECT_EQ(*error_message, "Invalid Request"sv);
    error_data = error->find_if<tr_variant::Map>(TR_KEY_data);
    ASSERT_NE(error_data, nullptr);
    error_string = error_data->value_if<std::string_view>(TR_KEY_error_string);
    ASSERT_TRUE(error_string);
    EXPECT_EQ(*error_string, "JSON-RPC version is not 2.0"sv);
    id_null = response_map->value_if<std::nullptr_t>(TR_KEY_id);
    EXPECT_TRUE(id_null);
}

/***
****
***/

TEST_F(RpcTest, sessionGet)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    EXPECT_NE(nullptr, tor);

    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_get));
    request.try_emplace(TR_KEY_id, 12345);

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto* args_map = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(args_map, nullptr);

    // what we expected
    static auto constexpr ExpectedKeysUnsorted = std::array{
        TR_KEY_alt_speed_down,
        TR_KEY_alt_speed_enabled,
        TR_KEY_alt_speed_time_begin,
        TR_KEY_alt_speed_time_day,
        TR_KEY_alt_speed_time_enabled,
        TR_KEY_alt_speed_time_end,
        TR_KEY_alt_speed_up,
        TR_KEY_anti_brute_force_enabled,
        TR_KEY_anti_brute_force_threshold,
        TR_KEY_bind_address_ipv4,
        TR_KEY_bind_address_ipv6,
        TR_KEY_bind_interface,
        TR_KEY_bind_interface_error,
        TR_KEY_bind_interface_status,
        TR_KEY_blocklist_date,
        TR_KEY_blocklist_enabled,
        TR_KEY_blocklist_size,
        TR_KEY_blocklist_updates_enabled,
        TR_KEY_blocklist_url,
        TR_KEY_cache_size_mib,
        TR_KEY_config_dir,
        TR_KEY_default_trackers,
        TR_KEY_dht_enabled,
        TR_KEY_download_dir,
        TR_KEY_download_dir_free_space,
        TR_KEY_download_queue_enabled,
        TR_KEY_download_queue_size,
        TR_KEY_encryption,
        TR_KEY_idle_seeding_limit,
        TR_KEY_idle_seeding_limit_enabled,
        TR_KEY_incomplete_dir,
        TR_KEY_incomplete_dir_enabled,
        TR_KEY_lpd_enabled,
        TR_KEY_peer_limit_global,
        TR_KEY_peer_limit_per_torrent,
        TR_KEY_peer_port,
        TR_KEY_peer_port_random_on_start,
        TR_KEY_pex_enabled,
        TR_KEY_port_forwarding_enabled,
        TR_KEY_preferred_transports,
        TR_KEY_queue_stalled_enabled,
        TR_KEY_queue_stalled_minutes,
        TR_KEY_recent_download_paths,
        TR_KEY_recent_relocate_paths,
        TR_KEY_rename_partial_files,
        TR_KEY_reqq,
        TR_KEY_rpc_bind_interface,
        TR_KEY_rpc_max_request_body_size,
        TR_KEY_rpc_version,
        TR_KEY_rpc_version_minimum,
        TR_KEY_rpc_version_semver,
        TR_KEY_script_torrent_added_enabled,
        TR_KEY_script_torrent_added_filename,
        TR_KEY_script_torrent_done_enabled,
        TR_KEY_script_torrent_done_filename,
        TR_KEY_script_torrent_done_seeding_enabled,
        TR_KEY_script_torrent_done_seeding_filename,
        TR_KEY_seed_queue_enabled,
        TR_KEY_seed_queue_size,
        TR_KEY_seed_ratio_limit,
        TR_KEY_seed_ratio_limited,
        TR_KEY_sequential_download,
        TR_KEY_session_id,
        TR_KEY_speed_limit_down,
        TR_KEY_speed_limit_down_enabled,
        TR_KEY_speed_limit_up,
        TR_KEY_speed_limit_up_enabled,
        TR_KEY_start_added_torrents,
        TR_KEY_tcp_enabled,
        TR_KEY_torrent_complete_verify_enabled,
        TR_KEY_trash_original_torrent_files,
        TR_KEY_units,
        TR_KEY_utp_enabled,
        TR_KEY_version,
    };

    auto const expected_keys = std::set<tr_quark>{ std::begin(ExpectedKeysUnsorted), std::end(ExpectedKeysUnsorted) };

    // what we got
    std::set<tr_quark> actual_keys;
    for (auto const& key : std::views::keys(*args_map)) {
        actual_keys.insert(key);
    }

    auto missing_keys = std::vector<tr_quark>{};
    std::ranges::set_difference(expected_keys, actual_keys, std::inserter(missing_keys, std::begin(missing_keys)));
    EXPECT_EQ(decltype(missing_keys){}, missing_keys);

    auto unexpected_keys = std::vector<tr_quark>{};
    std::ranges::set_difference(actual_keys, expected_keys, std::inserter(unexpected_keys, std::begin(unexpected_keys)));
    EXPECT_EQ(decltype(unexpected_keys){}, unexpected_keys);

    // cleanup
    tr_torrentRemove(tor, false);
}

// A settings reload moves a running RPC listener to its new address or port.
TEST_F(RpcTest, reloadMovesTheRpcListener)
{
    auto const old_port = freePort();
    auto const new_port = freePort();
    ASSERT_NE(0U, old_port) << "no free port on this host";
    ASSERT_NE(0U, new_port) << "no free port on this host";
    ASSERT_NE(old_port, new_port);

    auto const reload = [this](std::string_view const address, uint16_t const port) {
        auto settings = tr_sessionGetSettings(session_);
        settings.insert_or_assign(TR_KEY_rpc_enabled, true);
        settings.insert_or_assign(TR_KEY_rpc_bind_address, address);
        settings.insert_or_assign(TR_KEY_rpc_port, int64_t{ port });
        tr_sessionSet(session_, settings);
    };

    reload("127.0.0.1"sv, old_port);
    EXPECT_TRUE(waitFor([old_port] { return canConnectToLoopback(old_port); }, 5s));

    reload("127.0.0.1"sv, new_port);
    EXPECT_TRUE(waitFor([new_port] { return canConnectToLoopback(new_port); }, 5s));
    EXPECT_FALSE(canConnectToLoopback(old_port));

    // an invalid address falls back to the default, not to the previous address
    reload("10.0.0.256"sv, new_port);
    EXPECT_EQ("0.0.0.0"sv, rpcServer()->get_bind_address());
}

TEST_F(RpcTest, sessionBindInterface)
{
    auto request_map = tr_variant::Map{ 4U };
    request_map.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request_map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_set));
    request_map.try_emplace(TR_KEY_id, 12345);

    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_bind_interface, "lo0"sv);
    params.try_emplace(TR_KEY_bind_address_ipv4, "127.0.0.1"sv);
    request_map.try_emplace(TR_KEY_params, std::move(params));

    // Run on the session thread, as for a remote client, the binding is in
    // effect, both keys at once, by the time the reply comes
    auto response = tr_variant{};
    auto request = tr_variant{ std::move(request_map) };
    auto const [bind_interface_at_reply, bind_address_at_reply] = blockingRunInSessionThread([&] {
        tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });
        return std::pair{ session_->bind_interface(), session_->settings().bind_address_ipv4 };
    });
    EXPECT_EQ("lo0"sv, bind_interface_at_reply);
    EXPECT_EQ("127.0.0.1"sv, bind_address_at_reply);

    auto* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    EXPECT_NE(nullptr, response_map->find_if<tr_variant::Map>(TR_KEY_result));

    request_map = tr_variant::Map{ 4U };
    request_map.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request_map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_get));
    request_map.try_emplace(TR_KEY_id, 12346);

    params = tr_variant::Map{ 1U };
    auto fields = tr_variant::Vector{};
    fields.emplace_back(tr_quark_get_string_view(TR_KEY_bind_interface));
    params.try_emplace(TR_KEY_fields, std::move(fields));
    request_map.try_emplace(TR_KEY_params, std::move(params));

    response = {};
    request = tr_variant{ std::move(request_map) };
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* const get_response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(get_response_map, nullptr);
    auto* const result = get_response_map->find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(result, nullptr);
    auto const bind_interface = result->value_if<std::string_view>(TR_KEY_bind_interface);
    ASSERT_TRUE(bind_interface);
    EXPECT_EQ("lo0"sv, *bind_interface);
}

TEST_F(RpcTest, sessionGetNetworkInterfaces)
{
    auto request_map = tr_variant::Map{ 4U };
    request_map.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request_map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_get));
    request_map.try_emplace(TR_KEY_id, 12345);

    auto params = tr_variant::Map{ 1U };
    auto fields = tr_variant::Vector{};
    fields.emplace_back(tr_quark_get_string_view(TR_KEY_network_interfaces));
    params.try_emplace(TR_KEY_fields, std::move(fields));
    request_map.try_emplace(TR_KEY_params, std::move(params));

    auto response = tr_variant{};
    auto request = tr_variant{ std::move(request_map) };
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto* const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(result, nullptr);
    auto* const interfaces = result->find_if<tr_variant::Vector>(TR_KEY_network_interfaces);
    ASSERT_NE(interfaces, nullptr);

    auto const loopback = std::ranges::find_if(*interfaces, [](tr_variant const& iface) {
        auto const* const map = iface.get_if<tr_variant::Map>();
        return map != nullptr && map->value_if<std::string_view>(TR_KEY_name) == tr::test::LoopbackInterface;
    });
    ASSERT_EQ(TrNetCanBindInterface, loopback != std::end(*interfaces));
    if (!TrNetCanBindInterface) {
        return;
    }

    auto const* const addresses = loopback->get_if<tr_variant::Map>()->find_if<tr_variant::Vector>(TR_KEY_addresses);
    ASSERT_NE(addresses, nullptr);
    // each address carries its tags, which IPv4 addresses have none of
    auto const* const ipv4 = [addresses] -> tr_variant::Map const* {
        for (auto const& addr : *addresses) {
            if (auto const* const map = addr.get_if<tr_variant::Map>();
                map != nullptr && map->value_if<std::string_view>(TR_KEY_address) == "127.0.0.1"sv) {
                return map;
            }
        }
        return nullptr;
    }();
    ASSERT_NE(nullptr, ipv4);
    auto const* const tags = ipv4->find_if<tr_variant::Vector>(TR_KEY_tags);
    ASSERT_NE(nullptr, tags);
    EXPECT_TRUE(std::empty(*tags));
}

TEST_F(RpcTest, sessionBindAddresses)
{
    auto const set = [this](tr_quark const key, std::string_view const value) {
        auto request_map = tr_variant::Map{ 4U };
        request_map.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request_map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_set));
        request_map.try_emplace(TR_KEY_id, 12345);
        auto params = tr_variant::Map{ 1U };
        params.try_emplace(key, value);
        request_map.try_emplace(TR_KEY_params, std::move(params));

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, tr_variant{ std::move(request_map) }, [&response](tr_variant&& resp) {
            response = std::move(resp);
        });
        auto const* const response_map = response.get_if<tr_variant::Map>();
        return response_map != nullptr && response_map->find_if<tr_variant::Map>(TR_KEY_error) == nullptr;
    };
    auto const get = [this](tr_quark const key) {
        auto request_map = tr_variant::Map{ 4U };
        request_map.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request_map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_get));
        request_map.try_emplace(TR_KEY_id, 12346);
        auto params = tr_variant::Map{ 1U };
        auto fields = tr_variant::Vector{};
        fields.emplace_back(tr_quark_get_string_view(key));
        params.try_emplace(TR_KEY_fields, std::move(fields));
        request_map.try_emplace(TR_KEY_params, std::move(params));

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, tr_variant{ std::move(request_map) }, [&response](tr_variant&& resp) {
            response = std::move(resp);
        });
        auto const* const response_map = response.get_if<tr_variant::Map>();
        auto const* const result = response_map != nullptr ? response_map->find_if<tr_variant::Map>(TR_KEY_result) : nullptr;
        auto const value = result != nullptr ? result->value_if<std::string_view>(key) : std::nullopt;
        return std::string{ value.value_or("<missing>"sv) };
    };

    EXPECT_TRUE(set(TR_KEY_bind_address_ipv4, "127.0.0.1"sv));
    EXPECT_TRUE(waitFor([&] { return get(TR_KEY_bind_address_ipv4) == "127.0.0.1"sv; }, 5s));
    EXPECT_TRUE(set(TR_KEY_bind_address_ipv6, "::1"sv));
    EXPECT_TRUE(waitFor([&] { return get(TR_KEY_bind_address_ipv6) == "::1"sv; }, 5s));

    // a malformed address, one of the other family, or one with a port leaves the setting alone
    EXPECT_FALSE(set(TR_KEY_bind_address_ipv4, "::1"sv));
    EXPECT_FALSE(set(TR_KEY_bind_address_ipv4, "not an address"sv));
    EXPECT_FALSE(set(TR_KEY_bind_address_ipv4, "127.0.0.1:51413"sv));
    EXPECT_FALSE(set(TR_KEY_bind_address_ipv6, "127.0.0.1"sv));
    EXPECT_FALSE(set(TR_KEY_bind_address_ipv6, "[::1]:80"sv));
    EXPECT_FALSE(set(TR_KEY_bind_address_ipv6, "[::1]"sv));
    EXPECT_EQ("127.0.0.1"sv, get(TR_KEY_bind_address_ipv4));
    EXPECT_EQ("::1"sv, get(TR_KEY_bind_address_ipv6));

    // empty means any address
    EXPECT_TRUE(set(TR_KEY_bind_address_ipv4, ""sv));
    EXPECT_TRUE(waitFor([&] { return std::empty(get(TR_KEY_bind_address_ipv4)); }, 5s));
}

TEST_F(RpcTest, sessionRpcBindInterfaceIsReadOnly)
{
    auto const exec = [this](tr_quark const method, tr_variant::Map params) {
        auto request_map = tr_variant::Map{ 4U };
        request_map.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request_map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(method));
        request_map.try_emplace(TR_KEY_id, 12345);
        request_map.try_emplace(TR_KEY_params, std::move(params));

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, tr_variant{ std::move(request_map) }, [&response](tr_variant&& resp) {
            response = std::move(resp);
        });
        return response;
    };

    auto set_params = tr_variant::Map{ 1U };
    set_params.try_emplace(TR_KEY_rpc_bind_interface, tr::test::LoopbackInterface);
    exec(TR_KEY_session_set, std::move(set_params));

    auto get_params = tr_variant::Map{ 1U };
    auto fields = tr_variant::Vector{};
    fields.emplace_back(tr_quark_get_string_view(TR_KEY_rpc_bind_interface));
    get_params.try_emplace(TR_KEY_fields, std::move(fields));
    auto const response = exec(TR_KEY_session_get, std::move(get_params));

    auto const* const response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto const* const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(result, nullptr);
    auto const rpc_bind_interface = result->value_if<std::string_view>(TR_KEY_rpc_bind_interface);
    ASSERT_TRUE(rpc_bind_interface);
    EXPECT_EQ(""sv, *rpc_bind_interface);
}

// A settings reload moves a running RPC listener onto its new interface.
TEST_F(RpcTest, reloadRebindsTheRpcListener)
{
    if (!TrNetCanBindInterface) {
        GTEST_SKIP() << "this platform can't bind sockets to an interface by name";
    }

    auto const other = tr::test::otherInterface();
    if (!other) {
        GTEST_SKIP() << "needs a network interface besides loopback";
    }

    auto const port = freePort();
    ASSERT_NE(0U, port) << "no free port on this host";

    auto const reload = [this, port](std::string_view const bind_interface) {
        auto settings = tr_sessionGetSettings(session_);
        settings.insert_or_assign(TR_KEY_rpc_enabled, true);
        settings.insert_or_assign(TR_KEY_rpc_bind_address, "127.0.0.1"sv);
        settings.insert_or_assign(TR_KEY_rpc_port, int64_t{ port });
        settings.insert_or_assign(TR_KEY_rpc_bind_interface, bind_interface);
        tr_sessionSet(session_, settings);
    };
    auto const reachable = [port] {
        return canConnectToLoopback(port);
    };

    reload(""sv);
    EXPECT_TRUE(waitFor(reachable, 5s));

    // traffic from this host arrives on loopback, which a listener bound to another interface refuses
    reload(*other);
    EXPECT_TRUE(waitFor([&reachable] { return !reachable(); }, 5s)) << *other;

    reload(LoopbackInterface);
    EXPECT_TRUE(waitFor(reachable, 5s));
}

// A listener whose interface was missing when it started binds once the interface appears.
TEST_F(RpcTest, rpcListenerRestartsWhenItsInterfaceAppears)
{
    if (!TrNetCanBindInterface) {
        GTEST_SKIP() << "this platform can't bind sockets to an interface by name";
    }

    auto const port = freePort();
    ASSERT_NE(0U, port) << "no free port on this host";

    auto settings = tr_sessionGetSettings(session_);
    settings.insert_or_assign(TR_KEY_rpc_enabled, true);
    settings.insert_or_assign(TR_KEY_rpc_bind_address, "127.0.0.1"sv);
    settings.insert_or_assign(TR_KEY_rpc_port, int64_t{ port });
    settings.insert_or_assign(TR_KEY_rpc_bind_interface, LoopbackInterface);
    tr_sessionSet(session_, settings);
    ASSERT_TRUE(waitFor([port] { return canConnectToLoopback(port); }, 5s));

    // pretend loopback was missing when the listener started, and has now appeared
    auto index = std::promise<unsigned>{};
    session_->run_in_session_thread([server = rpcServer(), &index] {
        server->bound_interface_index_ = 0U;
        server->check_bound_interface();
        index.set_value(server->bound_interface_index_);
    });
    auto future = index.get_future();
    ASSERT_EQ(std::future_status::ready, future.wait_for(5s));
    EXPECT_EQ(tr_net_interface_index(LoopbackInterface), future.get());
    EXPECT_TRUE(waitFor([port] { return canConnectToLoopback(port); }, 5s));
}

TEST_F(RpcTest, torrentGet)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    EXPECT_NE(nullptr, tor);

    auto params = tr_variant::Map{ 1U };
    auto fields = tr_variant::Vector{};
    fields.emplace_back(tr_quark_get_string_view(TR_KEY_id));
    params.try_emplace(TR_KEY_fields, std::move(fields));

    auto request = tr_variant::Map{ 4U };
    request.try_emplace(TR_KEY_id, 12345);
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_get));
    request.try_emplace(TR_KEY_params, std::move(params));

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto* result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(result, nullptr);

    auto* torrents = result->find_if<tr_variant::Vector>(TR_KEY_torrents);
    ASSERT_NE(torrents, nullptr);
    EXPECT_EQ(1UL, std::size(*torrents));

    auto* first_torrent = (*torrents)[0].get_if<tr_variant::Map>();
    ASSERT_NE(first_torrent, nullptr);
    auto first_torrent_id = first_torrent->value_if<int64_t>(TR_KEY_id);
    ASSERT_TRUE(first_torrent_id);
    EXPECT_EQ(1, *first_torrent_id);

    // cleanup
    tr_torrentRemove(tor, false);
}

// `tr_torrentRemove()` queues the removal on the session thread; a request that
// runs before that queue drains must already leave the torrent out.
TEST_F(RpcTest, torrentGetOmitsATorrentWhoseRemovalIsPending)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ(torrentGetFirst(session_, { TR_KEY_id }).value_if<int64_t>(TR_KEY_id), tr_torrentId(tor));

    tr_torrentRemove(tor, false);
    EXPECT_TRUE(std::empty(torrentGetFirst(session_, { TR_KEY_id })));
}

TEST_F(RpcTest, torrentGetIsFolder)
{
    // the zero torrent holds three files, so its content lands in a directory
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    auto const fields = torrentGetFirst(session_, { TR_KEY_is_folder });
    EXPECT_EQ(fields.value_if<bool>(TR_KEY_is_folder), true);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetCheckedBytesIsZeroWhenNotVerifying)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    auto const fields = torrentGetFirst(session_, { TR_KEY_checked_bytes, TR_KEY_recheck_progress });
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_checked_bytes), 0);
    EXPECT_EQ(fields.value_if<double>(TR_KEY_recheck_progress), 0.0);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetMetadataCounts)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    auto const fields = torrentGetFirst(session_, { TR_KEY_metadata_have, TR_KEY_metadata_size });
    auto const expected = static_cast<int64_t>(tor->info_dict_size());
    EXPECT_GT(expected, 0);
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_metadata_have), expected);
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_metadata_size), expected);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetMetadataCountsAreZeroForNewMagnet)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const fields = torrentGetFirst(session_, { TR_KEY_metadata_have, TR_KEY_metadata_size });
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_metadata_have), 0);
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_metadata_size), 0);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetProgressIsTheExactQuotient)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);

    auto const st = tr_torrentStat(tor);
    auto const expected = static_cast<double>(st.have_valid + st.have_unchecked) / static_cast<double>(st.size_when_done);
    auto const fields = torrentGetFirst(session_, { TR_KEY_percent_done, TR_KEY_upload_ratio });
    EXPECT_EQ(fields.value_if<double>(TR_KEY_percent_done), expected);
    EXPECT_EQ(fields.value_if<double>(TR_KEY_upload_ratio), 0.0);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetUploadRatioOfAMagnetIsNotAvailable)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const fields = torrentGetFirst(session_, { TR_KEY_percent_done, TR_KEY_upload_ratio });
    EXPECT_EQ(fields.value_if<double>(TR_KEY_percent_done), 0.0);
    EXPECT_EQ(fields.value_if<double>(TR_KEY_upload_ratio), tr::Values::Ratio::WireNone);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetSeedRatioBytes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_torrentSetRatioMode(tor, TR_RATIOLIMIT_SINGLE);
    tr_torrentSetRatioLimit(tor, 2.0);

    auto const goal = static_cast<int64_t>(tr_torrentStat(tor).size_when_done * 2U);
    EXPECT_GT(goal, 0);
    auto const fields = torrentGetFirst(session_, { TR_KEY_seed_ratio_bytes_goal, TR_KEY_seed_ratio_bytes_left });
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_seed_ratio_bytes_goal), goal);
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_seed_ratio_bytes_left), goal);

    tr_torrentRemove(tor, false);
}

// the seed ratio only applies once the download is done
TEST_F(RpcTest, torrentGetSeedRatioBytesLeftIsZeroWhileDownloading)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    tr_torrentSetRatioMode(tor, TR_RATIOLIMIT_SINGLE);
    tr_torrentSetRatioLimit(tor, 2.0);

    auto const fields = torrentGetFirst(session_, { TR_KEY_seed_ratio_bytes_goal, TR_KEY_seed_ratio_bytes_left });
    EXPECT_GT(fields.value_if<int64_t>(TR_KEY_seed_ratio_bytes_goal).value_or(0), 0);
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_seed_ratio_bytes_left), 0);

    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentGetCurrentDir)
{
    tr_sessionSetIncompleteDirEnabled(session_, true);
    auto const download_dir = tr_sessionGetDownloadDir(session_);
    auto const incomplete_dir = tr_sessionGetIncompleteDir(session_);
    ASSERT_NE(download_dir, incomplete_dir);

    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    auto const get_current_dir = [this] -> std::optional<std::string> {
        // spelled as a client sends it, so that the test pins the key's name
        static auto constexpr Request =
            R"json({"id":12345,"jsonrpc":"2.0","method":"torrent_get","params":{"fields":["current_dir"]}})json"sv;

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, Request, [&response](tr_variant&& resp) { response = std::move(resp); });

        auto const* const response_map = response.get_if<tr_variant::Map>();
        if (response_map == nullptr) {
            return {};
        }
        auto const* const result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
        if (result == nullptr) {
            return {};
        }
        auto const* const torrents = result->find_if<tr_variant::Vector>(TR_KEY_torrents);
        if (torrents == nullptr || std::size(*torrents) != 1U) {
            return {};
        }
        auto const* const torrent = torrents->front().get_if<tr_variant::Map>();
        if (torrent == nullptr) {
            return {};
        }
        auto const current_dir = torrent->value_if<std::string_view>(TR_KEY_current_dir);
        if (!current_dir) {
            return {};
        }
        return std::string{ *current_dir };
    };

    // no file is on disk yet, so the incomplete dir is current
    EXPECT_EQ(incomplete_dir, get_current_dir());

    // a file found in the download dir makes it current, though the torrent is unfinished
    createFileWithContents(tr_pathbuf{ download_dir, '/', tr_torrentFile(tor, 0).name }, "partial"sv);
    auto const set_location = [this, tor, &download_dir] {
        auto& state = newLocationState();
        tr_torrentSetLocation(tor, download_dir, false, &state);
        return state;
    };
    ASSERT_EQ(TR_LOC_DONE, blockingRunInSessionThread(set_location));
    ASSERT_FALSE(tor->is_done());
    EXPECT_EQ(download_dir, get_current_dir());

    // cleanup
    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentSetIgnoresOutOfRangeIntegers)
{
    static auto constexpr Cases = std::to_array<OutOfRangeCase>({
        { .key = TR_KEY_bandwidth_priority, .in_range = TR_PRI_HIGH, .out_of_range = 255 },
        { .key = TR_KEY_bandwidth_priority, .in_range = TR_PRI_HIGH, .out_of_range = 256 },
        { .key = TR_KEY_download_limit, .in_range = 100, .out_of_range = -1 },
        { .key = TR_KEY_peer_limit, .in_range = 500, .out_of_range = 99999 },
        { .key = TR_KEY_peer_limit, .in_range = 500, .out_of_range = -1 },
        { .key = TR_KEY_queue_position, .in_range = 0, .out_of_range = -1 },
        { .key = TR_KEY_seed_idle_limit, .in_range = 30, .out_of_range = 70000 },
        { .key = TR_KEY_seed_idle_limit, .in_range = 30, .out_of_range = -1 },
        { .key = TR_KEY_seed_idle_mode, .in_range = TR_IDLELIMIT_SINGLE, .out_of_range = 256 },
        { .key = TR_KEY_seed_ratio_mode, .in_range = TR_RATIOLIMIT_SINGLE, .out_of_range = 256 },
        { .key = TR_KEY_upload_limit, .in_range = 100, .out_of_range = -1 },
    });

    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    // a torrent queued behind `tor`, so that a wrapped queue_position would move `tor`
    auto builder = tr_torrent_builder{ session_ };
    builder.set_metainfo_from_magnet_link("0123456789abcdef0123456789abcdef01234567"sv);
    builder.set_paused(true);
    auto* const other = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, other);

    auto const make_params = [id = tr_torrentId(tor)] {
        auto ids = tr_variant::Vector{};
        ids.emplace_back(id);
        auto params = tr_variant::Map{ 2U };
        params.try_emplace(TR_KEY_ids, std::move(ids));
        return params;
    };
    auto const set = [this, &make_params](tr_quark const key, int64_t const value) {
        auto params = make_params();
        params.try_emplace(key, value);
        std::ignore = rpcCall(session_, TR_KEY_torrent_set, std::move(params));
    };
    auto const get = [this, &make_params](tr_quark const key) {
        auto fields = tr_variant::Vector{};
        fields.emplace_back(tr_quark_get_string_view(key));
        auto params = make_params();
        params.try_emplace(TR_KEY_fields, std::move(fields));
        return firstResultInt(rpcCall(session_, TR_KEY_torrent_get, std::move(params)), TR_KEY_torrents, key);
    };
    expectOutOfRangeIgnored(Cases, set, get);

    // cleanup
    tr_torrentRemove(other, false);
    tr_torrentRemove(tor, false);
}

TEST_F(RpcTest, torrentAddIgnoresOutOfRangeIntegers)
{
    auto params = tr_variant::Map{ 4U };
    params.try_emplace(TR_KEY_filename, "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"sv);
    params.try_emplace(TR_KEY_paused, true);
    params.try_emplace(TR_KEY_bandwidth_priority, 257); // TR_PRI_HIGH if cast to int8_t
    params.try_emplace(TR_KEY_peer_limit, 99999); // 34463 if cast to uint16_t
    std::ignore = rpcCall(session_, TR_KEY_torrent_add, std::move(params));

    auto const fields = torrentGetFirst(session_, { TR_KEY_id, TR_KEY_bandwidth_priority, TR_KEY_peer_limit });
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_bandwidth_priority), int64_t{ TR_PRI_NORMAL });
    EXPECT_EQ(fields.value_if<int64_t>(TR_KEY_peer_limit), tr_sessionGetPeerLimitPerTorrent(session_));

    // cleanup
    auto* const tor = tr_torrentFindFromId(session_, fields.value_if<tr_torrent_id_t>(TR_KEY_id).value_or(0));
    ASSERT_NE(nullptr, tor);
    tr_torrentRemove(tor, false);
}

// torrent_set rejects such a piece index the same way
TEST_F(RpcTest, torrentAddRejectsOutOfRangeSequentialDownloadFromPiece)
{
    auto params = tr_variant::Map{ 3U };
    params.try_emplace(TR_KEY_filename, "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"sv);
    params.try_emplace(TR_KEY_paused, true);
    params.try_emplace(TR_KEY_sequential_download_from_piece, int64_t{ 1 } << 32); // 0 if cast to uint32_t
    auto const response = rpcCall(session_, TR_KEY_torrent_add, std::move(params));

    auto const* const error = response.find_if<tr_variant::Map>(TR_KEY_error);
    ASSERT_NE(nullptr, error);
    EXPECT_EQ(error->value_if<int64_t>(TR_KEY_code), JsonRpc::Error::INVALID_PARAMS);
    EXPECT_TRUE(std::empty(session_->torrents()));
}

TEST_F(RpcTest, groupSetIgnoresOutOfRangeIntegers)
{
    static auto constexpr Cases = std::to_array<OutOfRangeCase>({
        { .key = TR_KEY_speed_limit_down, .in_range = 100, .out_of_range = -1 },
        { .key = TR_KEY_speed_limit_up, .in_range = 100, .out_of_range = -1 },
    });
    static auto constexpr Name = "test"sv;

    auto const set = [this](tr_quark const key, int64_t const value) {
        auto params = tr_variant::Map{ 2U };
        params.try_emplace(TR_KEY_name, Name);
        params.try_emplace(key, value);
        std::ignore = rpcCall(session_, TR_KEY_group_set, std::move(params));
    };
    auto const get = [this](tr_quark const key) {
        auto params = tr_variant::Map{ 1U };
        params.try_emplace(TR_KEY_name, Name);
        return firstResultInt(rpcCall(session_, TR_KEY_group_get, std::move(params)), TR_KEY_group, key);
    };
    expectOutOfRangeIgnored(Cases, set, get);
}

TEST_F(RpcTest, sessionSetIgnoresOutOfRangeIntegers)
{
    static auto constexpr Cases = std::to_array<OutOfRangeCase>({
        { .key = TR_KEY_alt_speed_down, .in_range = 100, .out_of_range = -1 },
        { .key = TR_KEY_alt_speed_time_begin, .in_range = 60, .out_of_range = -1 },
        { .key = TR_KEY_alt_speed_time_end, .in_range = 120, .out_of_range = -1 },
        { .key = TR_KEY_alt_speed_up, .in_range = 100, .out_of_range = -1 },
        { .key = TR_KEY_anti_brute_force_threshold, .in_range = 50, .out_of_range = -1 },
        { .key = TR_KEY_cache_size_mib, .in_range = 8, .out_of_range = -1 },
        { .key = TR_KEY_download_queue_size, .in_range = 3, .out_of_range = -1 },
        { .key = TR_KEY_idle_seeding_limit, .in_range = 30, .out_of_range = 70000 },
        { .key = TR_KEY_idle_seeding_limit, .in_range = 30, .out_of_range = -1 },
        { .key = TR_KEY_peer_limit_global, .in_range = 500, .out_of_range = 99999 },
        { .key = TR_KEY_peer_limit_global, .in_range = 500, .out_of_range = -1 },
        { .key = TR_KEY_peer_limit_per_torrent, .in_range = 500, .out_of_range = 99999 },
        { .key = TR_KEY_peer_limit_per_torrent, .in_range = 500, .out_of_range = -1 },
        { .key = TR_KEY_reqq, .in_range = 100, .out_of_range = -1 },
        { .key = TR_KEY_seed_queue_size, .in_range = 3, .out_of_range = -1 },
        { .key = TR_KEY_speed_limit_down, .in_range = 100, .out_of_range = -1 },
        { .key = TR_KEY_speed_limit_up, .in_range = 100, .out_of_range = -1 },
    });

    auto const set = [this](tr_quark const key, int64_t const value) {
        auto params = tr_variant::Map{ 1U };
        params.try_emplace(key, value);
        std::ignore = rpcCall(session_, TR_KEY_session_set, std::move(params));
    };
    auto const get = [this](tr_quark const key) {
        auto fields = tr_variant::Vector{};
        fields.emplace_back(tr_quark_get_string_view(key));
        auto params = tr_variant::Map{ 1U };
        params.try_emplace(TR_KEY_fields, std::move(fields));
        auto const response = rpcCall(session_, TR_KEY_session_get, std::move(params));
        auto const* const result = response.find_if<tr_variant::Map>(TR_KEY_result);
        return result != nullptr ? result->value_if<int64_t>(key) : std::nullopt;
    };
    expectOutOfRangeIgnored(Cases, set, get);
}

TEST_F(RpcTest, recentlyActiveEmptyOnStartup)
{
    static auto constexpr TorrentFile = LIBTRANSMISSION_TEST_ASSETS_DIR "/debian-11.2.0-amd64-DVD-1.iso.torrent"sv;
    static auto constexpr ResumeFile = LIBTRANSMISSION_TEST_ASSETS_DIR "/debian-11.2.0-amd64-DVD-1.iso.resume"sv;

    if (auto error = tr_error{};
        !tr_sys_path_copy(
            TorrentFile,
            tr_pathbuf{ session_->torrentDir(), "/c9a337562cb0360fd6f5ab40fd2b1b81d5325dbd.torrent"sv },
            &error) ||
        !tr_sys_path_copy(
            ResumeFile,
            tr_pathbuf{ session_->resumeDir(), "/c9a337562cb0360fd6f5ab40fd2b1b81d5325dbd.resume"sv },
            &error)) {
        GTEST_SKIP() << fmt::format("Failed to setup torrents and resume dir: {} ({})", error.message(), error.code());
    }

    auto builder = tr_torrent_builder{ session_ };
    builder.set_paused(false);
    EXPECT_EQ(tr_sessionLoadTorrents(session_, &builder), 1U);

    // Query recently_active. Should be empty
    auto fields = tr_variant::Vector{};
    fields.emplace_back(tr_quark_get_string_view(TR_KEY_id));
    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_fields, std::move(fields));
    params.try_emplace(TR_KEY_ids, tr_quark_get_string_view(TR_KEY_recently_active));
    auto request = tr_variant::Map{ 4U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_get));
    request.try_emplace(TR_KEY_id, 12345);
    request.try_emplace(TR_KEY_params, std::move(params));

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto* result = response_map->find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(result, nullptr);

    auto* torrents = result->find_if<tr_variant::Vector>(TR_KEY_torrents);
    ASSERT_NE(torrents, nullptr);
    EXPECT_EQ(0UL, std::size(*torrents));
}

TEST_F(RpcTest, torrentGetLegacy)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    EXPECT_NE(nullptr, tor);

    auto request = tr_variant::Map{ 2U };
    request.try_emplace(TR_KEY_method, tr_quark_get_string_view(TR_KEY_torrent_get_kebab));

    auto args_in = tr_variant::Map{ 1U };
    auto fields = tr_variant::Vector{};
    fields.emplace_back(tr_quark_get_string_view(TR_KEY_id));
    args_in.try_emplace(TR_KEY_fields, std::move(fields));
    request.try_emplace(TR_KEY_arguments, std::move(args_in));

    auto response = tr_variant{};
    tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });

    auto* response_map = response.get_if<tr_variant::Map>();
    ASSERT_NE(response_map, nullptr);
    auto* args_out = response_map->find_if<tr_variant::Map>(TR_KEY_arguments);
    ASSERT_NE(args_out, nullptr);

    auto* torrents = args_out->find_if<tr_variant::Vector>(TR_KEY_torrents);
    ASSERT_NE(torrents, nullptr);
    EXPECT_EQ(1UL, std::size(*torrents));

    auto* first_torrent = (*torrents)[0].get_if<tr_variant::Map>();
    ASSERT_NE(first_torrent, nullptr);
    auto first_torrent_id = first_torrent->value_if<int64_t>(TR_KEY_id);
    ASSERT_TRUE(first_torrent_id);
    EXPECT_EQ(1, *first_torrent_id);

    // cleanup
    tr_torrentRemove(tor, false);
}

namespace free_space_test
{
constexpr std::string_view BadRequest = R"json({
    "id": 39693,
    "jsonrpc": "2.0",
    "method": "free_space",
    "params": {
        "path": "this/path/is/not/absolute"
    }
})json";
constexpr std::string_view BadResponse = R"json({
    "error": {
        "code": 3,
        "data": {
            "error_string": "directory path is not absolute"
        },
        "message": "path is not absolute"
    },
    "id": 39693,
    "jsonrpc": "2.0"
})json";

TEST_F(RpcTest, relativeFreeSpaceError)
{
    auto constexpr Input = BadRequest;
    auto constexpr Expected = BadResponse;
    auto const actual = makeRequest(session_, Input);
    EXPECT_EQ(Expected, actual);
}

constexpr std::string_view BadRequestLegacy = R"json({
    "arguments": {
        "path": "this/path/is/not/absolute"
    },
    "method": "free-space",
    "tag": 39693
})json";

constexpr std::string_view BadResponseLegacy = R"json({
    "arguments": {},
    "result": "directory path is not absolute",
    "tag": 39693
})json";

TEST_F(RpcTest, relativeFreeSpaceErrorLegacy)
{
    auto constexpr Input = BadRequestLegacy;
    auto constexpr Expected = BadResponseLegacy;
    auto const actual = makeRequest(session_, Input);
    EXPECT_EQ(Expected, actual);
}

#ifdef _WIN32
// JSON expects backslashes escaped, hence the double escaping here.
#define RPC_NON_EXISTENT_PATH "C:\\\\this\\\\path\\\\does\\\\not\\\\exist"
#else
#define RPC_NON_EXISTENT_PATH "/this/path/does/not/exist"
#endif

constexpr std::string_view WellFormedRequest = R"json({
    "id": 41414,
    "jsonrpc": "2.0",
    "method": "free_space",
    "params": {
        "path": ")json" RPC_NON_EXISTENT_PATH R"json("
    }
})json";

constexpr std::string_view WellFormedResponse = R"json({
    "id": 41414,
    "jsonrpc": "2.0",
    "result": {
        "path": ")json" RPC_NON_EXISTENT_PATH R"json(",
        "size_bytes": -1,
        "total_size": -1
    }
})json";

TEST_F(RpcTest, DISABLED_wellFormedFreeSpace)
{
    auto constexpr Input = WellFormedRequest;
    auto constexpr Expected = WellFormedResponse;
    auto const actual = makeRequest(session_, Input);
    EXPECT_EQ(Expected, actual);
}

constexpr std::string_view WellFormedLegacyRequest = R"json({
    "arguments": {
        "path": ")json" RPC_NON_EXISTENT_PATH R"json("
    },
    "method": "free-space",
    "tag": 41414
})json";

constexpr std::string_view WellFormedLegacyResponse = R"json({
    "arguments": {
        "path": ")json" RPC_NON_EXISTENT_PATH R"json(",
        "size-bytes": -1,
        "total_size": -1
    },
    "result": "success",
    "tag": 41414
})json";

#undef RPC_NON_EXISTENT_PATH

TEST_F(RpcTest, DISABLED_wellFormedLegacyFreeSpace)
{
    auto constexpr Input = WellFormedLegacyRequest;
    auto constexpr Expected = WellFormedLegacyResponse;
    auto const actual = makeRequest(session_, Input);
    EXPECT_EQ(Expected, actual);
}
} // namespace free_space_test

} // namespace tr::test
