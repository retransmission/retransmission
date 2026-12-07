// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace tr::app
{

class Session;
class Torrent;

// What a client opens to show a torrent's data: a path under its `current_dir()`.

// whether a client offers to open `tor`'s data: the session's files are on this
// machine, and `tor` has its metadata
[[nodiscard]] bool can_open_path(Session const& session, Torrent const& tor) noexcept;

// The functions below return nullopt unless `can_open_path()`, or when `current_dir()` is missing or relative.

// what an `open_path()` subpath names
enum class PathKind : uint8_t {
    Folder,
    File, // a file the session doesn't have all of
    CompleteFile,
};

// `subpath`: one of the torrent's files or folders, as `TorrentFile::name` spells it.
// A complete file opens itself.
// Anything else opens the nearest existing folder, from its own up to `current_dir()`.
// A leading separator, `..` segment, or embedded NUL opens `current_dir()`.
[[nodiscard]] std::optional<std::string> open_path(
    Session const& session,
    Torrent const& tor,
    std::string_view subpath,
    PathKind kind);

// "Open Folder": a folder torrent's top folder, else `current_dir()`
[[nodiscard]] std::optional<std::string> open_folder_path(Session const& session, Torrent const& tor);

// whether `open_torrent_path()` aims at a file: a single-file torrent that has all its pieces
[[nodiscard]] bool opens_file(Torrent const& tor) noexcept;

// the torrent itself: its file when `opens_file()`, else as `open_folder_path()`
[[nodiscard]] std::optional<std::string> open_torrent_path(Session const& session, Torrent const& tor);

} // namespace tr::app
