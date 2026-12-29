// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "TorrentView.h"

#include <QtWidgets/QApplication>
#include <QtWidgets/QStyleOptionHeader>
#include <QtWidgets/QStylePainter>

class TorrentView::HeaderWidget : public QWidget
{
public:
    explicit HeaderWidget(TorrentView* parent)
        : QWidget{ parent }
    {
        setFont(QApplication::font("QMiniFont"));
    }

    void setText(QString const& text)
    {
        text_ = text;
        update();
    }

    [[nodiscard]] QString const& text() const noexcept
    {
        return text_;
    }

    [[nodiscard]] QSize sizeHint() const override
    {
        QStyleOptionHeader option;
        option.rect = QRect{ 0, 0, 100, 100 };

        QRect const label_rect = style()->subElementRect(QStyle::SE_HeaderLabel, &option, this);

        return { 100, fontMetrics().height() + (option.rect.height() - label_rect.height()) };
    }

protected:
    void paintEvent(QPaintEvent* /*event*/) override
    {
        QStyleOptionHeader option;
        option.initFrom(this);
        option.state = QStyle::State_Enabled;
        option.position = QStyleOptionHeader::OnlyOneSection;

        QStylePainter painter{ this };
        painter.drawControl(QStyle::CE_HeaderSection, option);

        option.rect = style()->subElementRect(QStyle::SE_HeaderLabel, &option, this);
        painter.drawItemText(option.rect, Qt::AlignCenter, option.palette, true, text_, QPalette::ButtonText);
    }

    void mouseDoubleClickEvent(QMouseEvent* /*event*/) override
    {
        emit dynamic_cast<TorrentView*>(parent())->headerDoubleClicked();
    }

private:
    QString text_;
};

TorrentView::TorrentView(QWidget* parent)
    : QListView{ parent }
    , header_widget_{ new HeaderWidget{ this } }
{
    header_widget_->hide();
}

void TorrentView::setHeaderText(QString const& text)
{
    bool const header_visible = !text.isEmpty();
    if (text == header_widget_->text() && header_visible == !header_widget_->isHidden()) {
        return;
    }

    header_widget_->setText(text);
    header_widget_->setVisible(header_visible);
    updateGeometries();
}

void TorrentView::updateGeometries()
{
    if (updating_geometries_) {
        return;
    }
    updating_geometries_ = true;

    int const height = header_widget_->isHidden() ? 0 : header_widget_->sizeHint().height();
    setViewportMargins(0, height, 0, 0);
    QListView::updateGeometries();

    if (height > 0) {
        // the viewport's x and width, once the scroll bar's side and visibility have settled
        header_widget_->setGeometry(viewport()->x(), contentsRect().y(), viewport()->width(), height);
    }

    updating_geometries_ = false;
}
