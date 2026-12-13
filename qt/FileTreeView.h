// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <span>
#include <string>
#include <vector>

#include <QtWidgets/QTreeView>

#include <libtransmission/transmission.h> // tr_file_index_t
#include <libtransmission/types.h> // tr_priority_t

#include <libtransmission-app/file-tree.h>
#include <libtransmission-app/open-path.h> // PathKind
#include <libtransmission-app/torrent.h> // TorrentFile

class QAction;
class QMenu;
class QSortFilterProxyModel;

class FileTreeDelegate;
class FileTreeModel;

class FileTreeView : public QTreeView
{
    Q_OBJECT

public:
    explicit FileTreeView(QWidget* parent = nullptr, bool editable = true);
    ~FileTreeView() override = default;
    FileTreeView(FileTreeView&&) = delete;
    FileTreeView(FileTreeView const&) = delete;
    FileTreeView& operator=(FileTreeView&&) = delete;
    FileTreeView& operator=(FileTreeView const&) = delete;

    void clear();

    // `hold_choices`: see `tr::app::FileTree::update()`
    void update(std::span<tr::app::TorrentFile const> files, bool hold_choices = false);

    void setEditable(bool editable);

    // whether a row offers to open: see `tr::app::can_open_path()`
    void setOpenable(bool openable);

    // the files as shown, with the user's choices
    [[nodiscard]] std::vector<tr::app::TorrentFile> const& files() const noexcept;

signals:
    void priorityChanged(std::vector<tr_file_index_t> const& files, tr_priority_t priority);
    void wantedChanged(std::vector<tr_file_index_t> const& files, bool wanted);
    void pathEdited(QString const& old_path, QString const& new_name);

    // `subpath` and `kind`: what `tr::app::open_path()` takes
    void openRequested(std::string const& subpath, tr::app::PathKind kind);

protected:
    // QWidget
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

    // QAbstractItemView
    bool edit(QModelIndex const& index, EditTrigger trigger, QEvent* event) override;

private slots:
    void onClicked(QModelIndex const& index);

    void checkSelectedItems();
    void uncheckSelectedItems();
    void onlyCheckSelectedItems();
    void openSelectedItem();
    void renameSelectedItem();

    void refreshContextMenuActionsSensitivity();

private:
    void initContextMenu();
    void openItem(tr::app::FileTree::Id id);
    [[nodiscard]] QModelIndexList selectedSourceRows(int column = 0) const;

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

    bool is_openable_ = false;
};
