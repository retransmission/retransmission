// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FilterBarComboBox.h"

#include <algorithm>

#include <QtCore/QRect>

#include <QtGui/QPen>

#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QItemDelegate>
#include <QtWidgets/QStyle>
#include <QtWidgets/QStylePainter>

#include "StyleHelper.h"
#include "Utils.h"

namespace
{

// as `QComboBox::insertSeparator()` marks it
[[nodiscard]] bool isSeparator(QModelIndex const& index)
{
    return index.data(Qt::AccessibleDescriptionRole).toString() == QStringLiteral("separator");
}

} // namespace

class FilterBarComboBox::Delegate final : public QItemDelegate
{
public:
    explicit Delegate(FilterBarComboBox* const combo)
        : QItemDelegate{ combo }
        , combo_{ combo }
    {
    }

    void paint(QPainter* const painter, QStyleOptionViewItem const& option, QModelIndex const& index) const override
    {
        if (isSeparator(index)) {
            QRect rect = option.rect;
            if (auto const* view = qobject_cast<QAbstractItemView const*>(option.widget)) {
                rect.setWidth(view->viewport()->width());
            }

            QStyleOption opt;
            opt.rect = rect;
            combo_->style()->drawPrimitive(QStyle::PE_IndicatorToolBarSeparator, &opt, painter, combo_);
            return;
        }

        QStyleOptionViewItem disabled_option = option;
        QPalette::ColorRole const disabled_color_role = (disabled_option.state & QStyle::State_Selected) != 0 ?
            QPalette::HighlightedText :
            QPalette::Text;
        disabled_option.palette.setColor(
            disabled_color_role,
            Utils::getFadedColor(disabled_option.palette.color(disabled_color_role)));

        QRect bounding_box = option.rect;

        int const hmargin = combo_->hSpacing();
        bounding_box.adjust(hmargin, 0, -hmargin, 0);

        QRect const decoration_rect = QStyle::alignedRect(
            option.direction,
            Qt::AlignLeft | Qt::AlignVCenter,
            combo_->iconSize(),
            bounding_box);
        Utils::narrowRect(bounding_box, decoration_rect.width() + hmargin, 0, option.direction);

        QRect count_rect = rect(option, index, CountStringRole);
        count_rect = QStyle::alignedRect(option.direction, Qt::AlignRight | Qt::AlignVCenter, count_rect.size(), bounding_box);
        Utils::narrowRect(bounding_box, 0, count_rect.width() + hmargin, option.direction);
        QRect const display_rect = bounding_box;

        auto const icon = index.data(Qt::DecorationRole).value<QIcon>();

        drawBackground(painter, option, index);
        icon.paint(painter, decoration_rect, Qt::AlignCenter, StyleHelper::getIconMode(option.state), QIcon::Off);
        drawDisplay(painter, option, display_rect, index.data(Qt::DisplayRole).toString());
        drawDisplay(painter, disabled_option, count_rect, index.data(CountStringRole).toString());
        drawFocus(painter, option, display_rect | count_rect);
    }

    [[nodiscard]] QSize sizeHint(QStyleOptionViewItem const& option, QModelIndex const& index) const override
    {
        if (isSeparator(index)) {
            int const pm = combo_->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, nullptr, combo_);
            return { pm, pm + 10 };
        }

        QStyle const* const s = combo_->style();
        int const hmargin = combo_->hSpacing();

        QSize size = QItemDelegate::sizeHint(option, index);
        size.setHeight(std::max(size.height(), combo_->iconSize().height() + 6));
        size.rwidth() += s->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, combo_);
        size.rwidth() += rect(option, index, CountStringRole).width();
        size.rwidth() += hmargin * 4;
        return size;
    }

private:
    FilterBarComboBox* const combo_;
};

FilterBarComboBox::FilterBarComboBox(QWidget* parent)
    : QComboBox{ parent }
{
    setSizeAdjustPolicy(QComboBox::AdjustToContents);
    setItemDelegate(new Delegate{ this });
}

