// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include "libtransmission/quark.h"

#include "libtransmission-app/torrent.h"

namespace tr::app
{

// A torrent's icon shows its likeliest mime type, over a folder if it `is_folder()`.
// Until the torrent has its metadata there are no files to name a type, so it shows a magnet.
// A file count can't stand in for this: sessions older than 4.0 don't send `file_count`.
[[nodiscard]] inline bool shows_magnet_icon(Torrent const& tor) noexcept
{
    return !tor.has_metadata();
}

// the fields a torrent's icon reads
inline constexpr auto TorrentIconFields = Torrent::metadata_percent_complete_fields() |
    Torrent::is_folder_fields() |
    Torrent::fields<TR_KEY_primary_mime_type>();

// A multifile torrent's icon stacks a folder behind the mime type icon.
// These live here so that the gtk and qt clients draw the same composite.
//
// The mime type is the more important of the two, so it shifts down and right as
// far as it can and still fit; that offset is what leaves the folder's top and
// left edges showing. The folder is sized only to lengthen the edges it shows.
inline auto constexpr FolderIconScale = 0.6;
inline auto constexpr MimeIconScale = 0.9;
inline auto constexpr MimeIconOffset = 1.0 - MimeIconScale;

} // namespace tr::app
