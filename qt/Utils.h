// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <string_view>
#include <utility>

#include <QtCore/QCoreApplication> // Q_DECLARE_TR_FUNCTIONS
#include <QtCore/QPointer>
#include <QtCore/QString>

#include <libtransmission/announce-list.h>

#include <libtransmission-app/option-ranges.h>

class QAbstractItemView;
class QColor;
class QHeaderView;
class QIcon;
class QModelIndex;
class QPlainTextEdit;
class QRect;
class QSpinBox;
class QWidget;

struct tr_error;

class Utils
{
    Q_DECLARE_TR_FUNCTIONS(Utils)

public:
    [[nodiscard]] static QIcon getIconFromIndex(QModelIndex const& index);

    [[nodiscard]] static QString qstringFromUtf8(std::string_view str);

    // Moves a file or folder to the trash can, or deletes it when the trash can refuses.
    // Any thread may call it.
    static bool trashOrRemove(std::string_view filename, tr_error* error);

    // Fills in the {appname} field of an already-translated string, such as one from a .ui file.
    [[nodiscard]] static QString withAppName(QString text);

    [[nodiscard]] static QString removeTrailingDirSeparator(QString const& path);

    static void narrowRect(QRect& rect, int dx1, int dx2, Qt::LayoutDirection direction);

    [[nodiscard]] static int measureViewItem(QAbstractItemView const* view, QString const& text);
    [[nodiscard]] static int measureHeaderItem(QHeaderView const* view, QString const& text);

    [[nodiscard]] static QColor getFadedColor(QColor const& color);

    template<typename DialogT, typename... ArgsT>
    static void openDialog(QPointer<DialogT>& dialog, ArgsT&&... args)
    {
        if (dialog.isNull()) {
            dialog = new DialogT{ std::forward<ArgsT>(args)... }; // NOLINT clang-analyzer-cplusplus.NewDelete
            dialog->setAttribute(Qt::WA_DeleteOnClose);
            dialog->show();
        } else {
            dialog->raise();
            dialog->activateWindow();
        }
    }

    // Sets the spin box's prefix and suffix to the translated `format`'s text around its `field`.
    static void updateSpinBoxFormat(QSpinBox* spinBox, char const* context, char const* format, std::string_view field);

    // Selects the URL in `edit` that `error` names, ready to fix, and says what is wrong with it.
    // `error` is from parsing `edit->toPlainText()`.
    static void showTrackerTextError(QPlainTextEdit* edit, tr_announce_list::ParseError const& error);

    // a window-modal warning on `parent`; `detail` may be empty
    static void showError(QWidget* parent, QString const& text, QString const& detail = {});

    // Limits the spin box to the values that `range` offers.
    template<typename SpinBox, typename T>
    static void setRange(SpinBox* const spin_box, tr::app::OptionRange<T> const& range)
    {
        spin_box->setRange(range.min, range.max);
    }
};
