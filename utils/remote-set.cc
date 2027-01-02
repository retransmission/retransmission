// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <libtransmission/crypto-utils.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/tr-assert.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>
#include <libtransmission/variant.h>

#include "remote.h"

using namespace std::literals;

using namespace tr::Values;

namespace tr::remote
{
namespace
{
namespace tr_num_parse_range_detail
{

struct number_range {
    int low;
    int high;
};

/**
 * This should be a single number (ex. "6") or a range (ex. "6-9").
 * Anything else is an error and will return failure.
 */
[[nodiscard]] bool parse_number_section(std::string_view str, number_range& range)
{
    auto constexpr Delimiter = "-"sv;

    auto const first = tr_num_parse<int>(str, &str);
    if (!first) {
        return false;
    }

    range.low = range.high = *first;
    if (std::empty(str)) {
        return true;
    }

    if (!str.starts_with(Delimiter)) {
        return false;
    }

    str.remove_prefix(std::size(Delimiter));
    auto const second = tr_num_parse<int>(str);
    if (!second) {
        return false;
    }

    range.high = *second;
    return true;
}

} // namespace tr_num_parse_range_detail

// Returns a vector of ints for an string like like "1-4" or "1-4,6,9,14-51",
// For example, "5-8" returns { 5, 6, 7, 8 }.
[[nodiscard]] std::vector<int> tr_num_parse_range(std::string_view str)
{
    using namespace tr_num_parse_range_detail;

    auto values = std::vector<int>{};
    auto token = std::string_view{};
    auto range = number_range{};
    while (tr_strv_sep(&str, &token, ',') && parse_number_section(token, range)) {
        for (auto i = range.low; i <= range.high; ++i) {
            values.emplace_back(i);
        }
    }

    std::ranges::sort(values);
    auto const [erase_first, erase_last] = std::ranges::unique(values);
    values.erase(erase_first, erase_last);
    return values;
}

/**
 * - values that are all-digits are numbers
 * - values that are all-digits or commas are number lists
 * - anything else is a string
 */
[[nodiscard]] tr_variant rpc_parse_list_str(std::string_view str)
{
    auto const values = tr_num_parse_range(str);
    auto const n_values = std::size(values);

    if (n_values == 0) {
        return { str };
    }

    if (n_values == 1) {
        return { values[0] };
    }

    auto num_vec = tr_variant::Vector{};
    num_vec.resize(n_values);
    std::copy_n(std::cbegin(values), n_values, std::begin(num_vec));
    return { std::move(num_vec) };
}

void add_time(tr_variant::Map& args, tr_quark const key, std::string_view arg)
{
    if (std::size(arg) == 4) {
        auto const hour = tr_num_parse<int>(arg.substr(0, 2)).value_or(-1);
        auto const min = tr_num_parse<int>(arg.substr(2, 2)).value_or(-1);

        if (0 <= hour && hour < 24 && 0 <= min && min < 60) {
            args.insert_or_assign(key, min + (hour * 60));
            return;
        }
    }

    fmt::print(stderr, "Please specify the time of day in 'hhmm' format.\n");
}

void add_days(tr_variant::Map& args, tr_quark const key, std::string_view arg)
{
    int days = 0;

    if (!std::empty(arg)) {
        for (int& day : tr_num_parse_range(arg)) {
            if (day < 0 || day > 7) {
                continue;
            }

            if (day == 7) {
                day = 0;
            }

            days |= 1 << day;
        }
    }

    if (days != 0) {
        args.insert_or_assign(key, days);
    } else {
        fmt::print(stderr, "Please specify the days of the week in '1-3,4,7' format.\n");
    }
}

void add_labels(tr_variant::Map& args, std::string_view comma_delimited_labels)
{
    auto* labels = args.find_if<tr_variant::Vector>(TR_KEY_labels);
    if (labels == nullptr) {
        labels = args.insert_or_assign(TR_KEY_labels, tr_variant::make_vector(10)).first.get_if<tr_variant::Vector>();
    }

    auto label = std::string_view{};
    while (tr_strv_sep(&comma_delimited_labels, &label, ',')) {
        labels->emplace_back(label);
    }
}

void set_group(tr_variant::Map& args, std::string_view group)
{
    args.insert_or_assign(TR_KEY_group, tr_variant::unmanaged_string(group));
}

void set_preferred_transports(tr_variant::Map& args, std::string_view comma_delimited_protocols)
{
    auto* preferred_protocols = args.find_if<tr_variant::Vector>(TR_KEY_preferred_transports);
    if (preferred_protocols == nullptr) {
        preferred_protocols = args.insert_or_assign(TR_KEY_preferred_transports, tr_variant::make_vector(10))
                                  .first.get_if<tr_variant::Vector>();
    }

    auto protocol = std::string_view{};
    while (tr_strv_sep(&comma_delimited_protocols, &protocol, ',')) {
        preferred_protocols->emplace_back(protocol);
    }
}

[[nodiscard]] auto make_files_list(std::string_view str_in)
{
    if (std::empty(str_in)) {
        fmt::print(stderr, "No files specified!\n");
        str_in = "-1"sv; // no file will have this index, so should be a no-op
    }

    auto files = tr_variant::Vector{};

    if (str_in != "all"sv) {
        files.reserve(100U);
        for (auto const& idx : tr_num_parse_range(str_in)) {
            files.emplace_back(idx);
        }
    }

    return files;
}
} // namespace

int set_session_arg(tr_variant::Map& args, int c, std::string_view optarg_sv)
{
    int status = EXIT_SUCCESS;

    switch (c) {
    case 800:
        args.insert_or_assign(TR_KEY_script_torrent_done_filename, optarg_sv);
        args.insert_or_assign(TR_KEY_script_torrent_done_enabled, true);
        break;

    case 801:
        args.insert_or_assign(TR_KEY_script_torrent_done_enabled, false);
        break;

    case 802:
        args.insert_or_assign(TR_KEY_script_torrent_done_seeding_filename, optarg_sv);
        args.insert_or_assign(TR_KEY_script_torrent_done_seeding_enabled, true);
        break;

    case 803:
        args.insert_or_assign(TR_KEY_script_torrent_done_seeding_enabled, false);
        break;

    case 970:
        args.insert_or_assign(TR_KEY_alt_speed_enabled, true);
        break;

    case 971:
        args.insert_or_assign(TR_KEY_alt_speed_enabled, false);
        break;

    case 972:
        args.insert_or_assign(TR_KEY_alt_speed_down, numarg(optarg_sv));
        break;

    case 973:
        args.insert_or_assign(TR_KEY_alt_speed_up, numarg(optarg_sv));
        break;

    case 974:
        args.insert_or_assign(TR_KEY_alt_speed_time_enabled, true);
        break;

    case 975:
        args.insert_or_assign(TR_KEY_alt_speed_time_enabled, false);
        break;

    case 976:
        add_time(args, TR_KEY_alt_speed_time_begin, optarg_sv);
        break;

    case 977:
        add_time(args, TR_KEY_alt_speed_time_end, optarg_sv);
        break;

    case 978:
        add_days(args, TR_KEY_alt_speed_time_day, optarg_sv);
        break;

    case 'c':
        args.insert_or_assign(TR_KEY_incomplete_dir, optarg_sv);
        args.insert_or_assign(TR_KEY_incomplete_dir_enabled, true);
        break;

    case 'C':
        args.insert_or_assign(TR_KEY_incomplete_dir_enabled, false);
        break;

    case 'e':
        if (auto val = tr_num_parse<int64_t>(optarg_sv)) {
            args.insert_or_assign(TR_KEY_cache_size_mib, *val);
        } else {
            fmt::print(stderr, "Argument to '-e'/'--cache' should be an integer");
            status |= EXIT_FAILURE;
        }
        break;

    case 910:
        args.insert_or_assign(TR_KEY_encryption, tr_variant::unmanaged_string("required"sv));
        break;

    case 911:
        args.insert_or_assign(TR_KEY_encryption, tr_variant::unmanaged_string("preferred"sv));
        break;

    case 912:
        args.insert_or_assign(TR_KEY_encryption, tr_variant::unmanaged_string("tolerated"sv));
        break;

    case 'm':
        args.insert_or_assign(TR_KEY_port_forwarding_enabled, true);
        break;

    case 'M':
        args.insert_or_assign(TR_KEY_port_forwarding_enabled, false);
        break;

    case 'o':
        args.insert_or_assign(TR_KEY_dht_enabled, true);
        break;

    case 'O':
        args.insert_or_assign(TR_KEY_dht_enabled, false);
        break;

    case 830:
        set_preferred_transports(args, optarg_sv);
        break;

    case 831:
        args.insert_or_assign(TR_KEY_utp_enabled, true);
        break;

    case 832:
        args.insert_or_assign(TR_KEY_utp_enabled, false);
        break;

    case 'p':
        args.insert_or_assign(TR_KEY_peer_port, numarg(optarg_sv));
        break;

    case 'P':
        args.insert_or_assign(TR_KEY_peer_port_random_on_start, true);
        break;

    case 'x':
        args.insert_or_assign(TR_KEY_pex_enabled, true);
        break;

    case 'X':
        args.insert_or_assign(TR_KEY_pex_enabled, false);
        break;

    case 'y':
        args.insert_or_assign(TR_KEY_lpd_enabled, true);
        break;

    case 'Y':
        args.insert_or_assign(TR_KEY_lpd_enabled, false);
        break;

    case 953:
        if (auto const val = tr_num_parse<double>(optarg_sv)) {
            args.insert_or_assign(TR_KEY_seed_ratio_limit, *val);
            args.insert_or_assign(TR_KEY_seed_ratio_limited, true);
        } else {
            fmt::print(stderr, "Argument to '-gsr'/'--global-seedratio' should be a number");
            status |= EXIT_FAILURE;
        }
        break;

    case 954:
        args.insert_or_assign(TR_KEY_seed_ratio_limited, false);
        break;

    case 958:
        if (auto const val = tr_num_parse<int64_t>(optarg_sv)) {
            args.insert_or_assign(TR_KEY_idle_seeding_limit, *val);
            args.insert_or_assign(TR_KEY_idle_seeding_limit_enabled, true);
        } else {
            fmt::print(stderr, "Argument to '-gisl'/'--global-idle-seeding-limit' should be an integer");
            status |= EXIT_FAILURE;
        }
        break;

    case 959:
        args.insert_or_assign(TR_KEY_idle_seeding_limit_enabled, false);
        break;

    case 990:
        args.insert_or_assign(TR_KEY_start_added_torrents, false);
        break;

    case 991:
        args.insert_or_assign(TR_KEY_start_added_torrents, true);
        break;

    case 992:
        args.insert_or_assign(TR_KEY_trash_original_torrent_files, true);
        break;

    case 993:
        args.insert_or_assign(TR_KEY_trash_original_torrent_files, false);
        break;

    default:
        TR_ASSERT_MSG(false, "unhandled value");
        break;
    }

    return status;
}

int set_session_or_torrent_arg(tr_variant::Map* targs, tr_variant::Map* sargs, int c, std::string_view optarg_sv)
{
    int status = EXIT_SUCCESS;

    switch (c) {
    case 'd':
        if (targs != nullptr) {
            targs->insert_or_assign(TR_KEY_download_limit, numarg(optarg_sv));
            targs->insert_or_assign(TR_KEY_download_limited, true);
        } else {
            sargs->insert_or_assign(TR_KEY_speed_limit_down, numarg(optarg_sv));
            sargs->insert_or_assign(TR_KEY_speed_limit_down_enabled, true);
        }

        break;

    case 'D':
        if (targs != nullptr) {
            targs->insert_or_assign(TR_KEY_download_limited, false);
        } else {
            sargs->insert_or_assign(TR_KEY_speed_limit_down_enabled, false);
        }

        break;

    case 'u':
        if (targs != nullptr) {
            targs->insert_or_assign(TR_KEY_upload_limit, numarg(optarg_sv));
            targs->insert_or_assign(TR_KEY_upload_limited, true);
        } else {
            sargs->insert_or_assign(TR_KEY_speed_limit_up, numarg(optarg_sv));
            sargs->insert_or_assign(TR_KEY_speed_limit_up_enabled, true);
        }

        break;

    case 'U':
        if (targs != nullptr) {
            targs->insert_or_assign(TR_KEY_upload_limited, false);
        } else {
            sargs->insert_or_assign(TR_KEY_speed_limit_up_enabled, false);
        }

        break;

    case 930:
        if (auto const val = tr_num_parse<int64_t>(optarg_sv)) {
            if (targs != nullptr) {
                targs->insert_or_assign(TR_KEY_peer_limit, *val);
            } else {
                sargs->insert_or_assign(TR_KEY_peer_limit_global, *val);
            }
        } else {
            fmt::print(stderr, "Argument to '-pr'/'--peers' should be an integer");
            status |= EXIT_FAILURE;
        }
        break;

    default:
        TR_ASSERT_MSG(false, "unhandled value");
        break;
    }

    return status;
}

int set_torrent_arg(tr_variant::Map& args, int c, std::string_view optarg_sv)
{
    int status = EXIT_SUCCESS;

    switch (c) {
    case 712:
        if (auto const val = tr_num_parse<int64_t>(optarg_sv)) {
            auto* list = args.find_if<tr_variant::Vector>(TR_KEY_tracker_remove);
            if (list == nullptr) {
                list = args.insert_or_assign(TR_KEY_tracker_remove, tr_variant::make_vector(1))
                           .first.get_if<tr_variant::Vector>();
            }
            list->emplace_back(*val);
        } else {
            fmt::print(stderr, "Argument to '-tr'/'--tracker-remove' should be an integer");
            status |= EXIT_FAILURE;
        }
        break;

    case 950:
        if (auto const val = tr_num_parse<double>(optarg_sv)) {
            args.insert_or_assign(TR_KEY_seed_ratio_limit, *val);
            args.insert_or_assign(TR_KEY_seed_ratio_mode, TR_RATIOLIMIT_SINGLE);
        } else {
            fmt::print(stderr, "Argument to '-sr'/'--seedratio' should be a number");
            status |= EXIT_FAILURE;
        }
        break;

    case 951:
        args.insert_or_assign(TR_KEY_seed_ratio_mode, TR_RATIOLIMIT_GLOBAL);
        break;

    case 952:
        args.insert_or_assign(TR_KEY_seed_ratio_mode, TR_RATIOLIMIT_UNLIMITED);
        break;

    case 955:
        if (auto const val = tr_num_parse<int64_t>(optarg_sv)) {
            args.insert_or_assign(TR_KEY_seed_idle_limit, *val);
            args.insert_or_assign(TR_KEY_seed_idle_mode, TR_IDLELIMIT_SINGLE);
        } else {
            fmt::print(stderr, "Argument to '-isl'/'--idle-seeding-limit' should be an integer");
            status |= EXIT_FAILURE;
        }
        break;

    case 956:
        args.insert_or_assign(TR_KEY_seed_idle_mode, TR_IDLELIMIT_GLOBAL);
        break;

    case 957:
        args.insert_or_assign(TR_KEY_seed_idle_mode, TR_IDLELIMIT_UNLIMITED);
        break;

    case 984:
        args.insert_or_assign(TR_KEY_honors_session_limits, true);
        break;

    case 985:
        args.insert_or_assign(TR_KEY_honors_session_limits, false);
        break;

    default:
        TR_ASSERT_MSG(false, "unhandled value");
        break;
    }

    return status;
}

void set_torrent_or_add_arg(tr_variant::Map& args, int c, std::string_view optarg_sv)
{
    switch (c) {
    case 'g':
        args.insert_or_assign(TR_KEY_files_wanted, make_files_list(optarg_sv));
        break;

    case 'G':
        args.insert_or_assign(TR_KEY_files_unwanted, make_files_list(optarg_sv));
        break;

    case 'L':
        add_labels(args, optarg_sv);
        break;

    case 730:
        set_group(args, optarg_sv);
        break;

    case 731:
        set_group(args, ""sv);
        break;

    case 900:
        args.insert_or_assign(TR_KEY_priority_high, make_files_list(optarg_sv));
        break;

    case 901:
        args.insert_or_assign(TR_KEY_priority_normal, make_files_list(optarg_sv));
        break;

    case 902:
        args.insert_or_assign(TR_KEY_priority_low, make_files_list(optarg_sv));
        break;

    case 700:
        args.insert_or_assign(TR_KEY_bandwidth_priority, 1);
        break;

    case 701:
        args.insert_or_assign(TR_KEY_bandwidth_priority, 0);
        break;

    case 702:
        args.insert_or_assign(TR_KEY_bandwidth_priority, -1);
        break;

    case 710:
        {
            auto* list = args.find_if<tr_variant::Vector>(TR_KEY_tracker_add);
            if (list == nullptr) {
                list = args.insert_or_assign(TR_KEY_tracker_add, tr_variant::make_vector(1)).first.get_if<tr_variant::Vector>();
            }
            list->emplace_back(optarg_sv);
        }
        break;

    default:
        TR_ASSERT_MSG(false, "unhandled value");
        break;
    }
}

[[nodiscard]] int64_t numarg(std::string_view arg)
{
    auto remainder = std::string_view{};
    auto const num = tr_num_parse<int64_t>(arg, &remainder);
    if (!num || !std::empty(remainder)) {
        fmt::print(stderr, "Not a number: '{:s}'\n", arg);
        show_usage();
        exit(EXIT_FAILURE);
    }

    return *num;
}

[[nodiscard]] std::string get_encoded_metainfo(std::string_view const filename)
{
    if (auto contents = std::vector<char>{}; tr_file_read_optional(filename, contents)) {
        return tr_base64_encode({ std::data(contents), std::size(contents) });
    }

    return {};
}

void add_id_arg(tr_variant::Map& params, std::string_view id_str, std::string_view fallback)
{
    if (std::empty(id_str)) {
        id_str = fallback;
    }

    if (std::empty(id_str)) {
        fmt::print(stderr, "No torrent specified!  Please use the -t option first.\n");
        id_str = "-1"sv; // no torrent will have this ID, so will act as a no-op
    }

    static auto constexpr IdActive = "active"sv;
    static auto constexpr IdAll = "all"sv;

    if (IdActive == id_str) {
        params.insert_or_assign(TR_KEY_ids, tr_variant::unmanaged_string(TR_KEY_recently_active));
    } else if (IdAll != id_str) {
        auto const is_list = id_str.find_first_of(",-") != std::string_view::npos;
        auto const is_num = std::ranges::all_of(id_str, [](unsigned char ch) { return isdigit(ch) != 0; });

        if (is_num || is_list) {
            params.insert_or_assign(TR_KEY_ids, rpc_parse_list_str(id_str));
        } else {
            params.insert_or_assign(TR_KEY_ids, id_str); /* it's a torrent sha hash */
        }
    }
}

void add_id_arg(tr_variant::Map& args, RemoteConfig const& config, std::string_view fallback)
{
    add_id_arg(args, config.torrent_ids, fallback);
}

tr_variant::Map& ensure_sset(tr_variant& sset)
{
    auto* map = sset.get_if<tr_variant::Map>();
    if (map == nullptr) {
        sset = tr_variant::Map{ 4U };
        map = sset.get_if<tr_variant::Map>();
        map->try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
        map->try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_session_set));
        map->try_emplace(TR_KEY_id, ID_NOOP);
    }

    auto* params = map->find_if<tr_variant::Map>(TR_KEY_params);
    if (params == nullptr) {
        params = map->insert_or_assign(TR_KEY_params, tr_variant::Map{}).first.get_if<tr_variant::Map>();
    }
    return *params;
}

