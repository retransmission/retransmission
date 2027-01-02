// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <chrono>
#include <ctime>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include <libtransmission/quark.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>

#include "remote.h"

using namespace std::literals;

using namespace tr::Values;

namespace tr::remote
{
namespace
{
auto constexpr BandwidthPriorityNames = std::to_array<std::string_view>({
    "Low"sv,
    "Normal"sv,
    "High"sv,
    "Invalid"sv,
});

template<size_t N>
[[nodiscard]] std::string_view format_date(std::array<char, N>& buf, time_t now)
{
    auto begin = std::data(buf);
    auto end = fmt::format_to_n(begin, N, "{:%a %b %d %T %Y}", *std::localtime(&now)).out;
    return { begin, static_cast<size_t>(end - begin) };
}
} // namespace

void print_details(tr_variant::Map const& result)
{
    auto* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    for (auto const& t_var : *torrents) {
        auto* t = t_var.get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        std::array<char, 512> buf = {};

        fmt::print("NAME\n");

        if (auto const i = t->value_if<int64_t>(TR_KEY_id)) {
            fmt::print("  Id: {:d}\n", *i);
        }

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_name)) {
            fmt::print("  Name: {:s}\n", *sv);
        }

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_hash_string)) {
            fmt::print("  Hash: {:s}\n", *sv);
        }

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_magnet_link)) {
            fmt::print("  Magnet: {:s}\n", *sv);
        }

        if (auto* l = t->find_if<tr_variant::Vector>(TR_KEY_labels); l != nullptr) {
            fmt::print("  Labels: ");

            for (auto it = std::begin(*l), begin = std::begin(*l), end = std::end(*l); it != end; ++it) {
                if (auto sv = it->value_if<std::string_view>(); sv) {
                    fmt::print("{:s}{:s}", it != begin ? ", " : "", *sv);
                }
            }

            fmt::print("\n");
        }

        if (auto sv = t->value_if<std::string_view>(TR_KEY_group).value_or(""sv); !std::empty(sv)) {
            fmt::print("  Bandwidth group: {:s}\n", sv);
        }

        fmt::print("\n");

        fmt::print("TRANSFER\n");
        fmt::print("  State: {:s}\n", get_status_string(*t));

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_download_dir)) {
            fmt::print("  Location: {:s}\n", *sv);
        }

        if (auto const b = t->value_if<bool>(TR_KEY_sequential_download)) {
            fmt::print("  Sequential Download: {:s}\n", *b ? "Yes" : "No");
            if (auto i = t->value_if<int64_t>(TR_KEY_sequential_download_from_piece); i) {
                fmt::print("  Sequential Download from piece: {:d}\n", *i);
            }
        }

        if (auto const size_when_done = t->value_if<uint64_t>(TR_KEY_size_when_done),
            left_until_done = t->value_if<uint64_t>(TR_KEY_left_until_done),
            total_size = t->value_if<uint64_t>(TR_KEY_total_size);
            size_when_done && left_until_done && total_size) {
            // every size is 0 until the metadata arrives
            auto const percent = *total_size > 0U ? Percent{ *size_when_done - *left_until_done, *size_when_done } : Percent{};
            fmt::print("  Percent Done: {:s}%\n", percent.to_string());
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_eta)) {
            fmt::print("  ETA: {:s}\n", tr_strltime(*i));
        }

        if (auto const i = t->value_if<uint64_t>(TR_KEY_rate_download)) {
            fmt::print("  Download Speed: {:s}\n", Speed{ *i, Speed::Units::Byps }.to_string());
        }

        if (auto const i = t->value_if<uint64_t>(TR_KEY_rate_upload)) {
            fmt::print("  Upload Speed: {:s}\n", Speed{ *i, Speed::Units::Byps }.to_string());
        }

        if (auto const i = t->value_if<uint64_t>(TR_KEY_have_unchecked), j = t->value_if<uint64_t>(TR_KEY_have_valid); i && j) {
            fmt::print("  Have: {:s} ({:s} verified)\n", strlsize(*i + *j), strlsize(*j));
        }

        if (auto const oi = t->value_if<uint64_t>(TR_KEY_size_when_done)) {
            auto const i = *oi;
            if (i < 1U) {
                fmt::print("  Availability: None\n");
            } else if (
                auto j = t->value_if<uint64_t>(TR_KEY_desired_available), k = t->value_if<uint64_t>(TR_KEY_left_until_done);
                j && k) {
                fmt::print("  Availability: {:s}%\n", Percent{ *j + i - *k, i }.to_string());
            }

            if (auto j = t->value_if<uint64_t>(TR_KEY_total_size)) {
                fmt::print("  Total size: {:s} ({:s} wanted)\n", strlsize(*j), strlsize(i));
            }
        }

        if (auto const i = t->value_if<uint64_t>(TR_KEY_downloaded_ever)) {
            if (auto corrupt = t->value_if<uint64_t>(TR_KEY_corrupt_ever).value_or(0U); corrupt != 0U) {
                fmt::print("  Downloaded: {:s} (+{:s} discarded after failed checksum)\n", strlsize(*i), strlsize(corrupt));
            } else {
                fmt::print("  Downloaded: {:s}\n", strlsize(*i));
            }
        }

        if (auto const i = t->value_if<uint64_t>(TR_KEY_uploaded_ever)) {
            fmt::print("  Uploaded: {:s}\n", strlsize(*i));

            if (auto const j = t->value_if<uint64_t>(TR_KEY_size_when_done)) {
                fmt::print("  Ratio: {:s}\n", Ratio{ *i, *j }.to_string());
            }
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_error).value_or(0); i != 0) {
            if (auto const sv = t->value_if<std::string_view>(TR_KEY_error_string).value_or(""sv); !std::empty(sv)) {
                switch (static_cast<tr_stat::Error>(i)) {
                case tr_stat::Error::TrackerWarning:
                    fmt::print("  Tracker gave a warning: {:s}\n", sv);
                    break;

                case tr_stat::Error::TrackerError:
                    fmt::print("  Tracker gave an error: {:s}\n", sv);
                    break;

                case tr_stat::Error::LocalError:
                    fmt::print("  Error: {:s}\n", sv);
                    break;

                default:
                    break; /* no error */
                }
            }
        }

        if (auto i = t->value_if<int64_t>(TR_KEY_peers_connected),
            j = t->value_if<int64_t>(TR_KEY_peers_getting_from_us),
            k = t->value_if<int64_t>(TR_KEY_peers_sending_to_us);
            i && j && k) {
            fmt::print("  Peers: connected to {:d}, uploading to {:d}, downloading from {:d}\n", *i, *j, *k);
        }

        if (auto const* const l = t->find_if<tr_variant::Vector>(TR_KEY_webseeds); l != nullptr) {
            if (auto const n = std::size(*l); n > 0) {
                if (auto const i = t->value_if<int64_t>(TR_KEY_webseeds_sending_to_us)) {
                    fmt::print("  Web Seeds: downloading from {:d} of {:d} web seeds\n", *i, n);
                }
            }
        }

        fmt::print("\n");

        fmt::print("HISTORY\n");

        if (auto const i = t->value_if<int64_t>(TR_KEY_added_date).value_or(0); i != 0) {
            fmt::print("  Date added:       {:s}\n", format_date(buf, i));
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_done_date).value_or(0); i != 0) {
            fmt::print("  Date finished:    {:s}\n", format_date(buf, i));
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_start_date).value_or(0); i != 0) {
            fmt::print("  Date started:     {:s}\n", format_date(buf, i));
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_activity_date).value_or(0); i != 0) {
            fmt::print("  Latest activity:  {:s}\n", format_date(buf, i));
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_seconds_downloading).value_or(0); i > 0) {
            fmt::print("  Downloading Time: {:s}\n", tr_strltime(i));
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_seconds_seeding).value_or(0); i > 0) {
            fmt::print("  Seeding Time:     {:s}\n", tr_strltime(i));
        }

        fmt::print("\n");

        fmt::print("ORIGINS\n");

        if (auto const i = t->value_if<int64_t>(TR_KEY_date_created).value_or(0); i != 0) {
            fmt::print("  Date created: {:s}\n", format_date(buf, i));
        }

        if (auto const b = t->value_if<bool>(TR_KEY_is_private)) {
            fmt::print("  Public torrent: {:s}\n", *b ? "No" : "Yes");
        }

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_comment).value_or(""sv); !std::empty(sv)) {
            fmt::print("  Comment: {:s}\n", sv);
        }

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_creator).value_or(""sv); !std::empty(sv)) {
            fmt::print("  Creator: {:s}\n", sv);
        }

        if (auto const sv = t->value_if<std::string_view>(TR_KEY_source).value_or(""sv); !std::empty(sv)) {
            fmt::print("  Source: {:s}\n", sv);
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_piece_count)) {
            fmt::print("  Piece Count: {:d}\n", *i);
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_piece_size)) {
            fmt::print("  Piece Size: {:s}\n", Memory{ *i, Memory::Units::Bytes }.to_string());
        }

        fmt::print("\n");

        fmt::print("LIMITS & BANDWIDTH\n");

        if (auto const b = t->value_if<bool>(TR_KEY_download_limited)) {
            if (auto const i = t->value_if<int64_t>(TR_KEY_download_limit)) {
                fmt::print("  Download Limit: ");

                if (*b) {
                    fmt::print("{:s}\n", Speed{ *i, Speed::Units::KByps }.to_string());
                } else {
                    fmt::print("Unlimited\n");
                }
            }
        }

        if (auto b = t->value_if<bool>(TR_KEY_upload_limited)) {
            if (auto i = t->value_if<int64_t>(TR_KEY_upload_limit)) {
                fmt::print("  Upload Limit: ");

                if (*b) {
                    fmt::print("{:s}\n", Speed{ *i, Speed::Units::KByps }.to_string());
                } else {
                    fmt::print("Unlimited\n");
                }
            }
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_seed_ratio_mode)) {
            switch (*i) {
            case TR_RATIOLIMIT_GLOBAL:
                fmt::print("  Ratio Limit: Default\n");
                break;

            case TR_RATIOLIMIT_SINGLE:
                if (auto const d = t->value_if<double>(TR_KEY_seed_ratio_limit)) {
                    fmt::print("  Ratio Limit: {:s}\n", Ratio::from_double(*d).to_string());
                }
                break;

            case TR_RATIOLIMIT_UNLIMITED:
                fmt::print("  Ratio Limit: Unlimited\n");
                break;

            default:
                break;
            }
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_seed_idle_mode)) {
            switch (*i) {
            case TR_IDLELIMIT_GLOBAL:
                fmt::print("  Idle Limit: Default\n");
                break;

            case TR_IDLELIMIT_SINGLE:
                if (auto const j = t->value_if<int64_t>(TR_KEY_seed_idle_limit)) {
                    fmt::print("  Idle Limit: {} minutes\n", *j);
                }
                break;

            case TR_IDLELIMIT_UNLIMITED:
                fmt::print("  Idle Limit: Unlimited\n");
                break;

            default:
                break;
            }
        }

        if (auto const b = t->value_if<bool>(TR_KEY_honors_session_limits)) {
            fmt::print("  Honors Session Limits: {:s}\n", *b ? "Yes" : "No");
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_peer_limit)) {
            fmt::print("  Peer limit: {:d}\n", *i);
        }

        if (auto const i = t->value_if<int64_t>(TR_KEY_bandwidth_priority)) {
            fmt::print("  Bandwidth Priority: {:s}\n", BandwidthPriorityNames[(*i + 1) & 0b11]);
        }

        fmt::print("\n");
    }
}

