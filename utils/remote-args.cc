// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <libtransmission/env.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/tr-assert.h>
#include <libtransmission/tr-getopt.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>
#include <libtransmission/version.h>

#include "remote.h"

using namespace std::literals;

using namespace tr::Values;

namespace tr::remote
{
namespace
{
enum : uint8_t {
    MODE_META_COMMAND = 0,
    MODE_TORRENT_ACTION = 1 << 0,
    MODE_TORRENT_ADD = 1 << 1,
    MODE_TORRENT_GET = 1 << 2,
    MODE_TORRENT_REMOVE = 1 << 3,
    MODE_TORRENT_SET = 1 << 4,
    MODE_TORRENT_START_STOP = 1 << 5,
    MODE_SESSION_SET = 1 << 6
};

[[nodiscard]] std::optional<uint8_t> get_opt_mode(int val)
{
    switch (val) {
    case TR_OPT_ERR:
    case TR_OPT_UNK:
    case 'a': /* add torrent */
    case 'b': /* debug */
    case 'n': /* auth */
    case 968: /* Unix domain socket */
    case 'j': /* JSON */
    case 810: /* authenv */
    case 'N': /* netrc */
    case 820: /* UseSSL */
    case 't': /* set current torrent */
    case 'V': /* show version number */
    case 944: /* print selected torrents' ids */
        return MODE_META_COMMAND;

    case 'c': /* incomplete-dir */
    case 'C': /* no-incomplete-dir */
    case 'e': /* cache */
    case 'm': /* portmap */
    case 'M': /* no-portmap */
    case 'o': /* dht */
    case 'O': /* no-dht */
    case 'p': /* incoming peer port */
    case 'P': /* random incoming peer port */
    case 'x': /* pex */
    case 'X': /* no-pex */
    case 'y': /* lpd */
    case 'Y': /* no-lpd */
    case 800: /* torrent-done-script */
    case 801: /* no-torrent-done-script */
    case 802: /* torrent-done-seeding-script */
    case 803: /* no-torrent-done-seeding-script */
    case 830: /* preferred-transports */
    case 831: /* utp */
    case 832: /* no-utp */
    case 970: /* alt-speed */
    case 971: /* no-alt-speed */
    case 972: /* alt-speed-downlimit */
    case 973: /* alt-speed-uplimit */
    case 974: /* alt-speed-scheduler */
    case 975: /* no-alt-speed-scheduler */
    case 976: /* alt-speed-time-begin */
    case 977: /* alt-speed-time-end */
    case 978: /* alt-speed-days */
    case 910: /* encryption-required */
    case 911: /* encryption-preferred */
    case 912: /* encryption-tolerated */
    case 953: /* global-seedratio */
    case 954: /* no-global-seedratio */
    case 958: /* global-idle-seeding-limit */
    case 959: /* no-global-idle-seeding-limit */
    case 990: /* start-paused */
    case 991: /* no-start-paused */
    case 992: /* trash-torrent */
    case 993: /* no-trash-torrent */
        return MODE_SESSION_SET;

    case 712: /* tracker-remove */
    case 950: /* seedratio */
    case 951: /* seedratio-default */
    case 952: /* no-seedratio */
    case 955: /* idle-seeding-limit */
    case 956: /* default-idle-seeding-limit */
    case 957: /* no-idle-seeding-limit*/
    case 984: /* honor-session */
    case 985: /* no-honor-session */
        return MODE_TORRENT_SET;

    case 'g': /* get */
    case 'G': /* no-get */
    case 'L': /* labels */
    case 700: /* torrent priority-high */
    case 701: /* torrent priority-normal */
    case 702: /* torrent priority-low */
    case 710: /* tracker-add */
    case 900: /* file priority-high */
    case 901: /* file priority-normal */
    case 902: /* file priority-low */
    case 730: /* set bandwidth group */
    case 731: /* reset bandwidth group */
        return MODE_TORRENT_SET | MODE_TORRENT_ADD;

    case 'i': /* info */
    case 'l': /* list all torrents */
    case 940: /* info-files */
    case 941: /* info-peer */
    case 942: /* info-pieces */
    case 943: /* info-tracker */
    case 'F': /* filter torrents */
        return MODE_TORRENT_GET;

    case 'd': /* download speed limit */
    case 'D': /* no download speed limit */
    case 'u': /* upload speed limit */
    case 'U': /* no upload speed limit */
    case 930: /* peers */
        return MODE_SESSION_SET | MODE_TORRENT_SET;

    case 994: /* sequential-download */
    case 995: /* no-sequential-download */
        return MODE_SESSION_SET | MODE_TORRENT_SET | MODE_TORRENT_ADD;

    case 'r': /* remove */
    case 840: /* remove and delete */
        return MODE_TORRENT_REMOVE;

    case 's': /* start */
    case 'S': /* stop */
        return MODE_TORRENT_START_STOP;

    case 'v': /* verify */
    case 600: /* reannounce */
        return MODE_TORRENT_ACTION;

    case 'w': /* download-dir */
    case 850: /* session-close */
    case 732: /* List groups */
    case 920: /* session-info */
    case 921: /* session-stats */
    case 960: /* move */
    case 961: /* find */
    case 962: /* port-test */
    case 963: /* blocklist-update */
    case 964: /* rename */
    case 965: /* path */
        return {};

    default:
        fmt::print(stderr, "unrecognized argument {:d}\n", val);
        TR_ASSERT_MSG(false, "unrecognized argument");
        return {};
    }
}

auto constexpr FilesKeys = std::to_array<tr_quark>({
    TR_KEY_files,
    TR_KEY_name,
    TR_KEY_priorities,
    TR_KEY_wanted,
});

auto constexpr DetailsKeys = std::to_array<tr_quark>({
    TR_KEY_activity_date,
    TR_KEY_added_date,
    TR_KEY_bandwidth_priority,
    TR_KEY_checked_bytes,
    TR_KEY_comment,
    TR_KEY_corrupt_ever,
    TR_KEY_creator,
    TR_KEY_date_created,
    TR_KEY_desired_available,
    TR_KEY_done_date,
    TR_KEY_download_dir,
    TR_KEY_downloaded_ever,
    TR_KEY_download_limit,
    TR_KEY_download_limited,
    TR_KEY_error,
    TR_KEY_error_string,
    TR_KEY_eta,
    TR_KEY_group,
    TR_KEY_hash_string,
    TR_KEY_have_unchecked,
    TR_KEY_have_valid,
    TR_KEY_honors_session_limits,
    TR_KEY_id,
    TR_KEY_is_finished,
    TR_KEY_is_private,
    TR_KEY_labels,
    TR_KEY_left_until_done,
    TR_KEY_magnet_link,
    TR_KEY_name,
    TR_KEY_peers_connected,
    TR_KEY_peers_getting_from_us,
    TR_KEY_peers_sending_to_us,
    TR_KEY_peer_limit,
    TR_KEY_piece_count,
    TR_KEY_piece_size,
    TR_KEY_rate_download,
    TR_KEY_rate_upload,
    TR_KEY_recheck_progress,
    TR_KEY_seconds_downloading,
    TR_KEY_seconds_seeding,
    TR_KEY_seed_idle_mode,
    TR_KEY_seed_idle_limit,
    TR_KEY_seed_ratio_mode,
    TR_KEY_seed_ratio_limit,
    TR_KEY_sequential_download,
    TR_KEY_sequential_download_from_piece,
    TR_KEY_size_when_done,
    TR_KEY_source,
    TR_KEY_start_date,
    TR_KEY_status,
    TR_KEY_total_size,
    TR_KEY_uploaded_ever,
    TR_KEY_upload_limit,
    TR_KEY_upload_limited,
    TR_KEY_upload_ratio,
    TR_KEY_webseeds,
    TR_KEY_webseeds_sending_to_us,
});

auto constexpr ListKeys = std::to_array<tr_quark>({
    TR_KEY_added_date,
    TR_KEY_error,
    TR_KEY_error_string,
    TR_KEY_eta,
    TR_KEY_id,
    TR_KEY_is_finished,
    TR_KEY_left_until_done,
    TR_KEY_name,
    TR_KEY_peers_getting_from_us,
    TR_KEY_peers_sending_to_us,
    TR_KEY_rate_download,
    TR_KEY_rate_upload,
    TR_KEY_size_when_done,
    TR_KEY_status,
    TR_KEY_upload_ratio,
});
} // namespace

[[nodiscard]] int process_args(char const* rpcurl, int argc, char const* const* argv, RemoteConfig& config)
{
    int status = EXIT_SUCCESS;
    char const* optarg = nullptr;
    auto sset = tr_variant{};
    auto tset = tr_variant{};
    auto tadd = tr_variant{};
    auto rename_from = std::string{};

    for (;;) {
        int const c = get_opt(argc, argv, &optarg);
        if (c == TR_OPT_DONE) {
            break;
        }

        auto const optarg_sv = std::string_view{ optarg != nullptr ? optarg : "" };
        if (auto const step_mode = get_opt_mode(c); step_mode == MODE_META_COMMAND) /* meta commands */
        {
            switch (c) {
            case 'a': /* add torrent */
                if (sset.has_value()) {
                    status |= flush(rpcurl, &sset, config);
                }

                if (tadd.has_value()) {
                    status |= flush(rpcurl, &tadd, config);
                }

                if (auto* tset_map = tset.get_if<tr_variant::Map>(); tset_map != nullptr) {
                    auto* const params = tset_map->find_if<tr_variant::Map>(TR_KEY_params);
                    TR_ASSERT(params != nullptr);
                    if (params != nullptr) {
                        add_id_arg(*params, config);
                        status |= flush(rpcurl, &tset, config);
                    }
                }

                ensure_tadd(tadd);
                break;

            case 'b': /* debug */
                config.debug = true;
                break;

            case 'j': /* return output as JSON */
                config.json = true;
                break;

            case 968: /* Unix domain socket */
                config.unix_socket_path = optarg_sv;
                break;

            case 'n': /* auth */
                config.auth = optarg_sv;
                break;

            case 810: /* authenv */
                if (auto const authstr = tr_env_get_string("TR_AUTH"); !std::empty(authstr)) {
                    config.auth = authstr;
                } else {
                    fmt::print(stderr, "The TR_AUTH environment variable is not set\n");
                    exit(0);
                }

                break;

            case 'N':
                config.netrc = optarg_sv;
                break;

            case 820:
                config.use_ssl = true;
                break;

            case 't': /* set current torrent */
                if (tadd.has_value()) {
                    status |= flush(rpcurl, &tadd, config);
                }

                if (auto* tset_map = tset.get_if<tr_variant::Map>(); tset_map != nullptr) {
                    auto* const params = tset_map->find_if<tr_variant::Map>(TR_KEY_params);
                    TR_ASSERT(params != nullptr);
                    if (params != nullptr) {
                        add_id_arg(*params, config);
                        status |= flush(rpcurl, &tset, config);
                    }
                }

                config.torrent_ids = optarg_sv;
                break;

            case 'V': /* show version number */
                fmt::print(stderr, "{:s} {:s}\n", MyName, LONG_VERSION_STRING);
                exit(0);

            case 944:
                fmt::print("{:s}\n", std::empty(config.torrent_ids) ? "all" : config.torrent_ids.c_str());
                break;

            case TR_OPT_ERR:
                fmt::print(stderr, "invalid option\n");
                show_usage();
                status |= EXIT_FAILURE;
                break;

            case TR_OPT_UNK:
                if (auto* tadd_map = tadd.get_if<tr_variant::Map>(); tadd_map != nullptr) {
                    auto* const params = tadd_map->find_if<tr_variant::Map>(TR_KEY_params);
                    TR_ASSERT(params != nullptr);
                    if (params != nullptr) {
                        if (auto const metainfo = get_encoded_metainfo(optarg); !std::empty(metainfo)) {
                            params->try_emplace(TR_KEY_metainfo, metainfo);
                        } else {
                            params->try_emplace(TR_KEY_filename, optarg_sv);
                        }
                    }
                } else {
                    fmt::print(stderr, "Unknown option: {:s}\n", optarg_sv);
                    status |= EXIT_FAILURE;
                }

                break;

            default:
                break;
            }
        } else if (step_mode == MODE_TORRENT_GET) {
            if (auto* tset_map = tset.get_if<tr_variant::Map>(); tset_map != nullptr) {
                auto* const params = tset_map->find_if<tr_variant::Map>(TR_KEY_params);
                TR_ASSERT(params != nullptr);
                if (params != nullptr) {
                    add_id_arg(*params, config);
                    status |= flush(rpcurl, &tset, config);
                }
            }

            auto map = tr_variant::Map{ 3U };
            map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
            map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_get));

            auto params = tr_variant::Map{ 1U };
            auto fields = tr_variant::Vector{};

            switch (c) {
            case 'F':
                config.filter = optarg_sv;
                map.insert_or_assign(TR_KEY_id, ID_FILTER);

                for (auto const& key : DetailsKeys) {
                    fields.emplace_back(tr_variant::unmanaged_string(key));
                }

                add_id_arg(params, config, "all");
                break;
            case 'i':
                map.insert_or_assign(TR_KEY_id, ID_DETAILS);

                for (auto const& key : DetailsKeys) {
                    fields.emplace_back(tr_variant::unmanaged_string(key));
                }

                add_id_arg(params, config);
                break;

            case 'l':
                map.insert_or_assign(TR_KEY_id, ID_LIST);

                for (auto const& key : ListKeys) {
                    fields.emplace_back(tr_variant::unmanaged_string(key));
                }

                add_id_arg(params, config, "all");
                break;

            case 940:
                map.insert_or_assign(TR_KEY_id, ID_FILES);

                for (auto const& key : FilesKeys) {
                    fields.emplace_back(tr_variant::unmanaged_string(key));
                }

                add_id_arg(params, config);
                break;

            case 941:
                map.insert_or_assign(TR_KEY_id, ID_PEERS);
                fields.emplace_back(tr_variant::unmanaged_string(TR_KEY_peers));
                fields.emplace_back(tr_variant::unmanaged_string(TR_KEY_total_size));
                add_id_arg(params, config);
                break;

            case 942:
                map.insert_or_assign(TR_KEY_id, ID_PIECES);
                fields.emplace_back(tr_variant::unmanaged_string(TR_KEY_pieces));
                fields.emplace_back(tr_variant::unmanaged_string(TR_KEY_piece_count));
                add_id_arg(params, config);
                break;

            case 943:
                map.insert_or_assign(TR_KEY_id, ID_TRACKERS);
                fields.emplace_back(tr_variant::unmanaged_string(TR_KEY_tracker_stats));
                add_id_arg(params, config);
                break;

            default:
                TR_ASSERT_MSG(false, "unhandled value");
                break;
            }

            params.insert_or_assign(TR_KEY_fields, std::move(fields));
            map.insert_or_assign(TR_KEY_params, std::move(params));
            auto top = tr_variant{ std::move(map) };
            status |= flush(rpcurl, &top, config);
        } else if (step_mode == MODE_SESSION_SET) {
            auto& args = ensure_sset(sset);

            status |= set_session_arg(args, c, optarg_sv);
        } else if (step_mode == (MODE_SESSION_SET | MODE_TORRENT_SET)) {
            tr_variant::Map* targs = nullptr;
            tr_variant::Map* sargs = nullptr;

            if (!std::empty(config.torrent_ids)) {
                targs = &ensure_tset(tset);
            } else {
                sargs = &ensure_sset(sset);
            }

            status |= set_session_or_torrent_arg(targs, sargs, c, optarg_sv);
        } else if (step_mode == MODE_TORRENT_SET) {
            tr_variant::Map& args = ensure_tset(tset);

            status |= set_torrent_arg(args, c, optarg_sv);
        } else if (step_mode == (MODE_TORRENT_SET | MODE_TORRENT_ADD)) {
            tr_variant::Map& args = tadd.has_value() ? ensure_tadd(tadd) : ensure_tset(tset);

            set_torrent_or_add_arg(args, c, optarg_sv);
        } else if (step_mode == (MODE_SESSION_SET | MODE_TORRENT_SET | MODE_TORRENT_ADD)) {
            tr_variant::Map& args = [&] -> tr_variant::Map& {
                if (tadd.has_value()) {
                    return ensure_tadd(tadd);
                }
                if (!std::empty(config.torrent_ids)) {
                    return ensure_tset(tset);
                }
                return ensure_sset(sset);
            }();

            switch (c) {
            case 994:
                args.insert_or_assign(TR_KEY_sequential_download, true);
                if (optarg != nullptr) {
                    args.insert_or_assign(TR_KEY_sequential_download_from_piece, numarg(optarg_sv));
                }
                break;

            case 995:
                args.insert_or_assign(TR_KEY_sequential_download, false);
                break;

            default:
                TR_ASSERT_MSG(false, "unhandled value");
                break;
            }
        } else if (step_mode == MODE_TORRENT_REMOVE) {
            auto params = tr_variant::Map{ 2U };
            params.try_emplace(TR_KEY_delete_local_data, c == 840);
            add_id_arg(params, config);

            auto map = tr_variant::Map{ 3U };
            map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
            map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_remove));
            map.try_emplace(TR_KEY_params, std::move(params));

            auto top = tr_variant{ std::move(map) };
            status |= flush(rpcurl, &top, config);
        } else if (step_mode == MODE_TORRENT_START_STOP) {
            auto const is_stop = c == 'S';
            if (auto* tadd_map = tadd.get_if<tr_variant::Map>(); tadd_map != nullptr) {
                auto* const params = tadd_map->find_if<tr_variant::Map>(TR_KEY_params);
                TR_ASSERT(params != nullptr);
                if (params != nullptr) {
                    params->insert_or_assign(TR_KEY_paused, is_stop);
                }
            } else {
                auto params = tr_variant::Map{ 1U };
                add_id_arg(params, config);

                auto const key = is_stop ? TR_KEY_torrent_stop : TR_KEY_torrent_start;
                auto map = tr_variant::Map{ 3U };
                map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(key));
                map.try_emplace(TR_KEY_params, std::move(params));

                auto top = tr_variant{ std::move(map) };
                status |= flush(rpcurl, &top, config);
            }
        } else if (step_mode == MODE_TORRENT_ACTION) {
            static auto constexpr Method = [](int option) {
                switch (option) {
                case 'v':
                    return TR_KEY_torrent_verify;
                case 600:
                    return TR_KEY_torrent_reannounce;
                default:
                    TR_ASSERT_MSG(false, "unhandled value");
                    return TR_KEY_NONE;
                }
            };

            if (auto* tset_map = tset.get_if<tr_variant::Map>(); tset_map != nullptr) {
                auto* const params = tset_map->find_if<tr_variant::Map>(TR_KEY_params);
                TR_ASSERT(params != nullptr);
                if (params != nullptr) {
                    add_id_arg(*params, config);
                    status |= flush(rpcurl, &tset, config);
                }
            }

            auto params = tr_variant::Map{ 1U };
            add_id_arg(params, config);

            auto const key = Method(c);
            auto map = tr_variant::Map{ 3U };
            map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
            map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(key));
            map.try_emplace(TR_KEY_params, std::move(params));

            auto top = tr_variant{ std::move(map) };
            status |= flush(rpcurl, &top, config);
        } else {
            switch (c) {
            case 920: // session-info
                {
                    auto map = tr_variant::Map{ 3U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_get));
                    map.try_emplace(TR_KEY_id, ID_SESSION);

                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 'w':
                {
                    auto& args = tadd.has_value() ? ensure_tadd(tadd) : ensure_sset(sset);
                    args.insert_or_assign(TR_KEY_download_dir, optarg_sv);
                }
                break;

            case 850:
                {
                    auto map = tr_variant::Map{ 2U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_close));
                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 963:
                {
                    auto map = tr_variant::Map{ 3U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_blocklist_update));
                    map.try_emplace(TR_KEY_id, ID_BLOCKLIST);
                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 921:
                {
                    auto map = tr_variant::Map{ 3U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_stats));
                    map.try_emplace(TR_KEY_id, ID_STATS);
                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 962:
                {
                    auto map = tr_variant::Map{ 3U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_port_test));
                    map.try_emplace(TR_KEY_id, ID_PORTTEST);
                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 960:
                {
                    auto params = tr_variant::Map{ 3U };
                    params.try_emplace(TR_KEY_location, optarg_sv);
                    params.try_emplace(TR_KEY_move, true);
                    add_id_arg(params, config);

                    auto map = tr_variant::Map{ 4U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_set_location));
                    map.try_emplace(TR_KEY_params, std::move(params));
                    map.try_emplace(TR_KEY_id, ID_NOOP);

                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 961: /* set location */
                // TODO (5.0.0):
                // 1. Remove tadd.has_value() branch
                // 2. Group with --move under MODE_TORRENT_SET_LOCATION
                if (auto* tadd_map = tadd.get_if<tr_variant::Map>(); tadd_map != nullptr) {
                    auto* const params = tadd_map->find_if<tr_variant::Map>(TR_KEY_params);
                    TR_ASSERT(params != nullptr);
                    if (params != nullptr) {
                        params->try_emplace(TR_KEY_download_dir, optarg_sv);
                    }
                } else {
                    auto params = tr_variant::Map{ 3U };
                    params.try_emplace(TR_KEY_location, optarg_sv);
                    params.try_emplace(TR_KEY_move, false);
                    add_id_arg(params, config);

                    auto map = tr_variant::Map{ 4U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_set_location));
                    map.try_emplace(TR_KEY_params, std::move(params));
                    map.try_emplace(TR_KEY_id, ID_NOOP);

                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            case 964:
                {
                    auto args = tr_variant::Map{ 3U };
                    args.try_emplace(TR_KEY_path, rename_from);
                    args.try_emplace(TR_KEY_name, optarg_sv);
                    add_id_arg(args, config);

                    auto map = tr_variant::Map{ 4U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_rename_path));
                    map.try_emplace(TR_KEY_params, std::move(args));
                    map.try_emplace(TR_KEY_id, ID_NOOP);

                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                    rename_from.clear();
                }
                break;

            case 965:
                rename_from = optarg_sv;
                break;

            case 732:
                {
                    auto map = tr_variant::Map{ 3U };
                    map.try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
                    map.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_group_get));
                    map.try_emplace(TR_KEY_id, ID_GROUPS);

                    auto top = tr_variant{ std::move(map) };
                    status |= flush(rpcurl, &top, config);
                }
                break;

            default:
                fmt::print(stderr, "got opt [{:d}]\n", c);
                show_usage();
                break;
            }
        }
    }

    if (tadd.has_value()) {
        status |= flush(rpcurl, &tadd, config);
    }

    if (auto* tset_map = tset.get_if<tr_variant::Map>(); tset_map != nullptr) {
        auto* const params = tset_map->find_if<tr_variant::Map>(TR_KEY_params);
        TR_ASSERT(params != nullptr);
        if (params != nullptr) {
            add_id_arg(*params, config);
            status |= flush(rpcurl, &tset, config);
        }
    }

    if (sset.has_value()) {
        status |= flush(rpcurl, &sset, config);
    }

    return status;
}
} // namespace tr::remote
