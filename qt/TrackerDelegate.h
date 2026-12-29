// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtCore/QRect>
#include <QtCore/QString>

#include <QtGui/QTextDocument>

#include <QtWidgets/QItemDelegate>

namespace tr::app
{
struct TrackerStat;
struct TrackerStatusLine;
} // namespace tr::app

class TrackerDelegate : public QItemDelegate
{
    Q_OBJECT

public:
    explicit TrackerDelegate(QObject* parent = nullptr)
        : QItemDelegate{ parent }
    {
    }

    void setShowMore(bool b);

    [[nodiscard]] QSize sizeHint(QStyleOptionViewItem const& option, QModelIndex const& index) const override;
    void paint(QPainter* painter, QStyleOptionViewItem const& option, QModelIndex const& index) const override;

private:
    struct Layout {
        QRect icon_rect;
        QRect text_rect;
    };

    [[nodiscard]] Layout layOut(
        QString const& text,
        bool suppress_colors,
        Qt::LayoutDirection direction,
        QPoint const& top_left,
        int width) const;
    [[nodiscard]] QString getText(tr::app::TrackerStat const& tracker) const;
    [[nodiscard]] static QString getLineText(tr::app::TrackerStatusLine const& line);

    bool show_more_ = false;
    mutable QTextDocument text_document_;
    mutable QString cached_text_;
    mutable int cached_width_ = -1;
    mutable Qt::LayoutDirection cached_direction_ = Qt::LayoutDirectionAuto;
    mutable bool cached_suppress_colors_ = false;
};
