// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstddef> // size_t
#include <optional>
#include <span>
#include <vector>

#include <sigslot/signal.hpp>

#include <QtCore/QAbstractListModel>
#include <QtCore/QMetaType>
#include <QtCore/QString>

#include <QtGui/QIcon>

#include <libtransmission/types.h> // tr_torrent_id_t

#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>

// A `tr::app::TorrentList` as a Qt list model: one row per torrent, in id order.
// The list does the diffing; this brackets its row signals with Qt's and
// re-emits its `Changes` as Qt signals.
class TorrentModel : public QAbstractListModel
{
    Q_OBJECT

public:
    // NOLINTNEXTLINE(performance-enum-size)
    enum Role { TorrentRole = Qt::UserRole }; // `tr::app::Torrent const*`

    explicit TorrentModel(tr::app::TorrentList& torrents);
    TorrentModel& operator=(TorrentModel&&) = delete;
    TorrentModel& operator=(TorrentModel const&) = delete;
    TorrentModel(TorrentModel&&) = delete;
    TorrentModel(TorrentModel const&) = delete;
    ~TorrentModel() override = default;

    [[nodiscard]] tr::app::TorrentList const& list() const noexcept
    {
        return torrents_;
    }

    // A changed row reports `dataChanged()` only if the change meets the
    // fields a row shows, `tr::app::TorrentRowFields`, or `fields`: those
    // that a proxy sorting or filtering this model reads. Until a proxy
    // names them, every field.
    void setProxyFields(tr::app::TorrentFieldSet const& fields) noexcept;

    // QAbstractItemModel
    [[nodiscard]] int rowCount(QModelIndex const& parent = QModelIndex{}) const override;
    [[nodiscard]] QVariant data(QModelIndex const& index, int role = Qt::DisplayRole) const override;

signals:
    // The list's `Changes` ids, ascending and unique, as a view that lives for
    // the emit: connect directly, not queued.
    void torrentsChanged(std::span<tr_torrent_id_t const> ids, tr::app::TorrentFieldSet const& fields);

private:
    // the conversions the delegate asks for on every paint, built on first use
    struct Row {
        std::optional<QString> name;
        std::optional<QIcon> icon;
    };

    void onRowsInserting(size_t row, size_t count);
    void onRowsInserted(size_t row, size_t count);
    void onRowsRemoving(size_t row, size_t count);
    void onRowsRemoved(size_t row, size_t count);
    void onChanged(tr::app::TorrentList::Changes const& changes);

    tr::app::TorrentList& torrents_;
    tr::app::TorrentFieldSet data_fields_ = tr::app::Torrent::all_fields(); // see `setProxyFields()`
    mutable std::vector<Row> rows_; // parallel to the list's rows
    std::array<sigslot::scoped_connection, 5> connections_;
};

Q_DECLARE_METATYPE(tr::app::Torrent const*)
