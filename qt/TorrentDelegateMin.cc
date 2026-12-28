// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentDelegateMin.h"

#include <algorithm>

#include <QtCore/QModelIndex>

#include <QtGui/QFont>
#include <QtGui/QFontMetrics>
#include <QtGui/QIcon>
#include <QtGui/QPainter>

#include <QtWidgets/QApplication>
#include <QtWidgets/QStyleOptionProgressBar>

#include <libtransmission-app/torrent-status.h>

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

[[nodiscard]] QFont statusFont(QFont const& font)
{
    return Utils::scaledFont(font, 0.85);
}

} // namespace

int TorrentDelegateMin::contentHeight(QFont const& font) const
{
    return std::max(
        { QApplication::style()->pixelMetric(QStyle::PM_SmallIconSize),
          QFontMetrics{ font }.height(),
          QFontMetrics{ statusFont(font) }.height(),
          BarHeight });
}

void TorrentDelegateMin::drawTorrent(QPainter* painter, QStyleOptionViewItem const& option, Item const& item) const
{
    auto const look = tr::app::row_look(item.torrent);
    auto state = beginPaint(*painter, option, look);
    auto const status_font = statusFont(option.font);
    auto const status = shortStatusString(item.torrent);

    // the icon goes at one end, the bar and then the status at the other, and the name gets what's left
    auto const m = Margin;
    auto rect = QRect{ option.rect.adjusted(m.width(), m.height(), -m.width(), -m.height()) };
    int const icon_size = QApplication::style()->pixelMetric(QStyle::PM_SmallIconSize);
    auto const leading = Qt::AlignLeft | Qt::AlignVCenter;
    auto const trailing = Qt::AlignRight | Qt::AlignVCenter;
    auto const icon_rect = QStyle::alignedRect(option.direction, leading, QSize{ icon_size, icon_size }, rect);
    auto const bar_rect = QStyle::alignedRect(option.direction, trailing, QSize{ BarWidth, BarHeight }, rect);
    Utils::narrowRect(rect, icon_size + GuiPad, BarWidth + GuiPad, option.direction);
    auto const status_width = std::min(QFontMetrics{ status_font }.size(Qt::TextSingleLine, status).width(), rect.width());
    auto const status_rect = QStyle::alignedRect(option.direction, trailing, QSize{ status_width, rect.height() }, rect);
    Utils::narrowRect(rect, 0, status_width + GuiPad, option.direction);

    painter->setPen(state.text_color);
    state.paintIcon(*painter, item.icon, icon_rect);
    drawLine(*painter, option.font, rect, item.name);
    drawLine(*painter, status_font, status_rect, status);
    state.bar.rect = bar_rect;
    state.bar.text = Formatter::percentToString(look.bar);
    state.bar.textVisible = true;
    state.bar.textAlignment = Qt::AlignCenter;
    StyleHelper::drawProgressBar(*painter, state.bar);
}
