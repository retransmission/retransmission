// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "StyleHelper.h"

#include <algorithm>

#include <QtGui/QFont>
#include <QtGui/QPainter>
#include <QtGui/QStaticText>

#include <QtWidgets/QStyleOptionProgressBar>

QIcon::Mode StyleHelper::getIconMode(QStyle::State const& state)
{
    if (!state.testFlag(QStyle::State_Enabled)) {
        return QIcon::Disabled;
    }

    if (state.testFlag(QStyle::State_Selected)) {
        return QIcon::Selected;
    }

    return QIcon::Normal;
}

void StyleHelper::drawProgressBar(QPainter& painter, QStyleOptionProgressBar const& option, QFont const& font)
{
    painter.save();

    auto rect = option.rect.adjusted(0, 0, -1, -1);

    painter.setPen(option.palette.color(QPalette::Base));
    painter.drawRect(rect);

    rect.adjust(1, 1, 0, 0);

    auto const bar_width = rect.width() * std::clamp(option.progress, 0, option.maximum) / option.maximum;
    auto const fill = [&painter, &option, &rect](QRect const& part, QPalette::ColorRole const role) {
        painter.fillRect(QStyle::visualRect(option.direction, rect, part), option.palette.brush(role));
    };
    fill(rect.adjusted(bar_width, 0, 0, 0), QPalette::Window);
    fill({ rect.topLeft(), QSize{ bar_width, rect.height() } }, QPalette::Highlight);

    if (option.textVisible) {
        rect.adjust(1, 0, -1, 0);

        auto text = QStaticText(option.text);
        text.setTextFormat(Qt::PlainText);
        text.prepare({}, font);
        auto const text_pos = QStyle::alignedRect(option.direction, option.textAlignment, text.size().toSize(), rect).topLeft();

        auto const text_color = option.palette.color(QPalette::WindowText);
        auto const shadow_color = text_color.value() <= 128 ? QColor(255, 255, 255, 160) : QColor(0, 0, 0, 160);

        painter.setFont(font);
        painter.setPen(shadow_color);
        for (int i = -1; i <= 1; ++i) {
            for (int j = -1; j <= 1; ++j) {
                if (i != 0 && j != 0) {
                    painter.drawStaticText(text_pos.x() + i, text_pos.y() + j, text);
                }
            }
        }

        painter.setPen(text_color);
        painter.drawStaticText(text_pos, text);
    }

    painter.restore();
}
