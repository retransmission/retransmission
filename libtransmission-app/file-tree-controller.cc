// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/file-tree-controller.h"

#include <algorithm>
#include <cstddef> // size_t
#include <iterator> // std::size()
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <libtransmission/quark.h>
#include <libtransmission/serializer.h>
#include <libtransmission/types.h> // tr_file_index_t, tr_priority_t
#include <libtransmission/variant.h>

#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/open-path.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-details.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

namespace
{

// the `torrent_set` key for the files to give `priority`
[[nodiscard]] constexpr tr_quark priority_key(tr_priority_t const priority) noexcept
{
    switch (priority) {
    case TR_PRI_LOW:
        return TR_KEY_priority_low;
    case TR_PRI_HIGH:
        return TR_KEY_priority_high;
    default:
        return TR_KEY_priority_normal;
    }
}

} // namespace

FileTreeController::FileTreeController(Session& session, TorrentDetails& details) noexcept
    : session_{ &session }
    , details_{ &details }
{
}

FileTreeController::~FileTreeController()
{
    destroyed();
}

Torrent const* FileTreeController::torrent() const noexcept
{
    return details_ != nullptr ? details_->single_torrent() : nullptr;
}

void FileTreeController::set_preview(std::vector<TorrentFile> files)
{
    replace(FileTree{ std::move(files) });
}

void FileTreeController::follow()
{
    auto const* const tor = torrent();
    auto const id = tor != nullptr ? std::optional{ tor->id() } : std::nullopt;
    auto const files = tor != nullptr ? std::span{ tor->files() } : std::span<TorrentFile const>{};

    // rows follow their files by position, which only holds within one torrent
    if (id != torrent_id_) {
        torrent_id_ = id;
        replace(FileTree{ { std::begin(files), std::end(files) } });
        return;
    }

    auto update = tree_.update(files, details_->edits_pending(DetailsPart::Files));
    if (auto* const fresh = std::get_if<FileTree>(&update); fresh != nullptr) {
        replace(std::move(*fresh));
        return;
    }

    if (auto const& changes = std::get<FileTree::Changes>(update); !changes.empty()) {
        changed(changes);
    }
}

void FileTreeController::replace(FileTree tree)
{
    about_to_reset();
    tree_ = std::move(tree);
    reset();
}

bool FileTreeController::can_open() const noexcept
{
    auto const* const tor = torrent();
    return tor != nullptr && can_open_path(*session_, *tor);
}

std::optional<std::string> FileTreeController::open_path(Id const row) const
{
    auto const* const tor = torrent();
    if (tor == nullptr || !tree_.has_row(row)) {
        return {};
    }

    return tr::app::open_path(*session_, *tor, tree_.path(row), tree_.path_kind(row));
}

void FileTreeController::rename(Id const row, std::string new_name)
{
    auto const* const tor = torrent();
    if (tor == nullptr || !tree_.has_row(row)) {
        return;
    }

    session_->rename_torrent_path({ tor->id() }, tree_.path(row), std::move(new_name));
}

void FileTreeController::wanted_click(Id const row, std::span<Id const> const selection)
{
    auto const click = tree_.click(row, selection);
    edit_wanted(click.files, click.wanted);
}

void FileTreeController::priority_click(Id const row, std::span<Id const> const selection)
{
    auto const click = tree_.click(row, selection);
    edit_priority(click.files, click.priority);
}

void FileTreeController::set_wanted(std::span<Id const> const rows, bool const wanted)
{
    edit_wanted(tree_.files_under(rows), wanted);
}

void FileTreeController::set_priority(std::span<Id const> const rows, tr_priority_t const priority)
{
    edit_priority(tree_.files_under(rows), priority);
}

void FileTreeController::want_only(std::span<Id const> const rows)
{
    auto edit = tree_.want_only(rows);
    if (std::empty(edit.wanted) && std::empty(edit.unwanted)) {
        return;
    }

    if (details_ != nullptr) {
        // no entry for an empty list, which the session reads as every file
        auto const params_of = [](tr_quark const key, std::vector<tr_file_index_t> const& files) {
            auto params = tr_variant::Map{ 2U };
            if (!std::empty(files)) {
                params.insert_or_assign(key, tr::serializer::to_variant(files));
            }
            return params;
        };
        auto wanted = params_of(TR_KEY_files_wanted, edit.wanted);
        auto unwanted = params_of(TR_KEY_files_unwanted, edit.unwanted);

        // Wanted files first: a torrent that wants nothing for a moment counts as complete.
        if (std::empty(wanted)) {
            details_->set_torrents(std::move(unwanted), DetailsPart::Files);
        } else {
            details_->set_torrents(std::move(wanted), DetailsPart::Files, std::move(unwanted));
        }
    }

    changed(FileTree::Changes{ .names = {}, .values = std::move(edit.rows) });
}

void FileTreeController::edit_wanted(std::vector<tr_file_index_t> const& files, bool const wanted)
{
    send(tree_.set_wanted(files, wanted), wanted ? TR_KEY_files_wanted : TR_KEY_files_unwanted);
}

void FileTreeController::edit_priority(std::vector<tr_file_index_t> const& files, tr_priority_t const priority)
{
    send(tree_.set_priority(files, priority), priority_key(priority));
}

void FileTreeController::send(FileTree::Edit edit, tr_quark const key)
{
    // the session reads an empty list as every file
    if (std::empty(edit.files)) {
        return;
    }

    if (details_ != nullptr) {
        details_->set_torrents(key, edit.files, DetailsPart::Files);
    }

    changed(FileTree::Changes{ .names = {}, .values = std::move(edit.rows) });
}

} // namespace tr::app
