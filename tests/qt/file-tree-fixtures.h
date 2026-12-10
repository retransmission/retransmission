// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QAbstractItemModel>
#include <QModelIndex>
#include <QString>

#include "FileTreeModel.h"

// Helpers for the tests of Qt's file tree.

// the row named `name` below `parent`
[[nodiscard]] inline QModelIndex child(QAbstractItemModel const& model, QModelIndex const& parent, QString const& name)
{
    for (int row = 0, n = model.rowCount(parent); row < n; ++row) {
        if (auto const index = model.index(row, FileTreeModel::COL_NAME, parent); index.data().toString() == name) {
            return index;
        }
    }

    return {};
}
