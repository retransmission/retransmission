// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <sigslot/signal.hpp>

#include <QtCore/QCollator>
#include <QtCore/QSortFilterProxyModel>
#include <QtCore/QTimer>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/torrent-filter.h>
#include <libtransmission-app/torrent-sort.h>

class TorrentFilter : public QSortFilterProxyModel
{
    Q_OBJECT

public:
    explicit TorrentFilter(tr::app::Prefs const& prefs);
    ~TorrentFilter() override = default;
    TorrentFilter(TorrentFilter&&) = delete;
    TorrentFilter(TorrentFilter const&) = delete;
    TorrentFilter& operator=(TorrentFilter&&) = delete;
    TorrentFilter& operator=(TorrentFilter const&) = delete;

    // QAbstractProxyModel
    void setSourceModel(QAbstractItemModel* source_model) override;

protected:
    // QSortFilterProxyModel
    [[nodiscard]] bool filterAcceptsRow(int source_row, QModelIndex const& source_parent) const override;
    [[nodiscard]] bool lessThan(QModelIndex const& source_left, QModelIndex const& source_right) const override;

private:
    void refilterSoon();

    // tells a `TorrentModel` source which fields sorting and filtering read
    void setSourceFields();

    QTimer refilter_timer_;
    QCollator collator_; // the names, as the user's locale collates them
    tr::app::TorrentSorter sorter_;
    tr::app::TorrentFilter filter_;

    // `sorter_` follows the prefs at once, so re-sort at once: until then, a
    // changed row would be placed by the new order among rows in the old one
    sigslot::scoped_connection sorter_changed_ = sorter_.changed.connect_scoped(
        [this](tr::app::TorrentSorter::Change /*change*/) {
            setSourceFields();
            invalidate();
        });
    sigslot::scoped_connection filter_changed_ = filter_.changed.connect_scoped(
        [this](tr::app::TorrentFilter::Change /*change*/) {
            setSourceFields();
            refilterSoon();
        });
};
