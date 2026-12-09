// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentDelegateMin.h"

#include <algorithm>
#include <utility>

#include <QtCore/QModelIndex>

#include <QtGui/QFont>
#include <QtGui/QFontMetrics>
#include <QtGui/QIcon>
#include <QtGui/QPainter>
#include <QtGui/QPixmap>
#include <QtGui/QPixmapCache>

#include <QtWidgets/QApplication>
#include <QtWidgets/QStyleOptionProgressBar>

#include <libtransmission-app/torrent-status.h>
#include <libtransmission-app/torrent.h>

#include "Formatter.h"
#include "StyleHelper.h"
#include "Utils.h"

/***
****
****   +---------+-----------------------------------------------+
****   |  Icon   |   Title      shortStatusString [Progressbar]  |
****   +-------- +-----------------------------------------------+
****
***/

namespace
{
constexpr auto GuiPad = 6;
constexpr auto BarWidth = 50;
constexpr auto BarHeight = 16;

class ItemLayout
{
public:
    QFont name_font;
    QFont status_font;

    QRect icon_rect;
    QRect emblem_rect;
    QRect name_rect;
    QRect status_rect;
    QRect bar_rect;

    ItemLayout(
        QString name_text,
        QString status_text,
        QIcon const& emblem_icon,
        QFont const& base_font,
        Qt::LayoutDirection direction,
        QPoint const& top_left,
        int width);

    [[nodiscard]] QSize size() const
    {
        return (icon_rect | name_rect | status_rect | bar_rect).size();
    }

    [[nodiscard]] QString nameText() const
    {
        return elidedText(name_font, name_text_, name_rect.width());
    }

    [[nodiscard]] QString statusText() const
    {
        return status_text_;
    }

private:
    QString name_text_;
    QString status_text_;

    [[nodiscard]] QString elidedText(QFont const& font, QString const& text, int width) const
    {
        return QFontMetrics{ font }.elidedText(text, Qt::ElideRight, width);
    }
};

ItemLayout::ItemLayout(
    QString name_text,
    QString status_text,
    QIcon const& emblem_icon,
    QFont const& base_font,
    Qt::LayoutDirection direction,
    QPoint const& top_left,
    int width)
    : name_font{ base_font }
    , status_font{ base_font }
    , name_text_{ std::move(name_text) }
    , status_text_{ std::move(status_text) }
{
    auto const* style = QApplication::style();
    int const icon_size = style->pixelMetric(QStyle::PM_SmallIconSize);

    auto const name_fm = QFontMetrics{ name_font };
    auto const name_size = name_fm.size(0, name_text_);

    status_font.setPointSize(static_cast<int>(status_font.pointSize() * 0.85));
    auto const status_fm = QFontMetrics{ status_font };
    QSize const status_size(status_fm.size(0, status_text_));

    QStyleOptionProgressBar bar_style;
    bar_style.rect = QRect{ 0, 0, BarWidth, BarHeight };
    bar_style.maximum = 100;
    bar_style.progress = 100;
    bar_style.textVisible = true;
    QSize const bar_size(
        (bar_style.rect.width() * 2) - style->subElementRect(QStyle::SE_ProgressBarGroove, &bar_style).width(),
        bar_style.rect.height());

    QRect base_rect{ top_left,
                     QSize{ width, std::max({ icon_size, name_size.height(), status_size.height(), bar_size.height() }) } };

    icon_rect = QStyle::alignedRect(direction, Qt::AlignLeft | Qt::AlignVCenter, QSize{ icon_size, icon_size }, base_rect);
    emblem_rect = QStyle::alignedRect(
        direction,
        Qt::AlignRight | Qt::AlignBottom,
        emblem_icon.actualSize(icon_rect.size() / 2, QIcon::Normal, QIcon::On),
        icon_rect);
    bar_rect = QStyle::alignedRect(direction, Qt::AlignRight | Qt::AlignVCenter, bar_size, base_rect);
    Utils::narrowRect(base_rect, icon_rect.width() + GuiPad, bar_rect.width() + GuiPad, direction);
    status_rect = QStyle::alignedRect(
        direction,
        Qt::AlignRight | Qt::AlignVCenter,
        QSize{ status_size.width(), base_rect.height() },
        base_rect);
    Utils::narrowRect(base_rect, 0, status_rect.width() + GuiPad, direction);
    name_rect = base_rect;
}

} // namespace

QSize TorrentDelegateMin::itemSizeHint(QStyleOptionViewItem const& option, Item const& item) const
{
    auto const m = margin(*QApplication::style());
    auto const layout = ItemLayout{ item.name, shortStatusString(item.torrent),      QIcon{}, option.font, option.direction,
                                    QPoint{},  option.rect.width() - (m.width() * 2) };
    return layout.size() + m * 2;
}

void TorrentDelegateMin::drawTorrent(QPainter* painter, QStyleOptionViewItem const& option, Item const& item) const
{
    auto const& tor = item.torrent;
    auto const look = tr::app::row_look(tor);
    auto state = beginPaint(*painter, option, look);

    // layout
    auto const m = margin(*QApplication::style());
    auto const content_rect = QRect{ option.rect.adjusted(m.width(), m.height(), -m.width(), -m.height()) };
    auto const layout = ItemLayout{ item.name, //
                                    shortStatusString(tor),
                                    state.emblem,
                                    option.font,
                                    option.direction,
                                    content_rect.topLeft(),
                                    content_rect.width() };

    // render
    painter->setPen(state.text_color);
    state.paintIcon(*painter, item.icon, layout.icon_rect, layout.emblem_rect);
    painter->setFont(layout.name_font);
    painter->drawText(layout.name_rect, Qt::AlignLeft | Qt::AlignVCenter, layout.nameText());
    painter->setFont(layout.status_font);
    painter->drawText(layout.status_rect, Qt::AlignLeft | Qt::AlignVCenter, layout.statusText());
    state.bar.rect = layout.bar_rect;
    state.bar.text = Formatter::percentToString(look.bar);
    state.bar.textVisible = true;
    state.bar.textAlignment = Qt::AlignCenter;
    StyleHelper::drawProgressBar(*painter, state.bar);
}
