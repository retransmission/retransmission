// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include <libtransmission/crypto-utils.h>
#include <libtransmission/quark.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/tr-assert.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>

#include "remote.h"

using namespace std::literals;

using namespace tr::Values;

namespace tr::remote
{
namespace
{
void print_peers_impl(tr_variant::Vector const& peers, std::optional<uint64_t> const& total_size)
{
    fmt::print("{:<40s}  {:<12s}  {:<5s} {:>8s}  {:>8s}  {:s}\n", "Address", "Flags", "Done", "Down", "Up", "Client");

    for (auto const& peer_var : peers) {
        auto* const peer = peer_var.get_if<tr_variant::Map>();
        if (peer == nullptr) {
            continue;
        }

        auto const address = peer->value_if<std::string_view>(TR_KEY_address);
        auto const client = peer->value_if<std::string_view>(TR_KEY_client_name);
        auto const flagstr = peer->value_if<std::string_view>(TR_KEY_flag_str);
        auto const have_total = peer->value_if<uint64_t>(TR_KEY_have_total);
        auto const fraction = peer->value_if<double>(TR_KEY_progress);
        auto const rate_to_client = peer->value_if<int64_t>(TR_KEY_rate_to_client);
        auto const rate_to_peer = peer->value_if<int64_t>(TR_KEY_rate_to_peer);

        // `have_total` is newer than `progress`.
        // Without metadata, every size is 0 and `progress` alone tells seeds apart.
        auto progress = std::optional<Percent>{};
        if (have_total && total_size && *total_size > 0U) {
            progress = Percent{ *have_total, *total_size };
        } else if (fraction) {
            progress = Percent::from_double(*fraction);
        }

        if (address && client && progress && flagstr && rate_to_client && rate_to_peer) {
            fmt::print(
                "{:<40s}  {:<12s}  {:<5s} {:8.1f}  {:8.1f}  {:s}\n",
                *address,
                *flagstr,
                progress->to_string(),
                Speed{ *rate_to_client, Speed::Units::Byps }.count(Speed::Units::KByps),
                Speed{ *rate_to_peer, Speed::Units::Byps }.count(Speed::Units::KByps),
                *client);
        }
    }
}

void print_pieces_impl(std::string_view const raw, size_t const piece_count)
{
    auto const str = tr_base64_decode(raw);
    fmt::print("  ");

    size_t piece = 0;
    static size_t constexpr ColWidth = 0b111111; // 64 - 1
    for (auto const ch : str) {
        for (int bit = 0; piece < piece_count && bit < 8; ++bit, ++piece) {
            fmt::print("{:c}", (ch & (1 << (7 - bit))) != 0 ? '1' : '0');
        }

        fmt::print(" ");

        if ((piece & ColWidth) == 0) // piece % 64 == 0
        {
            fmt::print("\n  ");
        }
    }

    fmt::print("\n");
}

void print_trackers_impl(tr_variant::Vector const& tracker_stats)
{
    for (auto const& t_var : tracker_stats) {
        auto* const t = t_var.get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        auto const announce_state = t->value_if<int64_t>(TR_KEY_announce_state);
        auto const download_count = t->value_if<int64_t>(TR_KEY_download_count);
        auto const has_announced = t->value_if<bool>(TR_KEY_has_announced);
        auto const has_scraped = t->value_if<bool>(TR_KEY_has_scraped);
        auto const host = t->value_if<std::string_view>(TR_KEY_host);
        auto const is_backup = t->value_if<bool>(TR_KEY_is_backup);
        auto const last_announce_peer_count = t->value_if<int64_t>(TR_KEY_last_announce_peer_count);
        auto const last_announce_result = t->value_if<std::string_view>(TR_KEY_last_announce_result);
        auto const last_announce_start_time = t->value_if<int64_t>(TR_KEY_last_announce_start_time);
        auto const last_announce_time = t->value_if<int64_t>(TR_KEY_last_announce_time);
        auto const last_scrape_result = t->value_if<std::string_view>(TR_KEY_last_scrape_result);
        auto const last_scrape_start_time = t->value_if<int64_t>(TR_KEY_last_scrape_start_time);
        auto const last_scrape_succeeded = t->value_if<bool>(TR_KEY_last_scrape_succeeded);
        auto const last_scrape_time = t->value_if<int64_t>(TR_KEY_last_scrape_time);
        auto const last_scrape_timed_out = t->value_if<bool>(TR_KEY_last_scrape_timed_out);
        auto const leecher_count = t->value_if<int64_t>(TR_KEY_leecher_count);
        auto const next_announce_time = t->value_if<int64_t>(TR_KEY_next_announce_time);
        auto const next_scrape_time = t->value_if<int64_t>(TR_KEY_next_scrape_time);
        auto const scrape_state = t->value_if<int64_t>(TR_KEY_scrape_state);
        auto const seeder_count = t->value_if<int64_t>(TR_KEY_seeder_count);
        auto const tier = t->value_if<int64_t>(TR_KEY_tier);
        auto const tracker_id = t->value_if<int64_t>(TR_KEY_id);
        auto const last_announce_succeeded = t->value_if<bool>(TR_KEY_last_announce_succeeded);
        auto const last_announce_timed_out = t->value_if<bool>(TR_KEY_last_announce_timed_out);

        if (!download_count || !has_announced || !has_scraped || !host || !tracker_id || !is_backup || !announce_state ||
            !scrape_state || !last_announce_peer_count || !last_announce_result || !last_announce_start_time ||
            !last_announce_succeeded || !last_announce_time || !last_announce_timed_out || !last_scrape_result ||
            !last_scrape_start_time || !last_scrape_succeeded || !last_scrape_time || !last_scrape_timed_out ||
            !leecher_count || !next_announce_time || !next_scrape_time || !seeder_count || !tier) {
            continue;
        }

        time_t const now = time(nullptr);

        fmt::print("\n");
        fmt::print("  Tracker {:d}: {:s}\n", *tracker_id, *host);

        if (*is_backup) {
            fmt::print("  Backup on tier {:d}\n", *tier);
            continue;
        }
        fmt::print("  Active in tier {:d}\n", *tier);

        // an inactive tracker shows its last announce only if it was an error,
        // which may be why nothing is scheduled; a success is stale, such as a
        // stopped torrent's, and a timeout's "will retry" contradicts the
        // "No updates scheduled" beside it
        auto const is_error = !*last_announce_succeeded && !*last_announce_timed_out;
        if (*has_announced && (*announce_state != TR_TRACKER_INACTIVE || is_error)) {
            auto const timestr = tr_strltime(now - *last_announce_time);

            if (*last_announce_succeeded) {
                fmt::print("  Got a list of {:d} peers {:s} ago\n", *last_announce_peer_count, timestr);
            } else if (*last_announce_timed_out) {
                fmt::print("  Peer list request timed out; will retry\n");
            } else {
                fmt::print("  Got an error '{:s}' {:s} ago\n", *last_announce_result, timestr);
            }
        }

        switch (*announce_state) {
        case TR_TRACKER_INACTIVE:
            fmt::print("  No updates scheduled\n");
            break;

        case TR_TRACKER_WAITING:
            fmt::print("  Asking for more peers in {:s}\n", tr_strltime(*next_announce_time - now));
            break;

        case TR_TRACKER_QUEUED:
            fmt::print("  Queued to ask for more peers\n");
            break;

        case TR_TRACKER_ACTIVE:
            fmt::print("  Asking for more peers now... {:s}\n", tr_strltime(now - *last_announce_start_time));
            break;

        default:
            break;
        }

        if (*has_scraped) {
            auto const timestr = tr_strltime(now - *last_scrape_time);

            if (*last_scrape_succeeded) {
                fmt::print("  Tracker had {:d} seeders and {:d} leechers {:s} ago\n", *seeder_count, *leecher_count, timestr);
            } else if (*last_scrape_timed_out) {
                fmt::print("  Tracker scrape timed out; will retry\n");
            } else {
                fmt::print("  Got a scrape error '{:s}' {:s} ago\n", *last_scrape_result, timestr);
            }
        }

        switch (*scrape_state) {
        case TR_TRACKER_WAITING:
            fmt::print("  Asking for peer counts in {:s}\n", tr_strltime(*next_scrape_time - now));
            break;

        case TR_TRACKER_QUEUED:
            fmt::print("  Queued to ask for peer counts\n");
            break;

        case TR_TRACKER_ACTIVE:
            fmt::print("  Asking for peer counts now... {:s}\n", tr_strltime(now - *last_scrape_start_time));
            break;

        default: // TR_TRACKER_INACTIVE
            break;
        }
    }
}
} // namespace

[[nodiscard]] std::string eta_to_string(int64_t const eta)
{
    if (eta < 0) {
        return "Unknown"s;
    }

    auto const secs = std::chrono::seconds{ eta };
    if (secs < std::chrono::minutes{ 1 }) {
        return fmt::format("{:%Q} sec", secs);
    }

    if (secs < std::chrono::hours{ 1 }) {
        return fmt::format("{:%Q} min", std::chrono::duration_cast<std::chrono::minutes>(secs));
    }

    if (secs < std::chrono::days{ 1 }) {
        return fmt::format("{:%Q} hrs", std::chrono::duration_cast<std::chrono::hours>(secs));
    }

    if (secs < std::chrono::months{ 1 }) {
        return fmt::format("{:%Q} days", std::chrono::duration_cast<std::chrono::days>(secs));
    }

    if (secs < std::chrono::years{ 1 }) {
        return fmt::format("{:%Q} months", std::chrono::duration_cast<std::chrono::months>(secs));
    }

    if (secs < std::chrono::years{ 1000 }) {
        return fmt::format("{:%Q} years", std::chrono::duration_cast<std::chrono::years>(secs));
    }

    return "∞"s;
}

[[nodiscard]] std::string tr_strltime(int64_t seconds)
{
    if (seconds < 0) {
        return "Unknown"s;
    }

    auto const total_seconds = std::chrono::seconds{ seconds };
    auto const days = total_seconds / std::chrono::days{ 1 };
    auto const hours = (total_seconds % std::chrono::days{ 1 }) / std::chrono::hours{ 1 };
    auto const minutes = (total_seconds % std::chrono::hours{ 1 }) / std::chrono::minutes{ 1 };
    seconds = (total_seconds % std::chrono::minutes{ 1 }).count();

    auto tmpstr = std::string{};

    auto const hstr = fmt::format("{:d} {:s}", hours, tr_ngettext("hour", "hours", hours));
    auto const mstr = fmt::format("{:d} {:s}", minutes, tr_ngettext("minute", "minutes", minutes));
    auto const sstr = fmt::format("{:d} {:s}", seconds, tr_ngettext("second", "seconds", seconds));

    if (days > 0) {
        auto const dstr = fmt::format("{:d} {:s}", days, tr_ngettext("day", "days", days));
        tmpstr = days >= 4 || hours == 0 ? dstr : fmt::format("{:s}, {:s}", dstr, hstr);
    } else if (hours > 0) {
        tmpstr = hours >= 4 || minutes == 0 ? hstr : fmt::format("{:s}, {:s}", hstr, mstr);
    } else if (minutes > 0) {
        tmpstr = minutes >= 4 || seconds == 0 ? mstr : fmt::format("{:s}, {:s}", mstr, sstr);
    } else {
        tmpstr = sstr;
    }

    auto const totstr = fmt::format(
        "{:d} {:s}",
        total_seconds.count(),
        tr_ngettext("second", "seconds", total_seconds.count()));
    return fmt::format("{:s} ({:s})", tmpstr, totstr);
}

[[nodiscard]] std::string strlsize(uint64_t const bytes)
{
    if (bytes == 0U) {
        return "None"s;
    }

    return Storage{ bytes, Storage::Units::Bytes }.to_string();
}

// `checked_bytes` is newer than `recheck_progress`
[[nodiscard]] std::optional<Percent> get_recheck_progress(tr_variant::Map const& t)
{
    if (auto const checked = t.value_if<uint64_t>(TR_KEY_checked_bytes), total = t.value_if<uint64_t>(TR_KEY_total_size);
        checked && total) {
        return Percent{ *checked, *total };
    }

    if (auto const fraction = t.value_if<double>(TR_KEY_recheck_progress)) {
        return Percent::from_double(*fraction);
    }

    return {};
}

[[nodiscard]] std::string get_status_string(tr_variant::Map const& t)
{
    auto const status = t.value_if<int64_t>(TR_KEY_status);
    if (!status) {
        return ""s;
    }

    switch (*status) {
    case TR_STATUS_DOWNLOAD_WAIT:
    case TR_STATUS_SEED_WAIT:
        return "Queued"s;

    case TR_STATUS_STOPPED:
        if (t.value_if<bool>(TR_KEY_is_finished).value_or(false)) {
            return "Finished"s;
        }
        return "Stopped"s;

    case TR_STATUS_CHECK_WAIT:
        if (auto const percent = get_recheck_progress(t)) {
            return fmt::format("Will Verify ({:s}%)", percent->to_whole_string());
        }
        return "Will Verify"s;

    case TR_STATUS_CHECK:
        if (auto const percent = get_recheck_progress(t)) {
            return fmt::format("Verifying ({:s}%)", percent->to_whole_string());
        }
        return "Verifying"s;

    case TR_STATUS_DOWNLOAD:
    case TR_STATUS_SEED:
        if (auto const from_us = t.value_if<int64_t>(TR_KEY_peers_getting_from_us).value_or(0),
            to_us = t.value_if<int64_t>(TR_KEY_peers_sending_to_us).value_or(0);
            from_us != 0 && to_us != 0) {
            return "Up & Down"s;
        } else if (to_us != 0) {
            return "Downloading"s;
        } else if (from_us == 0) {
            return "Idle"s;
        }
        if (auto left_until_done = t.value_if<int64_t>(TR_KEY_left_until_done).value_or(0); left_until_done > 0) {
            return "Uploading"s;
        }
        return "Seeding"s;

    default:
        return "Unknown"s;
    }
}

void print_file_list(tr_variant::Map const& result)
{
    auto* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    for (auto const& t_var : *torrents) {
        auto* const t = t_var.get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        auto* const files = t->find_if<tr_variant::Vector>(TR_KEY_files);
        auto* const priorities = t->find_if<tr_variant::Vector>(TR_KEY_priorities);
        auto* const wanteds = t->find_if<tr_variant::Vector>(TR_KEY_wanted);
        auto name = t->value_if<std::string_view>(TR_KEY_name);

        if (!name || files == nullptr || priorities == nullptr || wanteds == nullptr) {
            continue;
        }

        auto const n = std::size(*files);
        fmt::print("{:s} ({:d} files):\n", *name, n);
        fmt::print("{:>3s}  {:>5s} {:>8s} {:>3s} {:>9s}  {:s}\n", "#", "Done", "Priority", "Get", "Size", "Name");

        for (size_t i = 0; i < n; ++i) {
            auto* const file = (*files)[i].get_if<tr_variant::Map>();
            if (file == nullptr) {
                continue;
            }

            auto const have = file->value_if<uint64_t>(TR_KEY_bytes_completed);
            auto const length = file->value_if<uint64_t>(TR_KEY_length);
            auto const priority = priorities->at(i).value_if<int64_t>();
            auto const wanted = wanteds->at(i).value_if<bool>();
            auto const filename = file->value_if<std::string_view>(TR_KEY_name);

            if (!length || !filename || !have || !priority || !wanted) {
                continue;
            }

            static auto constexpr Pristr = [](int64_t p) {
                switch (p) {
                case TR_PRI_LOW:
                    return "Low"sv;
                case TR_PRI_HIGH:
                    return "High"sv;
                default:
                    return "Normal"sv;
                }
            };

            fmt::print(
                "{:3d}: {:>4s}% {:<8s} {:<3s} {:9s}  {:s}\n",
                i,
                Percent{ *have, *length }.to_string(),
                Pristr(*priority),
                *wanted ? "Yes" : "No",
                strlsize(*length),
                *filename);
        }
    }
}

void print_peers(tr_variant::Map const& result)
{
    auto* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    for (auto it = std::begin(*torrents), end = std::end(*torrents); it != end; ++it) {
        auto* const t = it->get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        if (auto* peers = t->find_if<tr_variant::Vector>(TR_KEY_peers); peers != nullptr) {
            print_peers_impl(*peers, t->value_if<uint64_t>(TR_KEY_total_size));

            if (it < std::prev(end)) {
                fmt::print("\n");
            }
        }
    }
}

void print_pieces(tr_variant::Map const& result)
{
    auto const* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    for (auto it = std::cbegin(*torrents), end = std::cend(*torrents); it != end; ++it) {
        auto const* const t = it->get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        auto const piece_count = t->value_if<int64_t>(TR_KEY_piece_count);
        auto const pieces = t->value_if<std::string_view>(TR_KEY_pieces);

        if (!piece_count || !pieces) {
            continue;
        }

        TR_ASSERT(*piece_count >= 0);
        print_pieces_impl(*pieces, static_cast<size_t>(*piece_count));

        if (it < std::prev(end)) {
            fmt::print("\n");
        }
    }
}

void print_torrent_list(tr_variant::Map const& result)
{
    auto const* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    fmt::print(
        "{:>6s}   {:>5s}  {:>9s}  {:<9s}  {:>8s}  {:>8s}  {:<5s}  {:<11s}  {:<s}\n",
        "ID",
        "Done",
        "Have",
        "ETA",
        "Up",
        "Down",
        "Ratio",
        "Status",
        "Name");

    auto tptrs = std::vector<tr_variant::Map const*>{};
    tptrs.reserve(std::size(*torrents));
    for (auto const& t_var : *torrents) {
        if (auto* t = t_var.get_if<tr_variant::Map>(); t != nullptr && t->value_if<int64_t>(TR_KEY_id)) {
            tptrs.push_back(t);
        }
    }

    std::ranges::sort(tptrs, {}, [](auto const ptr) {
        return ptr->template value_if<int64_t>(TR_KEY_added_date).value_or(std::numeric_limits<int64_t>::min());
    });

    uint64_t total_size = 0U;
    int64_t total_up = 0;
    int64_t total_down = 0;
    for (auto const& t : tptrs) {
        auto o_tor_id = t->value_if<int64_t>(TR_KEY_id);
        auto o_eta = t->value_if<int64_t>(TR_KEY_eta);
        auto o_status = t->value_if<int64_t>(TR_KEY_status);
        auto o_up = t->value_if<int64_t>(TR_KEY_rate_upload);
        auto o_down = t->value_if<int64_t>(TR_KEY_rate_download);
        auto o_size_when_done = t->value_if<uint64_t>(TR_KEY_size_when_done);
        auto o_left_until_done = t->value_if<uint64_t>(TR_KEY_left_until_done);
        auto o_ratio = t->value_if<double>(TR_KEY_upload_ratio);
        auto o_name = t->value_if<std::string_view>(TR_KEY_name);

        if (!o_eta || !o_tor_id || !o_left_until_done || !o_name || !o_down || !o_up || !o_size_when_done || !o_status ||
            !o_ratio) {
            continue;
        }

        auto const eta = *o_eta;
        auto const up = *o_up;
        auto const down = *o_down;
        auto const size_when_done = *o_size_when_done;
        auto const left_until_done = *o_left_until_done;

        auto const eta_str = left_until_done != 0U || eta != -1 ? eta_to_string(eta) : "Done";
        auto const error_mark = t->value_if<int64_t>(TR_KEY_error).value_or(0) != 0 ? '*' : ' ';
        auto const done_str = size_when_done != 0U ?
            Percent{ size_when_done - left_until_done, size_when_done }.to_string() + '%' :
            std::string{ "n/a" };

        fmt::print(
            "{:>6d}{:c}  {:>5s}  {:>9s}  {:<9s}  {:8.1f}  {:8.1f}  {:>5s}  {:<11s}  {:<s}\n",
            *o_tor_id,
            error_mark,
            done_str,
            strlsize(size_when_done - left_until_done),
            eta_str,
            Speed{ up, Speed::Units::Byps }.count(Speed::Units::KByps),
            Speed{ down, Speed::Units::Byps }.count(Speed::Units::KByps),
            Ratio::from_double(*o_ratio).to_string(),
            get_status_string(*t),
            *o_name);

        total_up += up;
        total_down += down;
        total_size += size_when_done - left_until_done;
    }

    fmt::print(
        "Sum:            {:>9s}             {:8.1f}  {:8.1f}\n",
        strlsize(total_size),
        Speed{ total_up, Speed::Units::Byps }.count(Speed::Units::KByps),
        Speed{ total_down, Speed::Units::Byps }.count(Speed::Units::KByps));
}

void print_trackers(tr_variant::Map const& result)
{
    auto const* const torrents = result.find_if<tr_variant::Vector>(TR_KEY_torrents);
    if (torrents == nullptr) {
        return;
    }

    for (auto it = std::cbegin(*torrents), end = std::cend(*torrents); it != end; ++it) {
        auto const* const t = it->get_if<tr_variant::Map>();
        if (t == nullptr) {
            continue;
        }

        if (auto const* const tracker_stats = t->find_if<tr_variant::Vector>(TR_KEY_tracker_stats)) {
            print_trackers_impl(*tracker_stats);

            if (it < std::prev(end)) {
                fmt::print("\n");
            }
        }
    }
}
} // namespace tr::remote
