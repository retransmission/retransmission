// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentFilter.h"

#include <compare>
#include <string_view>

#include <QtCore/QString>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/torrent-filter.h>
#include <libtransmission-app/torrent-sort.h>
#include <libtransmission-app/torrent.h>

#include "TorrentModel.h"
#include "Utils.h"

using tr::app::Torrent;

TorrentFilter::TorrentFilter(tr::app::Prefs const& prefs)
    : sorter_{ prefs }
    , filter_{ prefs, [](std::string_view const text) { return Utils::qstringFromUtf8(text).toCaseFolded().toStdString(); } }
{
    collator_.setCaseSensitivity(Qt::CaseInsensitive);

    refilter_timer_.setSingleShot(true);
    connect(&refilter_timer_, &QTimer::timeout, this, &TorrentFilter::invalidate);

    setDynamicSortFilter(true);
    sort(0, Qt::AscendingOrder); // `sorter_` reverses the order itself
}

/***
****
***/

void TorrentFilter::setSourceModel(QAbstractItemModel* const source_model)
{
    QSortFilterProxyModel::setSourceModel(source_model);
    setSourceFields();
}

void TorrentFilter::setSourceFields()
{
    if (auto* const model = qobject_cast<TorrentModel*>(sourceModel()); model != nullptr) {
        model->setProxyFields(sorter_.fields() | filter_.fields());
    }
}

void TorrentFilter::refilterSoon()
{
    // debounces batched prefs changes
    if (!refilter_timer_.isActive()) {
        refilter_timer_.start(50);
    }
}

/***
****
***/

bool TorrentFilter::lessThan(QModelIndex const& left, QModelIndex const& right) const
{
    auto const* const model = sourceModel();
    auto const& a = *model->data(left, TorrentModel::TorrentRole).value<Torrent const*>();
    auto const& b = *model->data(right, TorrentModel::TorrentRole).value<Torrent const*>();

    return sorter_.compare(a, b, [model, &left, &right, this] {
        // the model caches the names as QStrings
        return collator_.compare(
                   model->data(left, Qt::DisplayRole).toString(),
                   model->data(right, Qt::DisplayRole).toString()) <=> 0;
    }) < 0;
}

/***
****
***/

bool TorrentFilter::filterAcceptsRow(int source_row, QModelIndex const& source_parent) const
{
    auto const index = sourceModel()->index(source_row, 0, source_parent);
    return filter_.matches(*index.data(TorrentModel::TorrentRole).value<Torrent const*>());
}
