// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <optional>

#include <QtCore/QString>

#include <QtGui/QFont>
#include <QtGui/QIcon>

#include <QtWidgets/QStyledItemDelegate>

#include <libtransmission-app/torrent-status.h>
#include <libtransmission-app/torrent.h>

#include "NativeIcon.h"

class QPainter;

class TorrentDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    explicit TorrentDelegate(QObject* parent = nullptr);

    void setCompact(bool compact);

    [[nodiscard]] QSize sizeHint(QStyleOptionViewItem const& option, QModelIndex const& index) const override;
    void paint(QPainter* painter, QStyleOptionViewItem const& option, QModelIndex const& index) const override;

    // The words for a torrent's status and error. Here until libtransmission-app can translate.
    [[nodiscard]] static QString statusText(tr::app::TorrentStatus const& status);

private:
    struct Metrics {
        QFont base_font;
        QFont name_font;
        QFont small_font;
        QFont compact_status_font;
        int name_height = 0;
        int small_height = 0;
        int full_icon_size = 0;
        int compact_icon_size = 0;
        int full_height = 0;
        int compact_height = 0;
    };

    [[nodiscard]] Metrics const& metrics(QFont const& base_font) const;
    void drawFullTorrent(QPainter& painter, QStyleOptionViewItem const& option, QModelIndex const& index) const;
    void drawCompactTorrent(QPainter& painter, QStyleOptionViewItem const& option, QModelIndex const& index) const;

    [[nodiscard]] static QString lineText(
        tr::app::RowParts const& parts,
        tr::app::Torrent const& tor,
        QString const& separator);
    [[nodiscard]] static QString partText(tr::app::RowPart part, tr::app::Torrent const& tor);
    [[nodiscard]] static QString progressText(tr::app::TorrentProgress const& progress);
    [[nodiscard]] static QString transferText(tr::app::Torrent const& tor);
    [[nodiscard]] static QString timeLeftText(tr::app::RemainingTime const& remaining);
    [[nodiscard]] static QString statusString(tr::app::Torrent const& tor);
    [[nodiscard]] static QString progressString(tr::app::Torrent const& tor);
    [[nodiscard]] static QString shortStatusString(tr::app::Torrent const& tor);

    QIcon const warning_emblem_ = icons::icon(icons::Type::TorrentErrorEmblem);
    bool compact_ = false;
    mutable std::optional<Metrics> metrics_;
};
