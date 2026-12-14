// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <vector>

#include <QAbstractItemModel>
#include <QMetaType>
#include <QModelIndex>
#include <QString>

#include <libtransmission/types.h> // tr_file_index_t, tr_priority_t

#include "FileTreeModel.h"

// Helpers for the tests of Qt's file tree.

// so that a QSignalSpy can hold the edit signals' arguments
Q_DECLARE_METATYPE(std::vector<tr_file_index_t>)
Q_DECLARE_METATYPE(tr_priority_t)

inline void registerFileTreeMetaTypes()
{
    qRegisterMetaType<std::vector<tr_file_index_t>>();
    qRegisterMetaType<tr_priority_t>();
}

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
