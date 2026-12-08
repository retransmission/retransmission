// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FileTreeView.h"

#include <algorithm>
#include <cassert>
#include <cstddef> // size_t
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <QtCore/QSortFilterProxyModel>

#include <QtGui/QMouseEvent>
#include <QtGui/QResizeEvent>

#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>

#include <libtransmission/types.h> // priorities

#include <libtransmission-app/file-tree.h>
#include <libtransmission-app/open-path.h>

#include "FileTreeDelegate.h"
#include "FileTreeModel.h"
#include "QtCompat.h"
#include "Utils.h"

using namespace tr::Values;

FileTreeView::FileTreeView(QWidget* parent, bool is_editable)
    : QTreeView{ parent }
    , model_{ new FileTreeModel{ this, is_editable } }
    , proxy_{ new QSortFilterProxyModel{ this } }
    , delegate_{ new FileTreeDelegate{ this } }
{
    proxy_->setSourceModel(model_);
    proxy_->setSortRole(FileTreeModel::SortRole);
    proxy_->setSortCaseSensitivity(Qt::CaseInsensitive);

    setModel(proxy_);
    setItemDelegate(delegate_);
    sortByColumn(FileTreeModel::COL_NAME, Qt::AscendingOrder);

    connect(this, &QAbstractItemView::clicked, this, &FileTreeView::onClicked);

    connect(model_, &FileTreeModel::pathEdited, this, &FileTreeView::pathEdited);
    connect(model_, &FileTreeModel::priorityChanged, this, &FileTreeView::priorityChanged);
    connect(model_, &FileTreeModel::wantedChanged, this, &FileTreeView::wantedChanged);
}

void FileTreeView::onClicked(QModelIndex const& proxy_index)
{
    QModelIndex const model_index = proxy_->mapToSource(proxy_index);

    if (model_index.column() == FileTreeModel::COL_WANTED) {
        model_->twiddleWanted(QModelIndexList{} << model_index);
    } else if (model_index.column() == FileTreeModel::COL_PRIORITY) {
        model_->twiddlePriority(QModelIndexList{} << model_index);
    }
}

void FileTreeView::resizeEvent(QResizeEvent* event)
{
    QTreeView::resizeEvent(event);

    // this is kind of a hack to get the last four columns be the
    // right size, and to have the filename column use whatever
    // space is left over...

    int left = event->size().width() - 1;

    for (int column = 0; column < FileTreeModel::NUM_COLUMNS; ++column) {
        if (column == FileTreeModel::COL_NAME) {
            continue;
        }

        int min_width = 0;

        QStringList item_texts;

        switch (column) {
        case FileTreeModel::COL_SIZE:
            item_texts << QString::fromStdString(Memory{ 999.9, Memory::Units::Bytes }.to_string())
                       << QString::fromStdString(Memory{ 999.9, Memory::Units::KBytes }.to_string())
                       << QString::fromStdString(Memory{ 999.9, Memory::Units::MBytes }.to_string())
                       << QString::fromStdString(Memory{ 999.9, Memory::Units::GBytes }.to_string())
                       << QString::fromStdString(Memory{ 999.9, Memory::Units::TBytes }.to_string());
            break;

        case FileTreeModel::COL_PROGRESS:
            item_texts << QStringLiteral("  100%  ");
            break;

        case FileTreeModel::COL_WANTED:
            min_width = 20;
            break;

        case FileTreeModel::COL_PRIORITY:
            for (
                auto const priority : { std::optional{ TR_PRI_LOW },
                                        std::optional{ TR_PRI_NORMAL },
                                        std::optional{ TR_PRI_HIGH },
                                        std::optional<tr_priority_t>{} }) {
                item_texts << FileTreeModel::priorityString(priority);
            }
            break;

        default:
            break;
        }

        int item_width = 0;

        for (QString const& item_text : item_texts) {
            item_width = std::max(item_width, Utils::measureViewItem(this, item_text));
        }

        QString const header_text = model_->headerData(column, Qt::Horizontal).toString();
        int const header_width = Utils::measureHeaderItem(this->header(), header_text);

        int const width = std::max({ min_width, item_width, header_width });
        setColumnWidth(column, width);

        left -= width;
    }

    setColumnWidth(FileTreeModel::COL_NAME, std::max(left, 0));
}

void FileTreeView::keyPressEvent(QKeyEvent* event)
{
    if ((state() != EditingState) && (event->key() == Qt::Key_Space)) {
        // handle using the keyboard to toggle the
        // wanted/unwanted state or the file priority

        Qt::KeyboardModifiers const modifiers = event->modifiers();

        if (modifiers == Qt::NoModifier) {
            model_->twiddleWanted(selectedSourceRows());
            return;
        }

        if (modifiers == Qt::ShiftModifier) {
            model_->twiddlePriority(selectedSourceRows());
            return;
        }
    }

    QTreeView::keyPressEvent(event);
}

void FileTreeView::mouseDoubleClickEvent(QMouseEvent* event)
{
    auto const index = indexAt(IF_QT6(event->position().toPoint(), event->pos()));
    if (!index.isValid() || index.column() == FileTreeModel::COL_WANTED || index.column() == FileTreeModel::COL_PRIORITY) {
        return;
    }

    // a file opens; a folder does what the tree view does
    auto const id = FileTreeModel::idOf(proxy_->mapToSource(index));
    if (!is_openable_ || model_->tree().node(id).is_folder()) {
        QTreeView::mouseDoubleClickEvent(event);
        return;
    }

    openItem(id);
}

