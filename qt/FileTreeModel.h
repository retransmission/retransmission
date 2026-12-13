// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <QtCore/QAbstractItemModel>
#include <QtCore/QString>

#include <libtransmission/transmission.h> // tr_file_index_t
#include <libtransmission/types.h> // tr_priority_t
#include <libtransmission/values.h>

#include <libtransmission-app/file-tree.h>
#include <libtransmission-app/torrent.h> // TorrentFile

// A `tr::app::FileTree` as a Qt model
class FileTreeModel final : public QAbstractItemModel
{
    Q_OBJECT

public:
    enum : uint8_t {
        COL_NAME,
        COL_SIZE,
        COL_PROGRESS,
        COL_WANTED,
        COL_PRIORITY,
        //
        NUM_COLUMNS
    };

    enum Role : uint16_t { SortRole = Qt::UserRole, ProgressRole };

    using Id = tr::app::FileTree::Id;

    explicit FileTreeModel(QObject* parent = nullptr, bool is_editable = true);
    FileTreeModel& operator=(FileTreeModel&&) = delete;
    FileTreeModel& operator=(FileTreeModel const&) = delete;
    FileTreeModel(FileTreeModel&&) = delete;
    FileTreeModel(FileTreeModel const&) = delete;
    ~FileTreeModel() override = default;

    void setEditable(bool editable);

    void clear();

    // `hold_choices`: see `tr::app::FileTree::update()`
    void update(std::span<tr::app::TorrentFile const> files, bool hold_choices);

    [[nodiscard]] constexpr tr::app::FileTree const& tree() const noexcept
    {
        return tree_;
    }

    // `index`'s row in `tree()`; `Root` for an invalid index
    [[nodiscard]] static Id idOf(QModelIndex const& index) noexcept;

    // the valid `indices`' rows in `tree()`
    [[nodiscard]] static std::vector<Id> idsOf(QModelIndexList const& indices);

    // the rows' files, each once
    [[nodiscard]] std::vector<tr_file_index_t> filesUnder(QModelIndexList const& indices) const;

    // Each row steps on from its own wanted or priority, and takes the rows below it along.
    void twiddleWanted(QModelIndexList const& indices);
    void twiddlePriority(QModelIndexList const& indices);

    void setWanted(std::vector<tr_file_index_t> const& files, bool wanted);
    void setPriority(std::vector<tr_file_index_t> const& files, tr_priority_t priority);

    // QAbstractItemModel
    [[nodiscard]] QVariant data(QModelIndex const& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] Qt::ItemFlags flags(QModelIndex const& index) const override;
    [[nodiscard]] QVariant headerData(int column, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QModelIndex index(int row, int column, QModelIndex const& parent = {}) const override;
    [[nodiscard]] QModelIndex parent(QModelIndex const& child) const override;
    [[nodiscard]] int rowCount(QModelIndex const& parent = {}) const override;
    [[nodiscard]] int columnCount(QModelIndex const& parent = {}) const override;
    bool setData(QModelIndex const& index, QVariant const& value, int role = Qt::EditRole) override;

    [[nodiscard]] static QString priorityString(std::optional<tr_priority_t> priority);

signals:
    void priorityChanged(std::vector<tr_file_index_t> const& files, tr_priority_t priority);
    void wantedChanged(std::vector<tr_file_index_t> const& files, bool wanted);
    void pathEdited(QString const& old_path, QString const& new_name);

private:
    [[nodiscard]] QModelIndex indexOf(Id id, int column) const;

    // the rows of the valid `indices` that have no ancestor in `indices`
    [[nodiscard]] std::vector<Id> topmost(QModelIndexList const& indices) const;
    void reset(tr::app::FileTree tree);
    void emitRowsChanged(std::span<Id const> ids, int first_column, int last_column);

    tr::app::FileTree tree_;
    std::vector<QString> names_; // `tree_`'s names, by Id, as the name column shows them
    bool is_editable_ = {};
};

Q_DECLARE_METATYPE(tr::Values::Percent)
