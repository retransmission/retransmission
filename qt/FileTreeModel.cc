// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FileTreeModel.h"

#include <algorithm>
#include <cstddef> // size_t
#include <iterator>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <small/map.hpp>

#include <QtCore/QAbstractItemModel>
#include <QtCore/QCoreApplication>

#include <libtransmission/types.h> // priorities

#include <libtransmission-app/file-tree.h>
#include <libtransmission-app/torrent.h>

#include "Formatter.h"
#include "IconCache.h"
#include "Utils.h"

using tr::app::FileTree;

namespace
{

[[nodiscard]] Qt::CheckState checkState(std::optional<bool> const wanted) noexcept
{
    if (!wanted) {
        return Qt::PartiallyChecked;
    }

    return *wanted ? Qt::Checked : Qt::Unchecked;
}

} // namespace

FileTreeModel::FileTreeModel(QObject* parent, bool is_editable)
    : QAbstractItemModel{ parent }
    , is_editable_{ is_editable }
{
}

void FileTreeModel::setEditable(bool is_editable)
{
    is_editable_ = is_editable;
}

FileTreeModel::Id FileTreeModel::idOf(QModelIndex const& index) noexcept
{
    return index.isValid() ? static_cast<Id>(index.internalId()) : FileTree::Root;
}

QModelIndex FileTreeModel::indexOf(Id const id, int const column) const
{
    if (id == FileTree::Root) {
        return {};
    }

    return createIndex(static_cast<int>(tree_.node(id).row), column, quintptr{ id });
}

QString FileTreeModel::priorityString(std::optional<tr_priority_t> const priority)
{
    // these strings' translations are in the "FileTreeItem" context
    if (priority == TR_PRI_LOW) {
        return QCoreApplication::translate("FileTreeItem", "Low");
    }

    if (priority == TR_PRI_NORMAL) {
        return QCoreApplication::translate("FileTreeItem", "Normal");
    }

    if (priority == TR_PRI_HIGH) {
        return QCoreApplication::translate("FileTreeItem", "High");
    }

    return QCoreApplication::translate("FileTreeItem", "Mixed");
}

QVariant FileTreeModel::data(QModelIndex const& index, int role) const
{
    if (!index.isValid()) {
        return {};
    }

    auto const& node = tree_.node(idOf(index));
    auto const column = index.column();

    switch (role) {
    case ProgressRole:
        return QVariant::fromValue(node.progress());

    case Qt::ToolTipRole:
    case Qt::EditRole:
        if (column == COL_NAME) {
            return names_[idOf(index)];
        }
        break;

    case Qt::TextAlignmentRole:
        if (column == COL_SIZE) {
            return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
        }
        break;

    case Qt::DisplayRole:
    case SortRole:
        switch (column) {
        case COL_NAME:
            return names_[idOf(index)];

        case COL_SIZE:
            return role == Qt::DisplayRole ? QVariant{ Formatter::storageToString(node.size) } :
                                             QVariant{ quint64{ node.size } };

        case COL_PROGRESS:
            return role == Qt::DisplayRole ? QVariant{ Formatter::percentToString(node.progress()) } :
                                             QVariant{ node.progress().to_fraction() };

        case COL_WANTED:
            return role == Qt::DisplayRole ? checkState(node.wanted) : FileTree::wanted_rank(node.wanted);

        case COL_PRIORITY:
            return role == Qt::DisplayRole ? QVariant{ priorityString(node.priority) } :
                                             QVariant{ FileTree::priority_rank(node.priority) };

        default:
            break;
        }
        break;

    case Qt::DecorationRole:
        if (column == COL_NAME) {
            auto const& icon_cache = IconCache::get();
            return node.is_folder() ? icon_cache.folderIcon() :
                                      icon_cache.guessMimeIcon(names_[idOf(index)], icon_cache.fileIcon());
        }
        break;

    default:
        break;
    }

    return {};
}

Qt::ItemFlags FileTreeModel::flags(QModelIndex const& index) const
{
    if (!index.isValid()) {
        return {};
    }

    int i(Qt::ItemIsSelectable | Qt::ItemIsEnabled);

    if (is_editable_ && index.column() == COL_NAME) {
        i |= Qt::ItemIsEditable;
    }

    if (index.column() == COL_WANTED) {
        i |= Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate;
    }

    return { i };
}

bool FileTreeModel::setData(QModelIndex const& index, QVariant const& value, int role)
{
    if (role == Qt::EditRole && index.isValid()) {
        emit pathEdited(Utils::qstringFromUtf8(tree_.path(idOf(index))), value.toString());
    }

    return false; // don't update the view until the session confirms the change
}

QVariant FileTreeModel::headerData(int column, Qt::Orientation orientation, int role) const
{
    if (orientation == Qt::Horizontal && role == Qt::DisplayRole) {
        switch (column) {
        case COL_NAME:
            return tr("Name");

        case COL_SIZE:
            return tr("Size");

        case COL_PROGRESS:
            return tr("Progress");

        case COL_WANTED:
            return tr("Download");

        case COL_PRIORITY:
            return tr("Priority");

        default:
            break;
        }
    }

    return {};
}

