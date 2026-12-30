// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/add-data.h"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/file.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/types.h"
#include "libtransmission/web-utils.h"

#include "libtransmission-app/interop.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent.h"

using namespace std::string_view_literals;

namespace tr::app
{
namespace
{

[[nodiscard]] std::string absolute_filename(std::string_view const key)
{
    auto filename = tr::interop::local_filename(key);
    return tr_sys_path_is_relative(filename) ? fmt::format("{:s}/{:s}", tr_sys_dir_get_current(), filename) : filename;
}

[[nodiscard]] std::string url_last_segment(std::string_view const url)
{
    auto const parsed = tr_urlParse(url);
    if (!parsed) {
        return {};
    }

    auto path = parsed->path;
    if (auto const slash = path.rfind('/'); slash != std::string_view::npos) {
        path.remove_prefix(slash + 1U);
    }

    return tr_strv_to_utf8_string(tr_urlPercentDecode(path));
}

} // namespace

AddData::AddData(std::string_view const key)
{
    if (std::empty(key)) {
        return;
    }

    auto tm = tr_torrent_metainfo{};
    if (tr_urlIsValid(key)) {
        type = Type::Url;
        source = key;
    } else if (tm.parseMagnet(key)) {
        type = Type::Magnet;
        source = key;
        parsed_ = std::make_shared<tr_torrent_metainfo const>(std::move(tm));
    } else if (auto filename = absolute_filename(key); tr_sys_path_exists(filename)) {
        type = Type::File;
        if (auto contents = tr::interop::read_torrent_file(filename, &tm)) {
            metainfo = std::move(*contents);
            parsed_ = std::make_shared<tr_torrent_metainfo const>(std::move(tm));
        }
        source = std::move(filename);
    } else if (auto contents = tr::interop::decode_metainfo_torrent(key, &tm)) {
        set_metainfo(std::move(*contents), std::move(tm));
    }
}

AddData AddData::from_wire_metainfo(std::string_view const metainfo)
{
    // The sending end classified with is_metainfo_link() too,
    // so the same argument cannot be a link there and a torrent here.
    if (tr::interop::is_metainfo_link(metainfo)) {
        return AddData{ metainfo };
    }

    auto ret = AddData{};
    if (auto tm = tr_torrent_metainfo{}; auto contents = tr::interop::decode_metainfo_torrent(metainfo, &tm)) {
        ret.set_metainfo(std::move(*contents), std::move(tm));
    }

    return ret;
}

std::vector<AddData> AddData::from_text(std::string_view text)
{
    auto adds = std::vector<AddData>{};
    for (auto line = std::string_view{}; tr_strv_sep(&text, &line, "\r\n"sv);) {
        if (auto add = AddData{ tr_strv_strip(line) }; add.type != Type::None) {
            adds.emplace_back(std::move(add));
        }
    }

    return adds;
}

AddData AddData::from_clipboard(std::string_view const selection, std::string_view const clipboard)
{
    for (auto const text : { selection, clipboard }) {
        // a selected word may name something that isn't a torrent, e.g. "/"
        if (auto add = AddData{ tr_strv_strip(text) };
            add.type == Type::File ? !std::empty(add.metainfo) : add.type != Type::None) {
            return add;
        }
    }

    return {};
}

std::string AddData::readable_name() const
{
    switch (type) {
    case Type::File:
    case Type::Url:
        return source;

    case Type::Magnet:
    case Type::Metainfo:
        if (auto const* const tm = parsed()) {
            return std::string{ tm->name() };
        }
        break;

    case Type::None:
        break;
    }

    return {};
}

std::string AddData::readable_short_name() const
{
    switch (type) {
    case Type::File:
        {
            auto name = tr_sys_path_basename(source);
            if (auto constexpr Suffix = ".torrent"sv; name.ends_with(Suffix)) {
                name.remove_suffix(std::size(Suffix));
            }
            return std::string{ name };
        }

    case Type::Url:
        if (auto name = url_last_segment(source); !std::empty(name)) {
            return name;
        }
        break;

    case Type::Magnet:
    case Type::Metainfo:
    case Type::None:
        break;
    }

    return readable_name();
}

void AddData::set_metainfo(std::string contents, tr_torrent_metainfo parsed)
{
    type = Type::Metainfo;
    metainfo = std::move(contents);
    parsed_ = std::make_shared<tr_torrent_metainfo const>(std::move(parsed));
}

tr_torrent_metainfo const* AddData::parsed() const
{
    if (parsed_) {
        return parsed_.get();
    }

    auto tm = tr_torrent_metainfo{};
    auto ok = false;

    switch (type) {
    case Type::Magnet:
        ok = tm.parseMagnet(source);
        break;

    case Type::File:
    case Type::Metainfo:
        ok = !std::empty(metainfo) && tm.parse_benc(metainfo);
        break;

    case Type::Url:
    case Type::None:
        break;
    }

    if (ok) {
        parsed_ = std::make_shared<tr_torrent_metainfo const>(std::move(tm));
    }

    return parsed_.get();
}

std::vector<TorrentFile> AddData::files() const
{
    auto const* const tm = parsed();
    if (tm == nullptr) {
        return {};
    }

    auto const n_files = tm->file_count();

    auto files = std::vector<TorrentFile>{};
    files.reserve(n_files);
    for (tr_file_index_t i = 0; i < n_files; ++i) {
        auto& file = files.emplace_back();
        file.name = tm->file_subpath(i);
        file.size = tm->file_size(i);
        file.index = i;
    }

    return files;
}

void AddOptions::set_file_choices(std::span<TorrentFile const> const files)
{
    files_unwanted.clear();
    priority_low.clear();
    priority_high.clear();

    for (auto const& file : files) {
        auto const index = static_cast<int>(file.index);

        if (!file.wanted) {
            files_unwanted.push_back(index);
        }

        if (file.priority == TR_PRI_LOW) {
            priority_low.push_back(index);
        } else if (file.priority == TR_PRI_HIGH) {
            priority_high.push_back(index);
        }
    }
}

std::string open_dialog_dir(Prefs const& prefs)
{
    auto dir = prefs.get<std::string>(TR_KEY_open_dialog_dir);
    if (auto const info = tr_sys_path_get_info(dir); !info || !info->isFolder()) {
        dir.clear();
    }

    return dir;
}

void remember_open_dialog_dir(Prefs& prefs, std::string_view const first_file)
{
    if (std::empty(first_file)) {
        return;
    }

    if (auto const dir = tr_sys_path_dirname(first_file); !std::empty(dir)) {
        prefs.set(TR_KEY_open_dialog_dir, std::string{ dir });
    }
}

} // namespace tr::app
