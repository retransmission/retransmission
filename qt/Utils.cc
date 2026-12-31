// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Utils.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <QtCore/QCoreApplication>
#include <QtCore/QObject>
#include <QtCore/QRect>

#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QTextCursor>
#include <QtGui/QTextDocument> // Qt::mightBeRichText()

#include <QtWidgets/QGridLayout>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QStyle>
#include <QtWidgets/QTreeView>

#include <libtransmission/announce-list.h>
#include <libtransmission/macros.h>

#include "QtCompat.h"
#include "TrFormat.h"

namespace
{

[[nodiscard]] bool isSlashChar(QChar const& c)
{
    return c == QLatin1Char('/') || c == QLatin1Char('\\');
}

[[nodiscard]] int measureViewItem(QTreeView const* const view, QString const& text)
{
    QStyleOptionViewItem option;
    option.initFrom(view);
    option.features = QStyleOptionViewItem::HasDisplay;
    option.text = text;
    option.textElideMode = Qt::ElideNone;
    option.font = view->font();

    return view->style()
        ->sizeFromContents(QStyle::CT_ItemViewItem, &option, QSize{ QWIDGETSIZE_MAX, QWIDGETSIZE_MAX }, view)
        .width();
}

[[nodiscard]] int measureHeaderItem(QHeaderView const* const view, QString const& text)
{
    QStyleOptionHeader option;
    option.initFrom(view);
    option.text = text;
    option.sortIndicator = view->isSortIndicatorShown() ? QStyleOptionHeader::SortDown : QStyleOptionHeader::None;

    return view->style()->sizeFromContents(QStyle::CT_HeaderSection, &option, QSize{}, view).width();
}

} // namespace

QString Utils::qstringFromUtf8(std::string_view const str)
{
    return QString::fromUtf8(str.data(), static_cast<IF_QT6(qsizetype, int)>(str.size()));
}

void Utils::showStackPage(QStackedWidget* const stack, QWidget* const page, QLabel* const buddy)
{
    stack->setCurrentWidget(page);
    stack->setFixedHeight(page->sizeHint().height());
    if (buddy != nullptr) {
        buddy->setBuddy(page);
    }
}

void Utils::alignFirstColumns(std::initializer_list<QGridLayout*> const layouts)
{
    int max_width = 0;

    for (QGridLayout const* const layout : layouts) {
        for (int i = 0, n = layout->count(); i < n; ++i) {
            int row = {};
            int column = {};
            int row_span = {};
            int column_span = {};
            layout->getItemPosition(i, &row, &column, &row_span, &column_span);

            if (column == 0 && column_span == 1) {
                max_width = std::max(max_width, layout->itemAt(i)->sizeHint().width());
            }
        }
    }

    for (QGridLayout* const layout : layouts) {
        layout->setColumnMinimumWidth(0, max_width);
    }
}

QString Utils::withAppName(QString text)
{
    return text.replace(QStringLiteral("{appname}"), QStringLiteral(TR_PROJ_APPNAME_TITLECASE));
}

QString Utils::removeTrailingDirSeparator(QString const& path)
{
    auto i = path.size();

    while (i > 1 && isSlashChar(path[i - 1])) {
        --i;
    }

    return path.left(i);
}

QString Utils::plainToolTip(QString const& text)
{
    // `white-space:pre` keeps each line whole, even one wider than the screen.
    // The result of Qt::convertFromPlainText() wraps instead, which breaks a path after a '/'.
    return Qt::mightBeRichText(text) ? QStringLiteral("<p style='white-space:pre'>%1</p>").arg(text.toHtmlEscaped()) : text;
}

void Utils::fitColumn(QTreeView* const view, int const column, QStringList const& samples)
{
    // applies the fonts that the platform or a style sheet sets for the view and its header
    view->ensurePolished();

    auto width = measureHeaderItem(view->header(), view->model()->headerData(column, Qt::Horizontal).toString());
    for (auto const& sample : samples) {
        width = std::max(width, measureViewItem(view, sample));
    }
    view->setColumnWidth(column, width);
}

QColor Utils::getFadedColor(QColor const& color)
{
    QColor faded_color(color);
    faded_color.setAlpha(128);
    return faded_color;
}

QFont Utils::scaledFont(QFont font, double const scale)
{
    if (font.pixelSize() > 0) {
        font.setPixelSize(std::max(1, static_cast<int>(font.pixelSize() * scale)));
    } else {
        font.setPointSize(static_cast<int>(font.pointSize() * scale));
    }

    return font;
}

void Utils::bindSpinBoxFormat(
    QSpinBox* const spin_box,
    char const* const context,
    char const* const format,
    std::string_view const field)
{
    auto const update = [spin_box, context, format, field] {
        auto const [units_prefix, units_suffix] = trqt::splitAtField(
            QCoreApplication::translate(context, format, nullptr, spin_box->value()),
            format,
            field);

        if (spin_box->prefix() != units_prefix) {
            spin_box->setPrefix(units_prefix);
        }
        if (spin_box->suffix() != units_suffix) {
            spin_box->setSuffix(units_suffix);
        }
    };

    QObject::connect(spin_box, qOverload<int>(&QSpinBox::valueChanged), spin_box, update);
    update();
}

void Utils::narrowRect(QRect& rect, int dx1, int dx2, Qt::LayoutDirection const direction)
{
    if (direction == Qt::RightToLeft) {
        std::swap(dx1, dx2);
    }

    rect.adjust(dx1, 0, -dx2, 0);
}

void Utils::showTrackerTextError(QPlainTextEdit* const edit, tr_announce_list::ParseError const& error)
{
    auto const text = error.kind == tr_announce_list::ParseError::Kind::Duplicate ?
        TR_FORMAT("Line {line} repeats an earlier tracker: {url}", fmt::arg("line", error.line), fmt::arg("url", error.url)) :
        TR_FORMAT("Line {line} is not a tracker announce URL: {url}", fmt::arg("line", error.line), fmt::arg("url", error.url));

    // the URL's UTF-8 bytes in the parsed text, as positions in the edit's UTF-16
    auto const utf8 = edit->toPlainText().toStdString();
    auto const start = qstringFromUtf8(std::string_view{ utf8 }.substr(0, error.offset)).size();
    auto const end = start + qstringFromUtf8(error.url).size();

    auto cursor = edit->textCursor();
    cursor.setPosition(static_cast<int>(start));
    cursor.setPosition(static_cast<int>(end), QTextCursor::KeepAnchor);
    edit->setTextCursor(cursor);
    edit->setFocus();

    showError(edit->window(), text);
}

void Utils::showError(QWidget* const parent, QString const& text, QString const& detail)
{
    auto* const box = new QMessageBox{ QMessageBox::Warning, tr("Error"), text, QMessageBox::Ok, parent };
    box->setTextFormat(Qt::PlainText);
    box->setInformativeText(detail);
    // before Qt 6.8, that format applies to `text` alone, and markup in `detail` would render
    if (auto* const label = box->findChild<QLabel*>(QStringLiteral("qt_msgbox_informativelabel")); label != nullptr) {
        label->setTextFormat(Qt::PlainText);
    }
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}