void print_port_test(tr_variant::Map const& result)
{
    if (auto is_open = result.value_if<bool>(TR_KEY_port_is_open); is_open) {
        fmt::print("Port is open: {:s}\n", *is_open ? "Yes" : "No");
    }
}

void print_session(tr_variant::Map const& result)
{
    fmt::print("VERSION\n");

    if (auto sv = result.value_if<std::string_view>(TR_KEY_version)) {
        fmt::print("  Daemon version: {:s}\n", *sv);
    }

    if (auto i = result.value_if<int64_t>(TR_KEY_rpc_version)) {
        fmt::print("  RPC version: {:d}\n", *i);
    }

    if (auto i = result.value_if<int64_t>(TR_KEY_rpc_version_minimum)) {
        fmt::print("  RPC minimum version: {:d}\n", *i);
    }

    fmt::print("\n");

    fmt::print("CONFIG\n");

    if (auto sv = result.value_if<std::string_view>(TR_KEY_config_dir)) {
        fmt::print("  Configuration directory: {:s}\n", *sv);
    }

    if (auto sv = result.value_if<std::string_view>(TR_KEY_download_dir)) {
        fmt::print("  Download directory: {:s}\n", *sv);
    }

    if (auto i = result.value_if<int64_t>(TR_KEY_peer_port)) {
        fmt::print("  Listen port: {:d}\n", *i);
    }

    if (auto b = result.value_if<bool>(TR_KEY_port_forwarding_enabled)) {
        fmt::print("  Port forwarding enabled: {:s}\n", *b ? "Yes" : "No");
    }

    if (auto const* const l = result.find_if<tr_variant::Vector>(TR_KEY_preferred_transports); l != nullptr &&
        std::ranges::all_of(*l, [](tr_variant const& var) { return var.holds_alternative<std::string_view>(); })) {
        auto const view = std::views::transform(*l, [](tr_variant const& var) { return *var.value_if<std::string_view>(); });
        fmt::print("  Transport protocol preference: {}\n", fmt::join(view, ", "));
    }

    if (auto b = result.value_if<bool>(TR_KEY_dht_enabled)) {
        fmt::print("  Distributed hash table enabled: {:s}\n", *b ? "Yes" : "No");
    }

    if (auto b = result.value_if<bool>(TR_KEY_lpd_enabled)) {
        fmt::print("  Local peer discovery enabled: {:s}\n", *b ? "Yes" : "No");
    }

    if (auto b = result.value_if<bool>(TR_KEY_pex_enabled)) {
        fmt::print("  Peer exchange allowed: {:s}\n", *b ? "Yes" : "No");
    }

    if (auto sv = result.value_if<std::string_view>(TR_KEY_encryption)) {
        fmt::print("  Encryption: {:s}\n", *sv);
    }

    if (auto i = result.value_if<int64_t>(TR_KEY_cache_size_mib)) {
        fmt::print("  Maximum memory cache size: {:s}\n", Memory{ *i, Memory::Units::MBytes }.to_string());
    }

    if (auto b = result.value_if<bool>(TR_KEY_sequential_download)) {
        fmt::print("  Sequential download: {:s}\n", *b ? "Yes" : "No");
    }

    auto const alt_enabled = result.value_if<bool>(TR_KEY_alt_speed_enabled);
    auto const alt_time_enabled = result.value_if<bool>(TR_KEY_alt_speed_time_enabled);
    auto const up_enabled = result.value_if<bool>(TR_KEY_speed_limit_up_enabled);
    auto const down_enabled = result.value_if<bool>(TR_KEY_speed_limit_down_enabled);
    auto const speed_ratio_limited = result.value_if<bool>(TR_KEY_seed_ratio_limited);
    auto const idle_seeding_limited = result.value_if<bool>(TR_KEY_idle_seeding_limit_enabled);
    auto const alt_down = result.value_if<int64_t>(TR_KEY_alt_speed_down);
    auto const alt_up = result.value_if<int64_t>(TR_KEY_alt_speed_up);
    auto const alt_begin = result.value_if<int64_t>(TR_KEY_alt_speed_time_begin);
    auto const alt_end = result.value_if<int64_t>(TR_KEY_alt_speed_time_end);
    auto const alt_day = result.value_if<int64_t>(TR_KEY_alt_speed_time_day);
    auto const up_limit = result.value_if<int64_t>(TR_KEY_speed_limit_up);
    auto const down_limit = result.value_if<int64_t>(TR_KEY_speed_limit_down);
    auto const peer_limit = result.value_if<int64_t>(TR_KEY_peer_limit_global);
    auto const idle_seeding_limit = result.value_if<int64_t>(TR_KEY_idle_seeding_limit);
    auto const seed_ratio_limit = result.value_if<double>(TR_KEY_seed_ratio_limit);

    if (alt_down && alt_enabled && alt_begin && alt_time_enabled && alt_end && alt_day && alt_up && peer_limit && down_limit &&
        down_enabled && up_limit && up_enabled && seed_ratio_limit && speed_ratio_limited && idle_seeding_limited &&
        idle_seeding_limit) {
        fmt::print("\n");
        fmt::print("LIMITS\n");
        fmt::print("  Peer limit: {:d}\n", *peer_limit);

        fmt::print(
            "  Default seed ratio limit: {:s}\n",
            *speed_ratio_limited ? Ratio::from_double(*seed_ratio_limit).to_string() : "Unlimited");

        fmt::print(
            "  Default idle seeding time limit: {:s}\n",
            *idle_seeding_limited ? std::to_string(*idle_seeding_limit) + " minutes" : "Unlimited");

        std::string effective_up_limit;

        if (*alt_enabled) {
            effective_up_limit = Speed{ *alt_up, Speed::Units::KByps }.to_string();
        } else if (*up_enabled) {
            effective_up_limit = Speed{ *up_limit, Speed::Units::KByps }.to_string();
        } else {
            effective_up_limit = "Unlimited"s;
        }

        fmt::print(
            "  Upload speed limit: {:s} ({:s} limit: {:s}; {:s} turtle limit: {:s})\n",
            effective_up_limit,
            *up_enabled ? "Enabled" : "Disabled",
            Speed{ *up_limit, Speed::Units::KByps }.to_string(),
            *alt_enabled ? "Enabled" : "Disabled",
            Speed{ *alt_up, Speed::Units::KByps }.to_string());

        std::string effective_down_limit;

        if (*alt_enabled) {
            effective_down_limit = Speed{ *alt_down, Speed::Units::KByps }.to_string();
        } else if (*down_enabled) {
            effective_down_limit = Speed{ *down_limit, Speed::Units::KByps }.to_string();
        } else {
            effective_down_limit = "Unlimited"s;
        }

        fmt::print(
            "  Download speed limit: {:s} ({:s} limit: {:s}; {:s} turtle limit: {:s})\n",
            effective_down_limit,
            *down_enabled ? "Enabled" : "Disabled",
            Speed{ *down_limit, Speed::Units::KByps }.to_string(),
            *alt_enabled ? "Enabled" : "Disabled",
            Speed{ *alt_down, Speed::Units::KByps }.to_string());

        if (*alt_time_enabled) {
            fmt::print(
                "  Turtle schedule: {:02d}:{:02d} - {:02d}:{:02d}  ",
                *alt_begin / 60,
                *alt_begin % 60,
                *alt_end / 60,
                *alt_end % 60);

            if ((*alt_day & TR_SCHED_SUN) != 0) {
                fmt::print("Sun ");
            }

            if ((*alt_day & TR_SCHED_MON) != 0) {
                fmt::print("Mon ");
            }

            if ((*alt_day & TR_SCHED_TUES) != 0) {
                fmt::print("Tue ");
            }

            if ((*alt_day & TR_SCHED_WED) != 0) {
                fmt::print("Wed ");
            }

            if ((*alt_day & TR_SCHED_THURS) != 0) {
                fmt::print("Thu ");
            }

            if ((*alt_day & TR_SCHED_FRI) != 0) {
                fmt::print("Fri ");
            }

            if ((*alt_day & TR_SCHED_SAT) != 0) {
                fmt::print("Sat ");
            }

            fmt::print("\n");
        }
    }

    fmt::print("\n");

    fmt::print("MISC\n");

    if (auto b = result.value_if<bool>(TR_KEY_start_added_torrents)) {
        fmt::print("  Autostart added torrents: {:s}\n", *b ? "Yes" : "No");
    }

    if (auto b = result.value_if<bool>(TR_KEY_trash_original_torrent_files)) {
        fmt::print("  Delete automatically added torrents: {:s}\n", *b ? "Yes" : "No");
    }
}

