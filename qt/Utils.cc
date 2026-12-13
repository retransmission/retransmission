// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Utils.h"

#include <string>
#include <string_view>

#include <QtCore/QCoreApplication>
#include <QtCore/QDataStream>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMimeDatabase>
#include <QtCore/QMimeType>
#include <QtCore/QObject>
#include <QtCore/QRect>

#include <QtGui/QColor>
#include <QtGui/QIcon>
#include <QtGui/QPixmapCache>
#include <QtGui/QTextCursor>

#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QApplication>
#include <QtWidgets/QFileIconProvider>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStyle>

#include <libtransmission/announce-list.h>
#include <libtransmission/macros.h>

#include <libtransmission-app/trash.h>

#include "QtCompat.h"
#include "TrFormat.h"

// ---

namespace
{

[[nodiscard]] bool isSlashChar(QChar const& c)
{
    return c == QLatin1Char('/') || c == QLatin1Char('\\');
}

} // namespace

QIcon Utils::getIconFromIndex(QModelIndex const& index)
{
    QVariant const variant = index.data(Qt::DecorationRole);

#if QT_VERSION >= QT_VERSION_CHECK(6, 2, 0)
    switch (variant.typeId())
#else
    switch (variant.userType())
#endif
    {
    case QMetaType::QIcon:
        return qvariant_cast<QIcon>(variant);

    case QMetaType::QPixmap:
        return qvariant_cast<QPixmap>(variant);

    default:
        return {};
    }
}

QString Utils::qstringFromUtf8(std::string_view const str)
{
    return QString::fromUtf8(str.data(), static_cast<QtrSizeArgType>(str.size()));
}

bool Utils::trashOrRemove(std::string_view const filename, tr_error* const error)
{
    return tr::app::trash_or_remove(filename, error, [](std::string_view const path, std::string& why) {
        auto file = QFile{ qstringFromUtf8(path) };
        if (file.moveToTrash()) {
            return true;
        }

        why = file.errorString().toStdString();
#ifdef _WIN32
        // Deleting comes next, and Windows won't delete a read-only file
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
#endif
        return false;
    });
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

int Utils::measureViewItem(QAbstractItemView const* view, QString const& text)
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

int Utils::measureHeaderItem(QHeaderView const* view, QString const& text)
{
    QStyleOptionHeader option;
    option.initFrom(view);
    option.text = text;
    option.sortIndicator = view->isSortIndicatorShown() ? QStyleOptionHeader::SortDown : QStyleOptionHeader::None;

    return view->style()->sizeFromContents(QStyle::CT_HeaderSection, &option, QSize{}, view).width();
}

QColor Utils::getFadedColor(QColor const& color)
{
    QColor faded_color(color);
    faded_color.setAlpha(128);
    return faded_color;
}

void Utils::updateSpinBoxFormat(QSpinBox* spinBox, char const* context, char const* format, std::string_view const field)
{
    auto const [units_prefix, units_suffix] = trqt::splitAtField(
        QCoreApplication::translate(context, format, nullptr, spinBox->value()),
        format,
        field);

    if (spinBox->prefix() != units_prefix) {
        spinBox->setPrefix(units_prefix);
    }
    if (spinBox->suffix() != units_suffix) {
        spinBox->setSuffix(units_suffix);
    }
}

void Utils::narrowRect(QRect& rect, int dx1, int dx2, Qt::LayoutDirection direction)
{
    if (direction == Qt::RightToLeft) {
        qSwap(dx1, dx2);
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
    auto const start = QString::fromUtf8(std::data(utf8), static_cast<QtrSizeArgType>(error.offset)).size();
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
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}
