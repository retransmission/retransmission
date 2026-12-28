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

    initColumns();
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

bool FileTreeView::clicksSelection(QModelIndex const& index) const
{
    return !isSelectingClick(press_modifiers_) && isChoiceColumn(index.column()) && selectionModel()->isSelected(index);
}

QItemSelectionModel::SelectionFlags FileTreeView::selectionCommand(QModelIndex const& index, QEvent const* const event) const
{
    if (auto const* const mouse = dynamic_cast<QMouseEvent const*>(event);
        mouse != nullptr && mouse->button() == Qt::LeftButton && clicksSelection(index)) {
        return QItemSelectionModel::NoUpdate;
    }

    return QTreeView::selectionCommand(index, event);
}

// each column fits its widest text, and the name column gets what's left
void FileTreeView::initColumns()
{
    // applies the fonts that the platform or a style sheet sets for these widgets
    ensurePolished();
    header()->ensurePolished();

    auto const fit = [this](int const column, QStringList const& samples) {
        auto width = Utils::measureHeaderItem(header(), FileTreeModel::columnTitle(column));
        for (auto const& sample : samples) {
            width = std::max(width, Utils::measureViewItem(this, sample));
        }
        setColumnWidth(column, width);
    };

    auto sizes = QStringList{};
    for (
        auto const units : { Storage::Units::Bytes,
                             Storage::Units::KBytes,
                             Storage::Units::MBytes,
                             Storage::Units::GBytes,
                             Storage::Units::TBytes }) {
        sizes << QString::fromStdString(Storage{ 999.9, units }.to_string());
    }

    auto priorities = QStringList{};
    for (
        auto const priority : { std::optional{ TR_PRI_LOW },
                                std::optional{ TR_PRI_NORMAL },
                                std::optional{ TR_PRI_HIGH },
                                std::optional<tr_priority_t>{} }) {
        priorities << FileTreeModel::priorityString(priority);
    }

    fit(FileTreeModel::COL_SIZE, sizes);
    fit(FileTreeModel::COL_PROGRESS, { QStringLiteral("  100%  ") });
    fit(FileTreeModel::COL_WANTED, {});
    fit(FileTreeModel::COL_PRIORITY, priorities);

    header()->setStretchLastSection(false);
    header()->setSectionResizeMode(FileTreeModel::COL_NAME, QHeaderView::Stretch);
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

    auto const index = indexAt(IF_QT6(event->position().toPoint(), event->pos()));
    pressed_cell_ = event->button() == Qt::LeftButton && clicksSelection(index) ? index : QModelIndex{};

    QTreeView::mousePressEvent(event);
}

void FileTreeView::mouseMoveEvent(QMouseEvent* const event)
{
    // still a click on the selection until the mouse leaves the cell, not yet a drag that replaces it
    if (pressed_cell_.isValid() && pressed_cell_ == indexAt(IF_QT6(event->position().toPoint(), event->pos()))) {
        return;
    }

    pressed_cell_ = QModelIndex{};
    QTreeView::mouseMoveEvent(event);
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

bool FileTreeView::edit(QModelIndex const& /*index*/, EditTrigger trigger, QEvent* event)
{
    // the current row needn't be the selected one, e.g. after Ctrl+click deselects a row
    auto const names = selectionModel()->selectedRows(FileTreeModel::COL_NAME);
    if (names.size() != 1) {
        return false;
    }

    QModelIndex const name_index = names.front();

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
    if (auto const ids = selectedIds(); std::size(ids) == 1U) {
        openItem(ids.front());
    }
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