void print_session_stats(tr_variant::Map const& result)
{
    if (auto const* const stats = result.find_if<tr_variant::Map>(TR_KEY_current_stats)) {
        auto const up = stats->value_if<uint64_t>(TR_KEY_uploaded_bytes);
        auto const down = stats->value_if<uint64_t>(TR_KEY_downloaded_bytes);
        auto const secs = stats->value_if<int64_t>(TR_KEY_seconds_active);

        if (up && down && secs) {
            fmt::print("\nCURRENT SESSION\n");
            fmt::print("  Uploaded:   {:s}\n", strlsize(*up));
            fmt::print("  Downloaded: {:s}\n", strlsize(*down));
            fmt::print("  Ratio:      {:s}\n", Ratio{ *up, *down }.to_string());
            fmt::print("  Duration:   {:s}\n", tr_strltime(*secs));
        }
    }

    if (auto const* const stats = result.find_if<tr_variant::Map>(TR_KEY_cumulative_stats)) {
        auto const up = stats->value_if<uint64_t>(TR_KEY_uploaded_bytes);
        auto const down = stats->value_if<uint64_t>(TR_KEY_downloaded_bytes);
        auto const secs = stats->value_if<int64_t>(TR_KEY_seconds_active);
        auto const sessions = stats->value_if<uint64_t>(TR_KEY_session_count);

        if (up && down && secs && sessions) {
            fmt::print("\nTOTAL\n");
            fmt::print("  Started {:d} times\n", *sessions);
            fmt::print("  Uploaded:   {:s}\n", strlsize(*up));
            fmt::print("  Downloaded: {:s}\n", strlsize(*down));
            fmt::print("  Ratio:      {:s}\n", Ratio{ *up, *down }.to_string());
            fmt::print("  Duration:   {:s}\n", tr_strltime(*secs));
        }
    }
}

