// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // uint64_t
#include <cstdio> // stderr
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <libtransmission/crypto-utils.h> // tr_base64_encode()
#include <libtransmission/env.h> // tr_env_get_string()
#include <libtransmission/file.h> // tr_sys_path_resolve()
#include <libtransmission/macros.h> // TR_PROJ_SHARED_CONFIG_DIRNAME
#include <libtransmission/magnet-metainfo.h>
#include <libtransmission/torrent-metainfo.h> // tr_torrent_metainfo
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/transmission.h> // tr::platform::get_default_config_dir()
#include <libtransmission/web-utils.h> // tr_urlIsValid()

#include "libtransmission-app/interop-names.h"
#include "libtransmission-app/interop.h"

using namespace std::string_view_literals;

namespace tr::interop
{

std::string canonical_config_dir(std::string_view const config_dir)
{
    if (auto path = tr_sys_path_resolve(config_dir); !std::empty(path)) {
        return path;
    }

    // the dir doesn't exist yet, so absolute is the best we can do
    if (tr_sys_path_is_relative(config_dir)) {
        return std::string{ tr_pathbuf{ tr_sys_dir_get_current(), '/', config_dir } };
    }

    return std::string{ config_dir };
}

std::string launch_config_dir(std::string_view const named)
{
    auto const dir = std::empty(named) ? tr::platform::get_default_config_dir(TR_PROJ_SHARED_CONFIG_DIRNAME) :
                                         std::string{ named };

    // 0777 defers to the umask, like every other config-dir create in libtransmission
    tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0777);
    return canonical_config_dir(dir);
}

Reply RemoteInstance::present_window(std::string_view const activation_token)
{
    return std::empty(activation_token) ? call_bool(MethodPresentWindow, std::nullopt) :
                                          call_bool(MethodPresentWindowWithToken, activation_token);
}

Reply RemoteInstance::add_metainfo(std::string_view const metainfo)
{
    return call_bool(MethodAddMetainfo, metainfo);
}

std::string RemoteInstance::config_dir()
{
    return call_string(MethodConfigDir).value_or(std::string{});
}

std::string com_config_moniker_item(std::string_view const config_dir)
{
    return std::string{ ComConfigMonikerPrefix } + canonical_config_dir(config_dir);
}

std::string activation_token()
{
    for (auto const* const key : { "XDG_ACTIVATION_TOKEN", "DESKTOP_STARTUP_ID" }) {
        if (auto token = tr_env_get_string(key); !std::empty(token)) {
            return token;
        }
    }

    return {};
}

bool is_metainfo_link(std::string_view const arg)
{
    return tr_urlIsValid(arg) || tr_magnet_metainfo{}.parseMagnet(arg);
}

std::string local_filename(std::string_view const arg)
{
    auto constexpr Scheme = "file://"sv;
    if (!arg.starts_with(Scheme)) {
        return std::string{ arg };
    }

    auto filename = tr_urlPercentDecode(arg.substr(std::size(Scheme)));

#ifdef _WIN32
    // `file:///C:/dir` leaves `/C:/dir`; that slash isn't part of the path, and CreateFileW rejects it
    if (std::size(filename) > 2U && filename.front() == '/' && filename[2U] == ':') {
        filename.erase(0U, 1U);
    }
#endif

    return filename;
}

std::optional<std::string> read_torrent_file(std::string_view const filename, tr_torrent_metainfo* const parsed)
{
    static auto constexpr MaxSize = uint64_t{ 256U } * 1024U * 1024U; // a million files take about 100 MB

    auto local_parsed = tr_torrent_metainfo{};
    auto* const tm = parsed != nullptr ? parsed : &local_parsed;

    auto buf = std::vector<char>{};
    if (auto const info = tr_sys_path_get_info(filename);
        !info || !info->isFile() || info->size > MaxSize || !tm->parse_torrent_file(filename, &buf)) {
        return {};
    }

    return std::string{ std::data(buf), std::size(buf) };
}

std::optional<std::string> encode_metainfo_arg(std::string_view const arg)
{
    if (is_metainfo_link(arg)) {
        return std::string{ arg };
    }

    if (auto const contents = read_torrent_file(local_filename(arg))) {
        return tr_base64_encode(*contents);
    }

    return {};
}

std::vector<std::string> encode_metainfo_args(std::vector<std::string> const& args)
{
    auto metainfos = std::vector<std::string>{};
    metainfos.reserve(std::size(args));

    for (auto const& arg : args) {
        if (auto encoded = encode_metainfo_arg(arg)) {
            metainfos.push_back(std::move(*encoded));
        } else {
            fmt::print(stderr, "Skipping '{:s}': not a torrent file, URL or magnet link.\n", arg);
        }
    }

    return metainfos;
}

std::optional<std::string> decode_metainfo_torrent(std::string_view const metainfo, tr_torrent_metainfo* const parsed)
{
    auto local_parsed = tr_torrent_metainfo{};
    auto* const tm = parsed != nullptr ? parsed : &local_parsed;

    // base64's alphabet includes '/', so a path decodes too; only parsing tells them apart
    auto contents = tr_base64_decode(metainfo);
    if (std::empty(contents) || !tm->parse_benc(contents)) {
        return {};
    }

    return contents;
}

} // namespace tr::interop
