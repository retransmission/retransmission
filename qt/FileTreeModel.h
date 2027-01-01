// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <sigslot/signal.hpp>

#include <QtCore/QAbstractItemModel>
#include <QtCore/QString>

#include <libtransmission/types.h> // tr_priority_t
#include <libtransmission/values.h>

#include <libtransmission-app/file-tree-controller.h>
#include <libtransmission-app/file-tree.h>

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

    // ProgressRole: a `tr::Values::Percent`; none for a row without a progress
    enum Role : uint16_t { SortRole = Qt::UserRole, ProgressRole };

    using Id = tr::app::FileTree::Id;

    // shows `files`, and sends it the user's renames
    explicit FileTreeModel(tr::app::FileTreeController& files, QObject* parent = nullptr);

    // nullptr once the controller is gone, when the model is empty: see
    // `tr::app::FileTreeController::destroyed`
    [[nodiscard]] constexpr tr::app::FileTreeController* files() const noexcept
    {
        return files_;
    }

    // `index`'s row in the controller's tree; `Root` for an invalid index
    [[nodiscard]] static Id idOf(QModelIndex const& index) noexcept;

    [[nodiscard]] QVariant data(QModelIndex const& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] Qt::ItemFlags flags(QModelIndex const& index) const override;
    [[nodiscard]] QVariant headerData(int column, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QModelIndex index(int row, int column, QModelIndex const& parent = {}) const override;
    [[nodiscard]] QModelIndex parent(QModelIndex const& child) const override;
    [[nodiscard]] int rowCount(QModelIndex const& parent = {}) const override;
    [[nodiscard]] int columnCount(QModelIndex const& parent = {}) const override;
    bool setData(QModelIndex const& index, QVariant const& value, int role = Qt::EditRole) override;

    [[nodiscard]] static QString priorityString(std::optional<tr_priority_t> priority);

private:
    [[nodiscard]] static QString columnTitle(int column);

    [[nodiscard]] constexpr tr::app::FileTree const& tree() const noexcept
    {
        return files_->tree();
    }

    [[nodiscard]] QModelIndex indexOf(Id id, int column) const;
    void cacheNames();
    void onReset();
    void onChanged(tr::app::FileTree::Changes const& changes);
    void onDestroyed();
    // One `dataChanged()` per folder, from its first changed row to its last; `ids` are in Id order.
    // A sorting proxy places a range's rows by searching the rows outside it, so those can't have changed.
    void emitRowsChanged(std::span<Id const> ids, int first_column, int last_column);

    tr::app::FileTreeController* files_;
    std::vector<QString> names_; // `tree()`'s names, by Id, as the name column shows them

    sigslot::scoped_connection about_to_reset_tag_;
    sigslot::scoped_connection reset_tag_;
    sigslot::scoped_connection changed_tag_;
    sigslot::scoped_connection destroyed_tag_;
};

Q_DECLARE_METATYPE(tr::Values::Percent)
