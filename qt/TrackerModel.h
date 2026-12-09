// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>

#include <sigslot/signal.hpp>

#include <QtCore/QAbstractListModel>

#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-edits.h>

Q_DECLARE_METATYPE(tr::app::TrackerStat)

// The rows of a `TrackerRows`, which it follows
class TrackerModel : public QAbstractListModel
{
    Q_OBJECT

public:
    // NOLINTNEXTLINE(performance-enum-size)
    enum Role { TrackerRole = Qt::UserRole };

    explicit TrackerModel(tr::app::TrackerRows& rows, QObject* parent = nullptr);
    ~TrackerModel() override = default;
    TrackerModel(TrackerModel&&) = delete;
    TrackerModel(TrackerModel const&) = delete;
    TrackerModel& operator=(TrackerModel&&) = delete;
    TrackerModel& operator=(TrackerModel const&) = delete;

    // QAbstractItemModel
    [[nodiscard]] int rowCount(QModelIndex const& parent = QModelIndex{}) const override;
    [[nodiscard]] QVariant data(QModelIndex const& index, int role = Qt::DisplayRole) const override;

private:
    tr::app::TrackerRows const& source_;
    std::array<sigslot::scoped_connection, 5U> connections_;
};