tr_variant::Map& ensure_tset(tr_variant& tset)
{
    auto* map = tset.get_if<tr_variant::Map>();
    if (map == nullptr) {
        tset = tr_variant::Map{ 4U };
        map = tset.get_if<tr_variant::Map>();
        map->try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
        map->try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_set));
        map->try_emplace(TR_KEY_id, ID_NOOP);
    }

    auto* params = map->find_if<tr_variant::Map>(TR_KEY_params);
    if (params == nullptr) {
        params = map->insert_or_assign(TR_KEY_params, tr_variant::Map{ 1 }).first.get_if<tr_variant::Map>();
    }
    return *params;
}

tr_variant::Map& ensure_tadd(tr_variant& tadd)
{
    auto* map = tadd.get_if<tr_variant::Map>();
    if (map == nullptr) {
        tadd = tr_variant::Map{ 4U };
        map = tadd.get_if<tr_variant::Map>();
        map->try_emplace(TR_KEY_jsonrpc, tr_variant::unmanaged_string(JsonRpc::Version));
        map->try_emplace(TR_KEY_method, tr_variant::unmanaged_string(TR_KEY_torrent_add));
        map->try_emplace(TR_KEY_id, ID_TORRENT_ADD);
    }

    auto* args = map->find_if<tr_variant::Map>(TR_KEY_params);
    if (args == nullptr) {
        args = map->insert_or_assign(TR_KEY_params, tr_variant::Map{}).first.get_if<tr_variant::Map>();
    }
    return *args;
}
} // namespace tr::remote
