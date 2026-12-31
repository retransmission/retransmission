// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // int64_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <libtransmission/api-compat.h>
#include <libtransmission/quark.h>
#include <libtransmission/values.h>
#include <libtransmission/variant.h>
#include <libtransmission/version.h>
#include <libtransmission/web.h>

#define SPEED_K_STR "kB/s"
#define MEM_M_STR "MiB"
#define MY_NAME TR_PROJ_APPNAME "-remote"

namespace tr::remote
{
inline constexpr auto const* MyName = MY_NAME;

class RemoteWebMediator final : public tr_web::Mediator
{
public:
    [[nodiscard]] std::optional<std::string_view> userAgent() const override
    {
        return TR_USER_AGENT;
    }
};

struct RemoteConfig {
    std::string auth;
    std::string filter;
    std::string netrc;
    std::string session_id;
    std::string torrent_ids;
    std::string unix_socket_path;

    bool debug = false;
    bool json = false;
    bool use_ssl = false;

    tr::api_compat::Style network_style = tr::api_compat::Style::Tr4;

    // Shared HTTP client, created lazily on the first request. web_mediator is
    // declared before web so that web (which references it) is destroyed first.
    RemoteWebMediator web_mediator;
    std::unique_ptr<tr_web> web;
};

enum : uint8_t {
    ID_NOOP,
    ID_SESSION,
    ID_STATS,
    ID_DETAILS,
    ID_FILES,
    ID_FILTER,
    ID_GROUPS,
    ID_LIST,
    ID_PEERS,
    ID_PIECES,
    ID_PORTTEST,
    ID_TORRENT_ADD,
    ID_TRACKERS,
    ID_BLOCKLIST,
};

// remote-options.cc
void show_usage();
[[nodiscard]] int get_opt(int argc, char const* const* argv, char const** optarg);

// remote-args.cc
[[nodiscard]] int process_args(char const* rpcurl, int argc, char const* const* argv, RemoteConfig& config);

// remote-rpc.cc
int flush(char const* rpcurl, tr_variant* var, RemoteConfig& config);

// remote-set.cc
[[nodiscard]] int set_session_arg(tr_variant::Map& args, int c, std::string_view optarg_sv);
[[nodiscard]] int set_session_or_torrent_arg(tr_variant::Map* targs, tr_variant::Map* sargs, int c, std::string_view optarg_sv);
[[nodiscard]] int set_torrent_arg(tr_variant::Map& args, int c, std::string_view optarg_sv);
void set_torrent_or_add_arg(tr_variant::Map& args, int c, std::string_view optarg_sv);
[[nodiscard]] int64_t numarg(std::string_view arg);
[[nodiscard]] std::string get_encoded_metainfo(std::string_view filename);
void add_id_arg(tr_variant::Map& params, std::string_view id_str, std::string_view fallback = "");
void add_id_arg(tr_variant::Map& args, RemoteConfig const& config, std::string_view fallback = "");
[[nodiscard]] tr_variant::Map& ensure_sset(tr_variant& sset);
[[nodiscard]] tr_variant::Map& ensure_tset(tr_variant& tset);
tr_variant::Map& ensure_tadd(tr_variant& tadd);

// remote-print-torrent.cc
[[nodiscard]] std::string eta_to_string(int64_t eta);
[[nodiscard]] std::string strlsize(uint64_t bytes);
[[nodiscard]] std::string tr_strltime(int64_t seconds);
[[nodiscard]] std::optional<tr::Values::Percent> get_recheck_progress(tr_variant::Map const& t);
[[nodiscard]] std::string get_status_string(tr_variant::Map const& t);
void print_file_list(tr_variant::Map const& result);
void print_peers(tr_variant::Map const& result);
void print_pieces(tr_variant::Map const& result);
void print_torrent_list(tr_variant::Map const& result);
void print_trackers(tr_variant::Map const& result);

// remote-print.cc
void print_blocklist_size(tr_variant::Map const& result);
void print_details(tr_variant::Map const& result);
void print_groups(tr_variant::Map const& result);
void print_port_test(tr_variant::Map const& result);
void print_session(tr_variant::Map const& result);
void print_session_stats(tr_variant::Map const& result);
} // namespace tr::remote
