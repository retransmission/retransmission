// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <libtransmission-app/torrent.h> // TorrentFile

#include <gtkmm/builder.h>
#include <gtkmm/scrolledwindow.h>

#include <glibmm/refptr.h>
#include <glibmm/ustring.h>

#include <memory>
#include <span>
#include <vector>

class Session;

namespace tr::app
{
class TorrentDetails;
} // namespace tr::app

class FileList : public Gtk::ScrolledWindow
{
public:
    FileList(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::ustring const& view_name,
        Glib::RefPtr<Session> const& core,
        tr::app::TorrentDetails* details); // the details dialog's, or nullptr to preview an add
    FileList(FileList&&) = delete;
    FileList(FileList const&) = delete;
    FileList& operator=(FileList&&) = delete;
    FileList& operator=(FileList const&) = delete;
    ~FileList() override;

    // Shows the files of the details dialog's one torrent as the session last sent them,
    // or none while it shows several. The dialog calls this whenever they may have changed;
    // until the session answers the user's edits, the list keeps showing them.
    void update();

    // Drops the rows, e.g. when the details dialog shows other torrents, so that
    // `update()` builds them anew rather than keep the rows of the torrent shown until now.
    void clear();

    // Shows the files of a torrent the session doesn't have yet, e.g. one an add dialog
    // asks about. Keeps the user's wanted and priority choices for `preview_files()`.
    void set_preview(std::vector<tr::app::TorrentFile> files);

    // the previewed files with the user's choices; empty unless previewing
    [[nodiscard]] std::span<tr::app::TorrentFile const> preview_files() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};
