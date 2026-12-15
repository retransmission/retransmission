// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FileTreeView.h"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <optional>
#include <vector>

#include <QtCore/QSortFilterProxyModel>
#include <QtCore/QUrl>

#include <QtGui/QDesktopServices>
#include <QtGui/QMouseEvent>
#include <QtGui/QResizeEvent>

#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>

#include <libtransmission/types.h> // priorities

#include <libtransmission-app/file-tree-controller.h>
#include <libtransmission-app/file-tree.h>

#include "FileTreeDelegate.h"
#include "FileTreeModel.h"
#include "QtCompat.h"
#include "Utils.h"

using namespace tr::Values;

namespace
{

// whether a click in `column` edits a row's wanted or priority
[[nodiscard]] constexpr bool isChoiceColumn(int const column) noexcept
{
    return column == FileTreeModel::COL_WANTED || column == FileTreeModel::COL_PRIORITY;
}

// whether a click changes the selection, which edits nothing
[[nodiscard]] bool isSelectingClick(Qt::KeyboardModifiers const modifiers) noexcept
{
    return (modifiers & (Qt::ShiftModifier | Qt::ControlModifier)) != Qt::NoModifier;
}

} // namespace

FileTreeView::FileTreeView(QWidget* parent)
    : QTreeView{ parent }
    , proxy_{ new QSortFilterProxyModel{ this } }
    , delegate_{ new FileTreeDelegate{ this } }
{
    proxy_->setSortRole(FileTreeModel::SortRole);
    proxy_->setSortCaseSensitivity(Qt::CaseInsensitive);

    setModel(proxy_);
    setItemDelegate(delegate_);
    sortByColumn(FileTreeModel::COL_NAME, Qt::AscendingOrder);

    connect(this, &QAbstractItemView::clicked, this, &FileTreeView::onClicked);
}

void FileTreeView::setFiles(tr::app::FileTreeController& files)
{
    model_ = new FileTreeModel{ files, this };
    proxy_->setSourceModel(model_);

    setColumnHidden(FileTreeModel::COL_PROGRESS, !files.shows_progress());

    // a new tree opens its top row
    auto const expand_top = [this] {
        expand(proxy_->index(0, 0));
    };
    connect(model_, &QAbstractItemModel::modelReset, this, expand_top);
    expand_top();
}

tr::app::FileTreeController* FileTreeView::files() const noexcept
{
    return model_ != nullptr ? model_->files() : nullptr;
}

tr::app::FileTree::Id FileTreeView::currentId() const
{
    return FileTreeModel::idOf(proxy_->mapToSource(currentIndex()));
}

std::vector<tr::app::FileTree::Id> FileTreeView::selectedIds() const
{
    auto ids = std::vector<tr::app::FileTree::Id>{};
    for (auto const& index : selectionModel()->selectedRows()) {
        ids.push_back(FileTreeModel::idOf(proxy_->mapToSource(index)));
    }
    return ids;
}

void FileTreeView::onClicked(QModelIndex const& proxy_index)
{
    if (isSelectingClick(press_modifiers_)) {
        return;
    }

    QModelIndex const model_index = proxy_->mapToSource(proxy_index);

    if (model_index.column() == FileTreeModel::COL_WANTED) {
        files()->wanted_click(FileTreeModel::idOf(model_index), selectedIds());
    } else if (model_index.column() == FileTreeModel::COL_PRIORITY) {
        files()->priority_click(FileTreeModel::idOf(model_index), selectedIds());
    }
}

QItemSelectionModel::SelectionFlags FileTreeView::selectionCommand(QModelIndex const& index, QEvent const* const event) const
{
    // a click on a selected row's wanted or priority edits the whole selection, which stays selected
    if (auto const* const mouse = dynamic_cast<QMouseEvent const*>(event); mouse != nullptr &&
        mouse->button() == Qt::LeftButton && !isSelectingClick(press_modifiers_) && isChoiceColumn(index.column()) &&
        selectionModel()->isSelected(index)) {
        return QItemSelectionModel::NoUpdate;
    }

    return QTreeView::selectionCommand(index, event);
}