void FileTreeView::contextMenuEvent(QContextMenuEvent* event)
{
    if (auto const root_index = model_->index(0, 0); !root_index.isValid()) {
        return;
    }

    if (context_menu_ == nullptr) {
        initContextMenu();
    }

    context_menu_->popup(event->globalPos());
}

void FileTreeView::update(std::span<tr::app::TorrentFile const> const files, bool const hold_choices)
{
    bool const model_was_empty = proxy_->rowCount() == 0;

    model_->update(files, hold_choices);

    if (model_was_empty) {
        expand(proxy_->index(0, 0));
    }

    proxy_->sort(header()->sortIndicatorSection(), header()->sortIndicatorOrder());
}

void FileTreeView::clear()
{
    model_->clear();
}

void FileTreeView::setEditable(bool editable)
{
    model_->setEditable(editable);
}

void FileTreeView::setOpenable(bool const openable)
{
    is_openable_ = openable;
}

std::vector<tr::app::TorrentFile> const& FileTreeView::files() const noexcept
{
    return model_->tree().files();
}

bool FileTreeView::edit(QModelIndex const& index, EditTrigger trigger, QEvent* event)
{
    if (selectionModel()->selectedRows().size() != 1) {
        return false;
    }

    QModelIndex const name_index = index.sibling(index.row(), FileTreeModel::COL_NAME);

    if (editTriggers().testFlag(trigger)) {
        selectionModel()->setCurrentIndex(name_index, QItemSelectionModel::NoUpdate);
    }

    return QTreeView::edit(name_index, trigger, event);
}

void FileTreeView::checkSelectedItems()
{
    model_->setWanted(model_->filesUnder(selectedSourceRows()), true);
}

void FileTreeView::uncheckSelectedItems()
{
    model_->setWanted(model_->filesUnder(selectedSourceRows()), false);
}

void FileTreeView::onlyCheckSelectedItems()
{
    auto const wanted = model_->filesUnder(selectedSourceRows());
    if (std::empty(wanted)) {
        return;
    }

    auto unwanted = std::vector<tr_file_index_t>{};
    for (size_t i = 0, n = std::size(files()); i < n; ++i) {
        if (auto const file = static_cast<tr_file_index_t>(i); !std::ranges::binary_search(wanted, file)) {
            unwanted.push_back(file);
        }
    }

    model_->setWanted(wanted, true);
    model_->setWanted(unwanted, false);
}

void FileTreeView::openSelectedItem()
{
    if (auto const index = proxy_->mapToSource(currentIndex()); index.isValid()) {
        openItem(FileTreeModel::idOf(index));
    }
}

void FileTreeView::openItem(tr::app::FileTree::Id const id)
{
    auto const& tree = model_->tree();
    emit openRequested(tree.path(id), tree.path_kind(id));
}

void FileTreeView::renameSelectedItem()
{
    QTreeView::edit(currentIndex());
}

void FileTreeView::refreshContextMenuActionsSensitivity()
{
    assert(context_menu_ != nullptr);

    auto const selected_rows = FileTreeModel::idsOf(selectedSourceRows());
    auto const wanted = model_->tree().wanted_of(selected_rows);

    bool const have_selection = !std::empty(selected_rows);
    bool const have_single_selection = std::size(selected_rows) == 1U;

    check_selected_action_->setEnabled(have_selection && wanted != true);
    uncheck_selected_action_->setEnabled(have_selection && wanted != false);
    only_check_selected_action_->setEnabled(have_selection);
    priority_menu_->setEnabled(have_selection);
    open_action_->setEnabled(is_openable_ && have_single_selection);
    rename_action_->setEnabled(have_single_selection);
}

void FileTreeView::initContextMenu()
{
    context_menu_ = new QMenu{ this };

    check_selected_action_ = context_menu_->addAction(tr("Check Selected"), this, SLOT(checkSelectedItems()));
    uncheck_selected_action_ = context_menu_->addAction(tr("Uncheck Selected"), this, SLOT(uncheckSelectedItems()));
    only_check_selected_action_ = context_menu_->addAction(tr("Only Check Selected"), this, SLOT(onlyCheckSelectedItems()));

    context_menu_->addSeparator();

    priority_menu_ = context_menu_->addMenu(tr("Priority"));
    for (auto const priority : { TR_PRI_HIGH, TR_PRI_NORMAL, TR_PRI_LOW }) {
        connect(
            priority_menu_->addAction(FileTreeModel::priorityString(priority)),
            &QAction::triggered,
            this,
            [this, priority]() { model_->setPriority(model_->filesUnder(selectedSourceRows()), priority); });
    }

    context_menu_->addSeparator();

    open_action_ = context_menu_->addAction(tr("Open"), this, SLOT(openSelectedItem()));
    rename_action_ = context_menu_->addAction(tr("Rename…"), this, SLOT(renameSelectedItem()));

    connect(context_menu_, &QMenu::aboutToShow, this, &FileTreeView::refreshContextMenuActionsSensitivity);
}

QModelIndexList FileTreeView::selectedSourceRows(int column) const
{
    QModelIndexList indices;

    for (QModelIndex const& i : selectionModel()->selectedRows(column)) {
        indices << proxy_->mapToSource(i);
    }

    return indices;
}
