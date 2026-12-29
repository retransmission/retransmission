// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TrackerModel.h"

#include <cstddef> // size_t
#include <iterator> // std::size()

#include <QtGui/QIcon>

#include "Application.h" // Application
#include "Utils.h"

TrackerModel::TrackerModel(tr::app::TrackerRows& rows, QObject* const parent)
    : QAbstractListModel{ parent }
    , source_{ rows }
    , connections_{
        rows.row_inserting.connect_scoped([this](size_t const row) {
            auto const qrow = static_cast<int>(row);
            beginInsertRows(QModelIndex{}, qrow, qrow);
        }),
        rows.row_inserted.connect_scoped([this](size_t /*row*/) { endInsertRows(); }),
        rows.row_changed.connect_scoped([this](size_t const row) {
            auto const changed = index(static_cast<int>(row));
            emit dataChanged(changed, changed);
        }),
        rows.row_removing.connect_scoped([this](size_t const row) {
            auto const qrow = static_cast<int>(row);
            beginRemoveRows(QModelIndex{}, qrow, qrow);
        }),
        rows.row_removed.connect_scoped([this](size_t /*row*/) { endRemoveRows(); }),
    }
{
}

int TrackerModel::rowCount(QModelIndex const& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(std::size(source_.rows()));
}

QVariant TrackerModel::data(QModelIndex const& index, int const role) const
{
    if (!index.isValid() || index.row() >= rowCount()) {
        return {};
    }

    auto const& tracker = source_.rows()[static_cast<size_t>(index.row())].tracker;

    switch (role) {
    case Qt::DisplayRole:
        return Utils::qstringFromUtf8(tracker.announce.sv());

    case Qt::DecorationRole:
        return QIcon{ Application::findFavicon(tracker.sitename.sv()) };

    case TrackerRole:
        return QVariant::fromValue(&tracker);

    default:
        return {};
    }
}