QModelIndex FileTreeModel::index(int row, int column, QModelIndex const& parent) const
{
    if (!hasIndex(row, column, parent)) {
        return {};
    }

    auto const& children = tree_.node(idOf(parent)).children;
    return createIndex(row, column, quintptr{ children[static_cast<size_t>(row)] });
}

QModelIndex FileTreeModel::parent(QModelIndex const& child) const
{
    if (!child.isValid()) {
        return {};
    }

    return indexOf(tree_.node(idOf(child)).parent, 0); // QAbstractItemModel::parent() wants col 0
}

int FileTreeModel::rowCount(QModelIndex const& parent) const
{
    if (parent.isValid() && parent.column() != 0) {
        return 0;
    }

    return static_cast<int>(std::size(tree_.node(idOf(parent)).children));
}

int FileTreeModel::columnCount(QModelIndex const& parent) const
{
    Q_UNUSED(parent)

    return NUM_COLUMNS;
}

void FileTreeModel::clear()
{
    reset(FileTree{});
}

void FileTreeModel::update(std::span<tr::app::TorrentFile const> const files, bool const hold_choices)
{
    if (auto const changes = tree_.update(files, hold_choices); changes) {
        for (auto const id : changes->names) {
            names_[id] = Utils::qstringFromUtf8(tree_.node(id).name);
        }

        // a rename reaches the name column, which sorts the rows by default
        emitRowsChanged(changes->names, COL_NAME, COL_NAME);
        emitRowsChanged(changes->values, COL_SIZE, COL_PRIORITY);
        return;
    }

    reset(FileTree{ { std::begin(files), std::end(files) } });
}

void FileTreeModel::reset(FileTree tree)
{
    beginResetModel();

    tree_ = std::move(tree);

    names_.clear();
    names_.reserve(tree_.size());
    for (Id id = 0, n = static_cast<Id>(tree_.size()); id < n; ++id) {
        names_.push_back(Utils::qstringFromUtf8(tree_.node(id).name));
    }

    endResetModel();
}

void FileTreeModel::emitRowsChanged(std::span<Id const> const ids, int const first_column, int const last_column)
{
    for (auto const id : ids) {
        emit dataChanged(indexOf(id, first_column), indexOf(id, last_column));
    }
}

std::vector<FileTreeModel::Id> FileTreeModel::idsOf(QModelIndexList const& indices)
{
    auto ids = std::vector<Id>{};
    ids.reserve(static_cast<size_t>(indices.size()));
    for (auto const& index : indices) {
        if (index.isValid()) {
            ids.push_back(idOf(index));
        }
    }
    return ids;
}

std::vector<tr_file_index_t> FileTreeModel::filesUnder(QModelIndexList const& indices) const
{
    return tree_.files_under(idsOf(indices));
}

std::vector<FileTreeModel::Id> FileTreeModel::topmost(QModelIndexList const& indices) const
{
    auto ids = idsOf(indices);
    std::ranges::sort(ids);

    auto const has_listed_ancestor = [this, &ids](Id id) {
        while (id != FileTree::Root) {
            id = tree_.node(id).parent;
            if (std::ranges::binary_search(ids, id)) {
                return true;
            }
        }
        return false;
    };

    auto topmost = std::vector<Id>{};
    for (auto const id : ids) {
        if (!has_listed_ancestor(id)) {
            topmost.push_back(id);
        }
    }
    return topmost;
}

void FileTreeModel::twiddleWanted(QModelIndexList const& indices)
{
    auto rows = small::max_size_map<bool, std::vector<Id>, 2U>{};
    for (auto const id : topmost(indices)) {
        rows[FileTree::toggled_wanted(tree_.node(id).wanted)].push_back(id);
    }

    for (auto const& [wanted, ids] : rows) {
        setWanted(tree_.files_under(ids), wanted);
    }
}

void FileTreeModel::twiddlePriority(QModelIndexList const& indices)
{
    auto rows = small::max_size_map<tr_priority_t, std::vector<Id>, 3U>{};
    for (auto const id : topmost(indices)) {
        rows[FileTree::next_priority(tree_.node(id).priority)].push_back(id);
    }

    for (auto const& [priority, ids] : rows) {
        setPriority(tree_.files_under(ids), priority);
    }
}

void FileTreeModel::setWanted(std::vector<tr_file_index_t> const& files, bool const wanted)
{
    if (auto const edit = tree_.set_wanted(files, wanted); !std::empty(edit.files)) {
        emitRowsChanged(edit.rows, COL_SIZE, COL_PRIORITY);
        emit wantedChanged(edit.files, wanted);
    }
}

void FileTreeModel::setPriority(std::vector<tr_file_index_t> const& files, tr_priority_t const priority)
{
    if (auto const edit = tree_.set_priority(files, priority); !std::empty(edit.files)) {
        emitRowsChanged(edit.rows, COL_SIZE, COL_PRIORITY);
        emit priorityChanged(edit.files, priority);
    }
}
