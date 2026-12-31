// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <libtransmission/constants.h>
#include <libtransmission/macros.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>

#include "remote.h"

using namespace tr::Values;
using namespace tr::remote;

namespace
{
[[nodiscard]] bool parse_port_string(std::string_view sv, uint16_t& port)
{
    auto remainder = std::string_view{};
    auto parsed = tr_num_parse<uint16_t>(sv, &remainder);
    auto ok = parsed && std::empty(remainder);
    if (ok) {
        port = *parsed;
    }

    return ok;
}

/* [host:port] or [host] or [port] or [http(s?)://host:port/transmission/] */
void get_host_and_port_and_rpc_url(
    int& argc,
    char** argv,
    std::string& host,
    uint16_t& port,
    std::string& rpcurl,
    RemoteConfig& config)
{
    if (*argv[1] == '-') {
        return;
    }

    auto const sv = std::string_view{ argv[1] };
    if (sv.starts_with("http://")) {
        // user passed in http rpc url
        rpcurl = fmt::format("{:s}/{:s}", sv.substr(7), TrHttpServerRpcRelativePath);
    } else if (sv.starts_with("https://")) {
        // user passed in https rpc url
        config.use_ssl = true;
        rpcurl = fmt::format("{:s}/{:s}", sv.substr(8), TrHttpServerRpcRelativePath);
    } else if (parse_port_string(sv, port)) {
        // it was just a port
    } else if (auto const first_colon = sv.find(':'); first_colon == std::string_view::npos) {
        // it was a non-ipv6 host with no port
        host = sv;
    } else if (auto const last_colon = sv.rfind(':'); first_colon == last_colon) {
        // if only one colon, it's probably "$host:$port"
        if (parse_port_string(sv.substr(last_colon + 1), port)) {
            host = sv.substr(0, last_colon);
        }
    } else {
        auto const is_unbracketed_ipv6 = !sv.starts_with('[') && last_colon != std::string_view::npos;
        host = is_unbracketed_ipv6 ? fmt::format("[{:s}]", sv) : sv;
    }

    argc -= 1;

    for (int i = 1; i < argc; ++i) {
        argv[i] = argv[i + 1];
    }
}
} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int tr_main(int argc, char** argv)
{
    tr_lib_init();

    tr_locale_set_global("");

    // keep the output ASCII
    Config::ratio = { .none = "None", .infinity = "Inf" };

    auto config = RemoteConfig{};
    auto port = uint16_t{ TrDefaultRpcPort };
    auto host = std::string{ "localhost" };
    auto rpcurl = std::string{};

    if (argc < 2) {
        show_usage();
        return EXIT_FAILURE;
    }

    get_host_and_port_and_rpc_url(argc, argv, host, port, rpcurl, config);

    if (std::empty(rpcurl)) {
        rpcurl = fmt::format("{:s}:{:d}{:s}{:s}", host, port, TrDefaultHttpServerBasePath, TrHttpServerRpcRelativePath);
    }

    return process_args(rpcurl.c_str(), argc, argv, config);
}
