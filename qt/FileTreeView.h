// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <vector>

#include <QtCore/QItemSelectionModel>
#include <QtCore/QPersistentModelIndex>

#include <QtWidgets/QTreeView>

#include <libtransmission-app/file-tree.h>

class QAction;
class QMenu;
class QSortFilterProxyModel;

class FileTreeDelegate;
class FileTreeModel;

namespace tr::app
{
class FileTreeController;
} // namespace tr::app

class FileTreeView : public QTreeView
{
    Q_OBJECT

public:
    explicit FileTreeView(QWidget* parent = nullptr);

    // Shows and edits `files`; call it once. Until then the view is empty.
    void setFiles(tr::app::FileTreeController& files);

protected:
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

    bool edit(QModelIndex const& index, EditTrigger trigger, QEvent* event) override;
    [[nodiscard]] QItemSelectionModel::SelectionFlags selectionCommand(QModelIndex const& index, QEvent const* event)
        const override;

private slots:
    void onClicked(QModelIndex const& index);

    void checkSelectedItems();
    void uncheckSelectedItems();
    void onlyCheckSelectedItems();
    void openSelectedItem();
    void renameSelectedItem();

    void refreshContextMenuActionsSensitivity();

private:
    void initColumns();
    void initContextMenu();
    void openItem(tr::app::FileTree::Id id);
    [[nodiscard]] std::vector<tr::app::FileTree::Id> selectedIds() const;
    [[nodiscard]] tr::app::FileTree::Id currentId() const;

    // nullptr before `setFiles()` and once the controller is gone
    [[nodiscard]] tr::app::FileTreeController* files() const noexcept;

    FileTreeModel* model_ = {};
    QSortFilterProxyModel* proxy_ = {};
    FileTreeDelegate* delegate_ = {};

    QMenu* context_menu_ = {};
    QMenu* priority_menu_ = {};
    QAction* check_selected_action_ = {};
    QAction* uncheck_selected_action_ = {};
    QAction* only_check_selected_action_ = {};
    QAction* open_action_ = {};
    QAction* rename_action_ = {};

    // whether a click on `index` edits the wanted or priority of the whole selection, which stays selected
    [[nodiscard]] bool clicksSelection(QModelIndex const& index) const;

    // the latest mouse press's, which decide what its click does
    Qt::KeyboardModifiers press_modifiers_;
    QPersistentModelIndex pressed_cell_; // valid if the press `clicksSelection()`, until the mouse leaves the cell
};
