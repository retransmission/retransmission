// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint>
#include <iterator> // std::size()
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <libtransmission/types.h> // tr_file_index_t, tr_priority_t
#include <libtransmission/values.h>

#include "libtransmission-app/open-path.h" // PathKind
#include "libtransmission-app/torrent.h" // TorrentFile

namespace tr::app
{

// A folder shows what the files below it add up to.
// Knows no widgets: a client's view maps its rows to these by `Id`.
class FileTree
{
public:
    // a row, valid until the tree is replaced; a row's Id is greater than its parent's
    using Id = uint32_t;

    // the parent of the top rows, which no view shows
    static constexpr Id Root = 0U;

    struct Node {
        std::string name;
        std::vector<Id> children;
        Id parent = Root;
        uint32_t row = 0U; // position in the parent's `children`
        std::optional<tr_file_index_t> file; // nullopt for a folder

        // a file's own; a folder's wanted files' total
        uint64_t size = 0U;
        uint64_t have = 0U;

        // a folder's are nullopt when the files below it disagree
        std::optional<bool> wanted;
        std::optional<tr_priority_t> priority;

        [[nodiscard]] constexpr bool is_folder() const noexcept
        {
            return !file;
        }

        // nullopt for a folder with no wanted files, which has nothing to download
        [[nodiscard]] constexpr std::optional<tr::Values::Percent> progress() const noexcept
        {
            if (is_folder() && wanted == false) {
                return {};
            }

            return tr::Values::Percent{ have, size };
        }
    };

    // the user's toggle of a row's wanted: a mixed folder becomes wanted
    [[nodiscard]] static constexpr bool toggled_wanted(std::optional<bool> const wanted) noexcept
    {
        return wanted != true;
    }

    // the user's step through a row's priority: normal, high, low, normal; mixed becomes normal
    [[nodiscard]] static constexpr tr_priority_t next_priority(std::optional<tr_priority_t> const priority) noexcept
    {
        if (priority == TR_PRI_NORMAL) {
            return TR_PRI_HIGH;
        }

        if (priority == TR_PRI_HIGH) {
            return TR_PRI_LOW;
        }

        return TR_PRI_NORMAL;
    }

    // sort keys for the wanted and priority columns:
    // unwanted, mixed, wanted; and low, normal, high, mixed
    [[nodiscard]] static constexpr int wanted_rank(std::optional<bool> const wanted) noexcept
    {
        if (!wanted) {
            return 1;
        }

        return *wanted ? 2 : 0;
    }

    [[nodiscard]] static constexpr int priority_rank(std::optional<tr_priority_t> const priority) noexcept
    {
        return priority ? *priority - TR_PRI_LOW : TR_PRI_HIGH - TR_PRI_LOW + 1;
    }

    // sort key for the progress column: none, then 0% to 100% in the 0.01% steps
    // that a `Percent` compares at, so equal keys display the same
    [[nodiscard]] static constexpr int progress_rank(std::optional<tr::Values::Percent> const progress) noexcept
    {
        return progress ? static_cast<int>(progress->ten_thousandths()) : -1;
    }

    // no files: `Root` alone
    FileTree();

    // a file without a name has no row: the session can send sizes before names
    explicit FileTree(std::vector<TorrentFile> files);

    // the rows an `update()` changed, each in Id order
    struct Changes {
        std::vector<Id> names; // relabeled
        std::vector<Id> values; // a new size, have, wanted or priority

        [[nodiscard]] bool empty() const noexcept
        {
            return std::empty(names) && std::empty(values);
        }
    };

    // Follows `files` in place, relabeling renamed rows and keeping every Id; when `files` needs other rows,
    // changes nothing and returns their tree. `hold_choices` keeps this tree's wanted and priority: unanswered
    // user edits.
    [[nodiscard]] std::variant<Changes, FileTree> update(std::span<TorrentFile const> files, bool hold_choices);

    // the files as shown, with the user's edits
    [[nodiscard]] constexpr std::vector<TorrentFile> const& files() const noexcept
    {
        return files_;
    }

    // how many rows there are, `Root` included
    [[nodiscard]] constexpr size_t size() const noexcept
    {
        return std::size(nodes_);
    }

    [[nodiscard]] Node const& node(Id const id) const
    {
        return nodes_.at(id);
    }

    // any row but `Root`
    [[nodiscard]] constexpr bool has_row(Id const id) const noexcept
    {
        return id != Root && id < size();
    }

    // '/'-joined from the top row down, as `TorrentFile::name` spells it
    [[nodiscard]] std::string path(Id id) const;

    [[nodiscard]] PathKind path_kind(Id id) const;

    // the files at or below `rows`, sorted, without repeats
    [[nodiscard]] std::vector<tr_file_index_t> files_under(std::span<Id const> rows) const;

    // nullopt when `rows` differ, or for no rows
    [[nodiscard]] std::optional<bool> wanted_of(std::span<Id const> rows) const;

    struct Edit {
        std::vector<tr_file_index_t> files; // the files that took the new value, for the session
        std::vector<Id> rows; // the rows whose shown values changed, in Id order
    };

    // The user's edits to `files`, shown before the session answers them.
    [[nodiscard]] Edit set_wanted(std::span<tr_file_index_t const> files, bool wanted);
    [[nodiscard]] Edit set_priority(std::span<tr_file_index_t const> files, tr_priority_t priority);

    struct WantOnlyEdit {
        std::vector<tr_file_index_t> wanted;
        std::vector<tr_file_index_t> unwanted;
        std::vector<Id> rows;
    };

    // Wants the files at or below `rows`, and no others; changes nothing if `rows` covers no files.
    [[nodiscard]] WantOnlyEdit want_only(std::span<Id const> rows);

    // what a click on a row's wanted check box or priority edits:
    // `files`, to the clicked row's next `wanted` or `priority`
    struct Click {
        std::vector<tr_file_index_t> files;
        bool wanted = false;
        tr_priority_t priority = TR_PRI_NORMAL;
    };

    // A click on `row` edits every row of `selection` if `row` is one of them, else `row` alone.
    // A row takes the files below it along. No files for a row the tree doesn't show.
    [[nodiscard]] Click click(Id row, std::span<Id const> selection) const;

private:
    Id add_node(Id parent, std::string name, std::optional<tr_file_index_t> file);

    // whether `that`'s rows are this tree's, under any names
    [[nodiscard]] bool has_rows_of(FileTree const& that) const noexcept;

    template<typename Val>
    [[nodiscard]] Edit set(std::span<tr_file_index_t const> files, Val TorrentFile::* member, Val val);

    // recomputes every folder from `files_`; returns the rows whose values changed
    std::vector<Id> roll_up();

    std::vector<TorrentFile> files_;
    std::vector<Node> nodes_;
};

} // namespace tr::app
