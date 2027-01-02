// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <initializer_list>
#include <optional>
#include <string_view>
#include <type_traits> // std::is_floating_point_v
#include <utility>

#include <QtCore/QCoreApplication> // Q_DECLARE_TR_FUNCTIONS
#include <QtCore/QPointer>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/Qt>

#include <libtransmission-app/option-ranges.h>

class QColor;
class QFont;
class QGridLayout;
class QLabel;
class QPlainTextEdit;
class QRect;
class QSpinBox;
class QStackedWidget;
class QTreeView;
class QWidget;

// NOLINTNEXTLINE(readability-identifier-naming): libtransmission struct
struct tr_announce_parse_error;

class Utils
{
    Q_DECLARE_TR_FUNCTIONS(Utils)

public:
    [[nodiscard]] static QString qstringFromUtf8(std::string_view str);

    [[nodiscard]] static constexpr Qt::CheckState checkState(std::optional<bool> const checked) noexcept
    {
        if (!checked) {
            return Qt::PartiallyChecked;
        }

        return *checked ? Qt::Checked : Qt::Unchecked;
    }

    // Shows `page`, locks `stack` to its height, and points `buddy` (if any) at it.
    static void showStackPage(QStackedWidget* stack, QWidget* page, QLabel* buddy = nullptr);

    // Gives the first columns of `layouts` one width, which fits the widest item in them that spans no other column.
    static void alignFirstColumns(std::initializer_list<QGridLayout*> layouts);

    // Fills in the {appname} field of an already-translated string, such as one from a .ui file.
    [[nodiscard]] static QString withAppName(QString text);

    [[nodiscard]] static QString removeTrailingDirSeparator(QString const& path);

    // `text` as a tooltip that shows it as it is. Qt shows a tooltip that looks like HTML as HTML,
    // with no format to set, and a file name or a tracker's message can look like HTML.
    // The result may be markup. When it is a widget's tooltip, also set the widget's accessible
    // description to `text`: unset, that is the tooltip.
    [[nodiscard]] static QString plainToolTip(QString const& text);

    static void narrowRect(QRect& rect, int dx1, int dx2, Qt::LayoutDirection direction);

    // Makes `column` just wide enough for its title and each of `samples`.
    static void fitColumn(QTreeView* view, int column, QStringList const& samples);

    [[nodiscard]] static QColor getFadedColor(QColor const& color);

    // `font` at `scale` times its size, whether that's set in points or in pixels
    [[nodiscard]] static QFont scaledFont(QFont font, double scale);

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

    // Keeps the spin box's prefix and suffix set to the translated `format`'s text around its `field`.
    static void bindSpinBoxFormat(QSpinBox* spin_box, char const* context, char const* format, std::string_view field);

    // Selects the URL in `edit` that `error` names, ready to fix, and says what is wrong with it.
    // `error` is from parsing `edit->toPlainText()`.
    static void showTrackerTextError(QPlainTextEdit* edit, tr_announce_parse_error const& error);

    // a window-modal warning on `parent`; both texts are plain text, and `detail` may be empty
    static void showError(QWidget* parent, QString const& text, QString const& detail = {});

    // a QSpinBox's or QDoubleSpinBox's range, step and decimals
    template<typename SpinBox>
    static void setRange(SpinBox* const spin_box, tr::app::OptionRange const& range)
    {
        using Value = decltype(spin_box->value());
        if constexpr (std::is_floating_point_v<Value>) {
            // first, as it rounds the range
            spin_box->setDecimals(range.decimals);
        }
        spin_box->setRange(static_cast<Value>(range.min), static_cast<Value>(range.max));
        spin_box->setSingleStep(static_cast<Value>(range.step));
    }
};
