// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include <sigslot/signal.hpp>

#include <libtransmission/quark.h>
#include <libtransmission/transmission.h> // tr_torrent_id_t
#include <libtransmission/types.h> // tr_priority_t

#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/torrent.h" // TorrentFile

namespace tr::app
{

class Session;
class TorrentDetails;

// What a file list shows, and where the user's edits to it go: the files of a details
// dialog's one torrent, sent to the session, or of a torrent that an add dialog previews,
// kept for the add. Knows no widgets: a view reads `tree()`, rebuilds its rows on `reset`,
// redraws the rows that `changed` names, and lets go of this on `destroyed`. No slot may
// destroy this object.
class FileTreeController
{
public:
    using Id = FileTree::Id;

    // A preview's: shows `set_preview()`'s files, and keeps the user's edits in `files()`.
    FileTreeController() = default;

    // A details dialog's: shows the files of `details.single_torrent()`, or none, and sends
    // the user's edits to it. While `details.edits_pending(DetailsPart::Files)`, keeps showing them.
    // Follows `details` only while it shows `DetailsPart::Files`.
    // `details` owns this, and tells it when its torrents change.
    FileTreeController(Session& session, TorrentDetails& details) noexcept;

    ~FileTreeController();
    FileTreeController(FileTreeController&&) = delete;
    FileTreeController(FileTreeController const&) = delete;
    FileTreeController& operator=(FileTreeController&&) = delete;
    FileTreeController& operator=(FileTreeController const&) = delete;

    [[nodiscard]] constexpr FileTree const& tree() const noexcept
    {
        return tree_;
    }

    // the files as shown, with the user's edits
    [[nodiscard]] constexpr std::vector<TorrentFile> const& files() const noexcept
    {
        return tree_.files();
    }

    // A preview's: shows `files`, a torrent's that the session doesn't have yet.
    void set_preview(std::vector<TorrentFile> files);

    // A preview has neither: its names are the torrent's own, and it has no data yet.
    [[nodiscard]] constexpr bool can_rename() const noexcept
    {
        return details_ != nullptr;
    }

    [[nodiscard]] constexpr bool shows_progress() const noexcept
    {
        return details_ != nullptr;
    }

    // whether `open_path()` may name a row's data: see `tr::app::can_open_path()`
    [[nodiscard]] bool can_open() const noexcept;

    // the path that opening `row` shows: see `tr::app::open_path()`
    [[nodiscard]] std::optional<std::string> open_path(Id row) const;

    // Renames `row`'s file or folder to `new_name`. The session's re-fetch relabels the row,
    // or the session reports a failure.
    void rename(Id row, std::string new_name);

    // A click on `row`'s wanted check box or priority: see `FileTree::click()`.
    void wanted_click(Id row, std::span<Id const> selection);
    void priority_click(Id row, std::span<Id const> selection);

    // Gives every file at or below `rows` `wanted` or `priority`.
    void set_wanted(std::span<Id const> rows, bool wanted);
    void set_priority(std::span<Id const> rows, tr_priority_t priority);

    // Wants the files at or below `rows`, and no others.
    void want_only(std::span<Id const> rows);

    // Fire before and after `tree()` is replaced, which makes every Id stale.
    sigslot::signal<> about_to_reset;
    sigslot::signal<> reset;

    // the rows that changed in place: the session's new values, or the user's edits
    sigslot::signal<FileTree::Changes const&> changed;

    // Fires from the destructor. A view can outlive its controller: a dialog's widgets
    // go after the dialog's members, and may still be handling events, e.g. a rename's.
    sigslot::signal<> destroyed;

private:
    friend class TorrentDetails;

    // Unless the Files part is hidden, shows the files of `details_`'s one torrent: a new tree
    // for another torrent, else their new names and values.
    void follow();

    void replace(FileTree tree);

    // gives `files` `wanted`, and sends that to the session
    void edit_wanted(std::vector<tr_file_index_t> const& files, bool wanted);
    void edit_priority(std::vector<tr_file_index_t> const& files, tr_priority_t priority);

    // sends `edit` to the session as `key`'s files, then fires `changed`
    void send(FileTree::Edit edit, tr_quark key);

    // the details dialog's one torrent; nullptr unless it shows exactly one, or in a preview
    [[nodiscard]] Torrent const* torrent() const noexcept;

    Session* const session_ = nullptr;
    TorrentDetails* const details_ = nullptr;

    // the torrent whose files `tree_` shows
    std::optional<tr_torrent_id_t> torrent_id_;

    FileTree tree_;
};

} // namespace tr::app
