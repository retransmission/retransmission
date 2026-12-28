// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FileTreeModel.h"

#include <cstddef> // size_t
#include <iterator>
#include <optional>
#include <span>
#include <vector>

#include <QtCore/QAbstractItemModel>
#include <QtCore/QCoreApplication>

#include <libtransmission/types.h> // priorities

#include <libtransmission-app/file-tree-controller.h>
#include <libtransmission-app/file-tree.h>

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

FileTreeModel::FileTreeModel(tr::app::FileTreeController& files, QObject* const parent)
    : QAbstractItemModel{ parent }
    , files_{ &files }
    , about_to_reset_tag_{ files.about_to_reset.connect_scoped([this] { beginResetModel(); }) }
    , reset_tag_{ files.reset.connect_scoped(&FileTreeModel::onReset, this) }
    , changed_tag_{ files.changed.connect_scoped(&FileTreeModel::onChanged, this) }
    , destroyed_tag_{ files.destroyed.connect_scoped(&FileTreeModel::onDestroyed, this) }
{
    cacheNames();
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

    return createIndex(static_cast<int>(tree().node(id).row), column, quintptr{ id });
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

    auto const& node = tree().node(idOf(index));
    auto const column = index.column();

    switch (role) {
    case ProgressRole:
        if (auto const progress = node.progress(); progress) {
            return QVariant::fromValue(*progress);
        }
        break;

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
            if (role == SortRole) {
                return FileTree::progress_rank(node.progress());
            }

            if (auto const progress = node.progress(); progress) {
                return Formatter::percentToString(*progress);
            }
            break;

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
            return node.is_folder() ? icon_cache.folderIcon() : icon_cache.guessMimeIcon(names_[idOf(index)]);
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

    if (files_->can_rename() && index.column() == COL_NAME) {
        i |= Qt::ItemIsEditable;
    }

    if (index.column() == COL_WANTED) {
        i |= Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate;
    }

    return { i };
}

bool FileTreeModel::setData(QModelIndex const& index, QVariant const& value, int role)
{
    if (role == Qt::EditRole && index.isValid() && files_ != nullptr) {
        files_->rename(idOf(index), value.toString().toStdString());
    }

    return false; // the session's re-fetch relabels the row
}

QString FileTreeModel::columnTitle(int const column)
{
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
        return {};
    }
}

QVariant FileTreeModel::headerData(int const column, Qt::Orientation const orientation, int const role) const
{
    if (orientation == Qt::Horizontal && role == Qt::DisplayRole) {
        return columnTitle(column);
    }

    return {};
}

QModelIndex FileTreeModel::index(int row, int column, QModelIndex const& parent) const
{
    if (!hasIndex(row, column, parent)) {
        return {};
    }

    auto const& children = tree().node(idOf(parent)).children;
    return createIndex(row, column, quintptr{ children[static_cast<size_t>(row)] });
}

QModelIndex FileTreeModel::parent(QModelIndex const& child) const
{
    if (!child.isValid()) {
        return {};
    }

    return indexOf(tree().node(idOf(child)).parent, 0); // QAbstractItemModel::parent() wants col 0
}

int FileTreeModel::rowCount(QModelIndex const& parent) const
{
    if (files_ == nullptr || (parent.isValid() && parent.column() != 0)) {
        return 0;
    }

    return static_cast<int>(std::size(tree().node(idOf(parent)).children));
}

int FileTreeModel::columnCount(QModelIndex const& parent) const
{
    Q_UNUSED(parent)

    return NUM_COLUMNS;
}

void FileTreeModel::cacheNames()
{
    names_.clear();
    names_.reserve(tree().size());
    for (Id id = 0, n = static_cast<Id>(tree().size()); id < n; ++id) {
        names_.push_back(Utils::qstringFromUtf8(tree().node(id).name));
    }
}

void FileTreeModel::onReset()
{
    cacheNames();
    endResetModel();
}

void FileTreeModel::onChanged(tr::app::FileTree::Changes const& changes)
{
    for (auto const id : changes.names) {
        names_[id] = Utils::qstringFromUtf8(tree().node(id).name);
    }

    // a rename reaches the name column, which sorts the rows by default
    emitRowsChanged(changes.names, COL_NAME, COL_NAME);
    emitRowsChanged(changes.values, COL_SIZE, COL_PRIORITY);
}

void FileTreeModel::onDestroyed()
{
    beginResetModel();
    files_ = nullptr;
    names_.clear();
    endResetModel();
}

void FileTreeModel::emitRowsChanged(std::span<Id const> const ids, int const first_column, int const last_column)
{
    for (auto it = std::begin(ids), end = std::end(ids); it != end;) {
        auto const first = indexOf(*it, first_column);
        auto last = indexOf(*it, last_column);

        for (++it; it != end; ++it) {
            auto const next = indexOf(*it, last_column);
            if (next.row() != last.row() + 1 || next.parent() != last.parent()) {
                break;
            }
            last = next;
        }

        emit dataChanged(first, last);
    }
}