int FilterBarComboBox::hSpacing() const
{
    return std::max(3, style()->pixelMetric(QStyle::PM_LayoutHorizontalSpacing, nullptr, this));
}

QSize FilterBarComboBox::minimumSizeHint() const
{
    auto const fm = fontMetrics();
    auto const text_size = fm.size(0, itemText(0));
    auto const count_size = fm.size(0, itemData(0, CountStringRole).toString());
    return calculateSize(text_size, count_size);
}

QSize FilterBarComboBox::sizeHint() const
{
    auto const fm = fontMetrics();
    auto max_text_size = QSize{ 0, 0 };
    auto max_count_size = QSize{ 0, 0 };

    for (int i = 0, n = count(); i < n; ++i) {
        max_text_size = max_text_size.expandedTo(fm.size(0, itemText(i)));
        max_count_size = max_count_size.expandedTo(fm.size(0, itemData(i, CountStringRole).toString()));
    }

    return calculateSize(max_text_size, max_count_size);
}

QSize FilterBarComboBox::calculateSize(QSize const& text_size, QSize const& count_size) const
{
    int const hmargin = hSpacing();

    QStyleOptionComboBox option;
    initStyleOption(&option);

    auto content_size = iconSize() + QSize{ 4, 2 };
    content_size.setHeight(std::max(content_size.height(), text_size.height()));
    content_size.rwidth() += hmargin + text_size.width();
    content_size.rwidth() += hmargin + count_size.width();

    return style()->sizeFromContents(QStyle::CT_ComboBox, &option, content_size, this);
}

void FilterBarComboBox::paintEvent(QPaintEvent* /*e*/)
{
    auto painter = QStylePainter{ this };
    painter.setPen(palette().color(QPalette::Text));

    QStyleOptionComboBox opt;
    initStyleOption(&opt);
    painter.drawComplexControl(QStyle::CC_ComboBox, opt);

    QModelIndex const model_index = model()->index(currentIndex(), 0, rootModelIndex());
    if (!model_index.isValid()) {
        return;
    }

    auto const* const s = style();
    int const hmargin = hSpacing();

    QRect rect = s->subControlRect(QStyle::CC_ComboBox, &opt, QStyle::SC_ComboBoxEditField, this);
    rect.adjust(2, 1, -2, -1);

    if (auto const icon = model_index.data(Qt::DecorationRole).value<QIcon>(); !icon.isNull()) {
        // QComboBox sets State_Selected while it has focus,
        // but the label beside this icon is drawn in QPalette::Text.
        auto icon_style_state = opt.state;
        icon_style_state.setFlag(QStyle::State_Selected, false);

        auto const icon_rect = QStyle::alignedRect(opt.direction, Qt::AlignLeft | Qt::AlignVCenter, opt.iconSize, rect);
        icon.paint(&painter, icon_rect, Qt::AlignCenter, StyleHelper::getIconMode(icon_style_state), QIcon::Off);
        Utils::narrowRect(rect, icon_rect.width() + hmargin, 0, opt.direction);
    }

    auto text = model_index.data(CountStringRole).toString();
    if (!text.isEmpty()) {
        QPen const pen = painter.pen();
        painter.setPen(Utils::getFadedColor(pen.color()));
        QRect const text_rect = QStyle::alignedRect(
            opt.direction,
            Qt::AlignRight | Qt::AlignVCenter,
            QSize{ opt.fontMetrics.size(0, text).width(), rect.height() },
            rect);
        painter.drawText(text_rect, Qt::AlignRight | Qt::AlignVCenter, text);
        Utils::narrowRect(rect, 0, text_rect.width() + hmargin, opt.direction);
        painter.setPen(pen);
    }

    text = model_index.data(Qt::DisplayRole).toString();
    text = painter.fontMetrics().elidedText(text, Qt::ElideRight, rect.width());
    painter.drawText(rect, Qt::AlignLeft | Qt::AlignVCenter, text);
}
