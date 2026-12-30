// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libtransmission/types.h" // tr_priority_t

struct tr_torrent_metainfo;

namespace tr::app
{
struct TorrentFile;

struct AddData {
    enum class Type : uint8_t {
        None, // not something that can be added
        Magnet, // `source` is the link
        Url, // `source` is the link, which the session will fetch
        // `source` is a local file's absolute path, and `metainfo` its contents, or empty
        // if it's no .torrent: it stays a `File` so that adding it reports the failure
        File,
        Metainfo, // `metainfo` is a .torrent's contents; `source` is any URL they came from
    };

    AddData() = default;

    // a URL, a magnet link, a local file's path or `file://` URI, or base64'd metainfo; else `Type::None`
    explicit AddData(std::string_view key);

    // Only the two forms interop-names.h defines for AddMetainfo: a link as itself, or a torrent
    // file's contents base64'd. Anything else is `Type::None`, including a bare path: the constructor
    // would resolve it against this process's working directory and read whatever it found there.
    // The sender named that file but does not share it, and across a bus need not even own it.
    [[nodiscard]] static AddData from_wire_metainfo(std::string_view metainfo);

    // one add per trimmed line, e.g. of dropped or pasted text; lines it can't classify are left out
    [[nodiscard]] static std::vector<AddData> from_text(std::string_view text);

    // The primary selection's text if it names an add, else the clipboard's; trimmed.
    // A path names one only if it is a readable torrent file's.
    [[nodiscard]] static AddData from_clipboard(std::string_view selection, std::string_view clipboard);

    [[nodiscard]] std::string readable_name() const;
    [[nodiscard]] std::string readable_short_name() const;

    // a magnet link's name and hash, or a .torrent's contents; nullptr for a URL or a non-torrent
    [[nodiscard]] tr_torrent_metainfo const* parsed() const;

    void set_metainfo(std::string contents, tr_torrent_metainfo parsed);

    // all wanted, normal priority, nothing downloaded; empty where `parsed()` can't name them
    [[nodiscard]] std::vector<TorrentFile> files() const;

    Type type = Type::None;
    std::string source;
    std::string metainfo;

    // A local .torrent, once added: trashed if `trash_source`, else renamed to `<name>.added`
    // if `from_watch_dir`, so the watch dir won't offer it again, else kept.
    bool trash_source = false;
    bool from_watch_dir = false;

private:
    mutable std::shared_ptr<tr_torrent_metainfo const> parsed_;
};

class Prefs;

// where the open dialog last picked a file, if that folder still exists, else empty for the toolkit's default
[[nodiscard]] std::string open_dialog_dir(Prefs const& prefs);

// the folder of `first_file`, not the dialog's: with the XDG portal, the dialog reports the folder it started in.
// An empty `first_file`, a file with no local path, changes nothing.
void remember_open_dialog_dir(Prefs& prefs, std::string_view first_file);

// whatever is left unset gets the session's default
struct AddOptions {
    std::string download_dir;
    std::optional<bool> paused;
    std::optional<tr_priority_t> bandwidth_priority;

    // file indices
    std::vector<int> files_unwanted;
    std::vector<int> priority_low;
    std::vector<int> priority_high;

    void set_file_choices(std::span<TorrentFile const> files);
};

} // namespace tr::app
