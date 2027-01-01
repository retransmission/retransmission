// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/variant.h>

#include "libtransmission-app/torrent.h"

// Builders for the `torrent_get` rows that `tr::app::Torrent` and `TorrentList` read, and for its files.

using KeyVal = std::pair<tr_quark, tr_variant>;

template<typename Val>
[[nodiscard]] KeyVal kv(tr_quark const key, Val&& val)
{
    return { key, tr_variant{ std::forward<Val>(val) } };
}

// an object-format row: its `id`, then `keyvals`
template<std::same_as<KeyVal>... KeyVals>
[[nodiscard]] tr_variant::Map make_row(tr_torrent_id_t const id, KeyVals... keyvals)
{
    auto row = tr_variant::Map{ 1U + sizeof...(keyvals) };
    row.try_emplace(TR_KEY_id, id);
    (row.insert_or_assign(keyvals.first, std::move(keyvals.second)), ...);
    return row;
}

// a `trackers` entry; `Torrent` works out an omitted `sitename` from `announce`
[[nodiscard]] inline tr_variant::Map make_tracker(
    std::string_view const announce,
    std::string_view const sitename = {},
    int64_t const tier = 0)
{
    auto tracker = tr_variant::Map{ 3U };
    tracker.try_emplace(TR_KEY_announce, announce);
    if (!std::empty(sitename)) {
        tracker.try_emplace(TR_KEY_sitename, sitename);
    }
    tracker.try_emplace(TR_KEY_tier, tier);
    return tracker;
}

template<typename... Items>
[[nodiscard]] tr_variant::Vector make_list(Items&&... items)
{
    auto list = tr_variant::Vector{};
    list.reserve(sizeof...(Items));
    (list.emplace_back(std::forward<Items>(items)), ...);
    return list;
}

// the `arguments` of a `torrent_get` response; `removed` is omitted unless given
[[nodiscard]] inline tr_variant::Map make_args(
    // NOLINTNEXTLINE(performance-unnecessary-value-param): https://github.com/llvm/llvm-project/issues/179090
    tr_variant::Vector torrents,
    std::optional<std::vector<tr_torrent_id_t>> const& removed = {})
{
    auto args = tr_variant::Map{ 2U };
    args.try_emplace(TR_KEY_torrents, std::move(torrents));

    if (removed) {
        auto ids = tr_variant::Vector{};
        ids.reserve(std::size(*removed));
        for (auto const id : *removed) {
            ids.emplace_back(id);
        }
        args.try_emplace(TR_KEY_removed, std::move(ids));
    }

    return args;
}

// a `files` entry, as a `torrent_get` sends it
[[nodiscard]] inline tr_variant::Map make_file_row(std::string_view const name, int64_t const size, int64_t const have = 0)
{
    auto file = tr_variant::Map{ 3U };
    file.try_emplace(TR_KEY_name, name);
    file.try_emplace(TR_KEY_length, size);
    file.try_emplace(TR_KEY_bytes_completed, have);
    return file;
}

[[nodiscard]] inline tr::app::TorrentFile make_torrent_file(
    std::string_view const name,
    uint64_t const size,
    uint64_t const have = 0U)
{
    auto file = tr::app::TorrentFile{};
    file.name = name;
    file.size = size;
    file.have = have;
    return file;
}

// bravo/docs/readme.txt, bravo/docs/notes.txt, bravo/video.bin
[[nodiscard]] inline std::vector<tr::app::TorrentFile> make_files()
{
    return {
        make_torrent_file("bravo/docs/readme.txt", 100U, 100U),
        make_torrent_file("bravo/docs/notes.txt", 200U, 50U),
        make_torrent_file("bravo/video.bin", 1000U),
    };
}