void FileTreeView::resizeEvent(QResizeEvent* event)
{
    QTreeView::resizeEvent(event);

    // sizes the last four columns to fit, and gives the name column what's left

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

        QString const header_text = FileTreeModel::columnTitle(column);
        int const header_width = Utils::measureHeaderItem(this->header(), header_text);

        int const width = std::max({ min_width, item_width, header_width });
        setColumnWidth(column, width);

        left -= width;
    }

    setColumnWidth(FileTreeModel::COL_NAME, std::max(left, 0));
}

void FileTreeView::keyPressEvent(QKeyEvent* event)
{
    if (files() != nullptr && state() != EditingState && event->key() == Qt::Key_Space) {
        // Space and Shift+Space click the current row's wanted and priority
        Qt::KeyboardModifiers const modifiers = event->modifiers();

        if (modifiers == Qt::NoModifier) {
            files()->wanted_click(currentId(), selectedIds());
            return;
        }

        if (modifiers == Qt::ShiftModifier) {
            files()->priority_click(currentId(), selectedIds());
            return;
        }
    }

    QTreeView::keyPressEvent(event);
}

void FileTreeView::mousePressEvent(QMouseEvent* const event)
{
    // a modifier pressed or let go before the button comes up changes nothing
    press_modifiers_ = event->modifiers();
    QTreeView::mousePressEvent(event);
}

void FileTreeView::mouseDoubleClickEvent(QMouseEvent* event)
{
    auto const index = indexAt(IF_QT6(event->position().toPoint(), event->pos()));
    if (!index.isValid() || isChoiceColumn(index.column())) {
        return;
    }

    // a file opens; a folder does what the tree view does
    auto const id = FileTreeModel::idOf(proxy_->mapToSource(index));
    if (!files()->can_open() || files()->tree().node(id).is_folder()) {
        QTreeView::mouseDoubleClickEvent(event);
        return;
    }

    openItem(id);
}

void FileTreeView::contextMenuEvent(QContextMenuEvent* event)
{
    if (proxy_->rowCount() == 0) {
        return;
    }

    if (context_menu_ == nullptr) {
        initContextMenu();
    }

    context_menu_->popup(event->globalPos());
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
    files()->set_wanted(selectedIds(), true);
}

void FileTreeView::uncheckSelectedItems()
{
    files()->set_wanted(selectedIds(), false);
}

void FileTreeView::onlyCheckSelectedItems()
{
    files()->want_only(selectedIds());
}

void FileTreeView::openSelectedItem()
{
    openItem(currentId());
}

void FileTreeView::openItem(tr::app::FileTree::Id const id)
{
    if (auto const path = files()->open_path(id); path) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(Utils::qstringFromUtf8(*path)));
    }
}

void FileTreeView::renameSelectedItem()
{
    QTreeView::edit(currentIndex());
}

void FileTreeView::refreshContextMenuActionsSensitivity()
{
    assert(context_menu_ != nullptr);

    auto const selected_rows = selectedIds();
    auto const wanted = files()->tree().wanted_of(selected_rows);

    bool const have_selection = !std::empty(selected_rows);
    bool const have_single_selection = std::size(selected_rows) == 1U;

    check_selected_action_->setEnabled(have_selection && wanted != true);
    uncheck_selected_action_->setEnabled(have_selection && wanted != false);
    only_check_selected_action_->setEnabled(have_selection);
    priority_menu_->setEnabled(have_selection);
    open_action_->setEnabled(files()->can_open() && have_single_selection);
    rename_action_->setEnabled(files()->can_rename() && have_single_selection);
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
            [this, priority] { files()->set_priority(selectedIds(), priority); });
    }

    context_menu_->addSeparator();

    open_action_ = context_menu_->addAction(tr("Open"), this, SLOT(openSelectedItem()));
    rename_action_ = context_menu_->addAction(tr("Rename…"), this, SLOT(renameSelectedItem()));

    connect(context_menu_, &QMenu::aboutToShow, this, &FileTreeView::refreshContextMenuActionsSensitivity);
}
