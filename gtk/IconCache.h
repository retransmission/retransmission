/*
 * icons.[ch] written by Paolo Bacchilega, who writes:
 * "There is no problem for me, you can license
 * my code under whatever licence you wish :)"
 *
 */

#pragma once

#include "GtkCompat.h"

#include <giomm/icon.h>

#include <glibmm/refptr.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gdkmm/paintable.h>
#endif

#include <string_view>

inline auto constexpr DirectoryMimeType = std::string_view{ "folder" };

using TorrentIconType = IF_GTKMM4(Gdk::Paintable, Gio::Icon);

[[nodiscard]] Glib::RefPtr<Gio::Icon> gtr_get_mime_type_icon(std::string_view mime_type);

// the icon for a torrent with no metadata yet; when `has_error`, it carries the error emblem
[[nodiscard]] Glib::RefPtr<TorrentIconType> gtr_get_magnet_icon(bool has_error);

// the icon for a torrent mostly of `mime_type`; when `is_folder`, a folder is drawn behind it
// so the row shows both what the torrent holds and that it lands in a directory;
// when `has_error`, it carries the error emblem
[[nodiscard]] Glib::RefPtr<TorrentIconType> gtr_get_torrent_icon(std::string_view mime_type, bool is_folder, bool has_error);
