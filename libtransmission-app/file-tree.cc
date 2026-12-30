// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstddef> // size_t
#include <iterator> // std::size()
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h> // fmt::join()

#include <libtransmission/types.h> // tr_file_index_t, tr_priority_t
#include <libtransmission/values.h>

#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/open-path.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/uniform-value.h"

namespace tr::app
{
namespace
{

// the nodes that `ids` name, as `uniform_value()` takes them
[[nodiscard]] auto nodes_of(std::vector<FileTree::Node> const& nodes, std::span<FileTree::Id const> const ids)
{
    return ids | std::views::transform([&nodes](FileTree::Id const id) { return &nodes.at(id); });
}

} // namespace

FileTree::FileTree()
    : nodes_(1U)
{
}

FileTree::FileTree(std::vector<TorrentFile> files)
    : files_{ std::move(files) }
    , nodes_(1U)
{
    nodes_.reserve(std::size(files_) + 1U);

    // a file's folders, by their parent and name; the names are views into `files_`
    auto folders = std::map<std::pair<Id, std::string_view>, Id>{};

    for (size_t i = 0, n = std::size(files_); i < n; ++i) {
        auto path = std::string_view{ files_[i].name };
        if (std::empty(path)) {
            continue;
        }

        auto parent = Root;
        for (auto slash = path.find('/'); slash != std::string_view::npos; slash = path.find('/')) {
            auto const name = path.substr(0, slash);
            path.remove_prefix(slash + 1U);

            auto const [iter, added] = folders.try_emplace({ parent, name }, Root);
            if (added) {
                iter->second = add_node(parent, std::string{ name }, std::nullopt);
            }
            parent = iter->second;
        }

        add_node(parent, std::string{ path }, static_cast<tr_file_index_t>(i));
    }

    roll_up();
}

FileTree::Id FileTree::add_node(Id const parent, std::string name, std::optional<tr_file_index_t> const file)
{
    auto const id = static_cast<Id>(std::size(nodes_));
    auto& siblings = nodes_[parent].children;
    auto const row = static_cast<uint32_t>(std::size(siblings));
    siblings.push_back(id);

    auto& node = nodes_.emplace_back();
    node.name = std::move(name);
    node.parent = parent;
    node.row = row;
    node.file = file;
    return id;
}

bool FileTree::has_rows_of(FileTree const& that) const noexcept
{
    return std::size(files_) == std::size(that.files_) &&
        std::ranges::equal(nodes_, that.nodes_, [](Node const& lhs, Node const& rhs) {
               return lhs.parent == rhs.parent && lhs.file == rhs.file;
           });
}

std::variant<FileTree::Changes, FileTree> FileTree::update(std::span<TorrentFile const> const files, bool const hold_choices)
{
    if (std::size(files) != std::size(files_)) {
        return FileTree{ { std::begin(files), std::end(files) } };
    }

    auto changes = Changes{};

    // a build places each row by its names alone, so new names in the same places keep every row
    if (!std::ranges::equal(files, files_, {}, &TorrentFile::name, &TorrentFile::name)) {
        auto fresh = FileTree{ { std::begin(files), std::end(files) } };
        if (!has_rows_of(fresh)) {
            return fresh;
        }

        for (size_t i = 0, n = std::size(files_); i < n; ++i) {
            files_[i].name = std::move(fresh.files_[i].name);
        }

        for (Id id = 0, n = static_cast<Id>(size()); id < n; ++id) {
            if (auto& name = fresh.nodes_[id].name; nodes_[id].name != name) {
                nodes_[id].name = std::move(name);
                changes.names.push_back(id);
            }
        }
    }

    for (size_t i = 0, n = std::size(files_); i < n; ++i) {
        auto& file = files_[i];
        auto const& next = files[i];
        file.size = next.size;
        file.have = next.have;
        file.index = next.index;

        if (!hold_choices) {
            file.wanted = next.wanted;
            file.priority = next.priority;
        }
    }

    changes.values = roll_up();
    return changes;
}

std::vector<FileTree::Id> FileTree::roll_up()
{
    auto changed = std::vector<Id>{};

    // a row's children come after it, so each folder's are done before it is
    for (auto id = static_cast<Id>(size()); id-- > Root;) {
        auto& node = nodes_[id];
        auto const old = std::tuple{ node.size, node.have, node.wanted, node.priority };

        if (node.file) {
            auto const& file = files_[*node.file];
            node.size = file.size;
            node.have = file.have;
            node.wanted = file.wanted;
            node.priority = file.priority;
        } else {
            auto const children = nodes_of(nodes_, node.children);
            node.wanted = uniform_value(children, &Node::wanted).value_or(std::nullopt);
            node.priority = uniform_value(children, &Node::priority).value_or(std::nullopt);

            node.size = 0U;
            node.have = 0U;
            for (auto const* const child : children) {
                // a folder's size already counts only its wanted files
                if (child->is_folder() || child->wanted == true) {
                    node.size += child->size;
                    node.have += child->have;
                }
            }
        }

        if (id != Root && old != std::tuple{ node.size, node.have, node.wanted, node.priority }) {
            changed.push_back(id);
        }
    }

    std::ranges::reverse(changed);
    return changed;
}

std::string FileTree::path(Id id) const
{
    auto names = std::vector<std::string_view>{};
    for (; id != Root; id = nodes_.at(id).parent) {
        names.emplace_back(nodes_[id].name);
    }

    return fmt::format("{}", fmt::join(names | std::views::reverse, "/"));
}

PathKind FileTree::path_kind(Id const id) const
{
    auto const& node = nodes_.at(id);

    if (node.is_folder()) {
        return PathKind::Folder;
    }

    auto const progress = node.progress();
    return progress && progress->is_complete() ? PathKind::CompleteFile : PathKind::File;
}

std::vector<tr_file_index_t> FileTree::files_under(std::span<Id const> const rows) const
{
    if (std::empty(rows)) {
        return {};
    }

    auto files = std::vector<tr_file_index_t>{};
    auto pending = std::vector<Id>{ std::begin(rows), std::end(rows) };
    auto visited = std::size(rows) > 1U ? std::vector<bool>(size()) : std::vector<bool>{};

    while (!std::empty(pending)) {
        auto const id = pending.back();
        pending.pop_back();

        if (id >= size()) {
            continue;
        }
        if (!std::empty(visited)) {
            if (visited[id]) {
                continue;
            }
            visited[id] = true;
        }

        auto const& node = nodes_[id];
        if (node.file) {
            files.push_back(*node.file);
        }

        pending.insert(std::end(pending), std::begin(node.children), std::end(node.children));
    }

    std::ranges::sort(files);
    return files;
}

std::optional<bool> FileTree::wanted_of(std::span<Id const> const rows) const
{
    return uniform_value(nodes_of(nodes_, rows), &Node::wanted).value_or(std::nullopt);
}

template<typename Val>
FileTree::Edit FileTree::set(std::span<tr_file_index_t const> const files, Val TorrentFile::* const member, Val const val)
{
    auto edit = Edit{};

    for (auto const file : files) {
        if (file < std::size(files_) && files_[file].*member != val) {
            files_[file].*member = val;
            edit.files.push_back(file);
        }
    }

    if (!std::empty(edit.files)) {
        edit.rows = roll_up();
    }

    return edit;
}

FileTree::Edit FileTree::set_wanted(std::span<tr_file_index_t const> const files, bool const wanted)
{
    return set(files, &TorrentFile::wanted, wanted);
}

FileTree::Edit FileTree::set_priority(std::span<tr_file_index_t const> const files, tr_priority_t const priority)
{
    return set(files, &TorrentFile::priority, priority);
}

FileTree::WantOnlyEdit FileTree::want_only(std::span<Id const> const rows)
{
    auto const target = files_under(rows);
    if (std::empty(target)) {
        return {};
    }

    auto edit = WantOnlyEdit{};
    auto cursor = size_t{};
    for (size_t i = 0, n = std::size(files_); i < n; ++i) {
        auto const file = static_cast<tr_file_index_t>(i);
        auto const want = cursor < std::size(target) && target[cursor] == file;
        if (want) {
            ++cursor;
        }

        if (files_[i].wanted != want) {
            files_[i].wanted = want;
            (want ? edit.wanted : edit.unwanted).push_back(file);
        }
    }

    if (!std::empty(edit.wanted) || !std::empty(edit.unwanted)) {
        edit.rows = roll_up();
    }

    return edit;
}

FileTree::Click FileTree::click(Id const row, std::span<Id const> const selection) const
{
    if (!has_row(row)) {
        return {};
    }

    auto const& node = nodes_[row];
    auto const is_selected = std::ranges::find(selection, row) != std::end(selection);
    return {
        .files = files_under(is_selected ? selection : std::span{ &row, 1U }),
        .wanted = toggled_wanted(node.wanted),
        .priority = next_priority(node.priority),
    };
}

} // namespace tr::app