void print_groups(tr_variant::Map const& result)
{
    auto const* const groups = result.find_if<tr_variant::Vector>(TR_KEY_group);
    if (groups == nullptr) {
        return;
    }

    for (auto const& group_var : *groups) {
        auto const* const group = group_var.get_if<tr_variant::Map>();
        if (group == nullptr) {
            continue;
        }

        auto const name = group->value_if<std::string_view>(TR_KEY_name);
        auto const up_enabled = group->value_if<bool>(TR_KEY_speed_limit_up_enabled);
        auto const down_enabled = group->value_if<bool>(TR_KEY_speed_limit_down_enabled);
        auto const up_limit = group->value_if<int64_t>(TR_KEY_speed_limit_up);
        auto const down_limit = group->value_if<int64_t>(TR_KEY_speed_limit_down);
        auto const honors = group->value_if<bool>(TR_KEY_honors_session_limits);
        if (name && down_limit && down_enabled && up_limit && up_enabled && honors) {
            fmt::print("{:s}: ", *name);
            fmt::print(
                "Upload speed limit: {:s}, Download speed limit: {:s}, {:s} session bandwidth limits\n",
                *up_enabled ? Speed{ *up_limit, Speed::Units::KByps }.to_string() : "unlimited"s,
                *down_enabled ? Speed{ *down_limit, Speed::Units::KByps }.to_string() : "unlimited"s,
                *honors ? "honors" : "does not honor");
        }
    }
}

void print_blocklist_size(tr_variant::Map const& result)
{
    if (auto const i = result.value_if<int64_t>(TR_KEY_blocklist_size)) {
        fmt::print("Blocklist size: {:d}\n", *i);
    }
}
} // namespace tr::remote
