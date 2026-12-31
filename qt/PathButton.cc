// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "PathButton.h"

#include <algorithm>
#include <span>
#include <string>

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QSignalBlocker>

#include <QAction> // unqualified: QtWidgets on Qt5, QtGui on Qt6

#include <QtWidgets/QComboBox>
#include <QtWidgets/QCompleter>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFileIconProvider>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMenu>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QStyle>
#include <QtWidgets/QStyleOptionToolButton>
#include <QtWidgets/QStylePainter>

#include <libtransmission-app/session.h>

#include "Utils.h"

namespace
{

// so that a path's "&" shows, rather than underlining the character after it
[[nodiscard]] QString escapeMnemonics(QString text)
{
    return text.replace(QLatin1Char('&'), QStringLiteral("&&"));
}

} // namespace

PathButton::PathButton(QWidget* parent)
    : QToolButton{ parent }
{
    setSizePolicy(QSizePolicy{ QSizePolicy::Preferred, QSizePolicy::Fixed });
    setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    setText(tr("(None)")); // for minimum width

    updateAppearance();

    connect(this, &QAbstractButton::clicked, this, &PathButton::onClicked);
}

void PathButton::setMode(Mode mode)
{
    if (mode_ == mode) {
        return;
    }

    mode_ = mode;

    updateAppearance();
}

void PathButton::setTitle(QString const& title)
{
    title_ = title;
}

void PathButton::setNameFilter(QString const& name_filter)
{
    name_filter_ = name_filter;
}

void PathButton::setPath(QString const& path)
{
    auto const normalized = QDir::toNativeSeparators(Utils::removeTrailingDirSeparator(path));
    if (path_ == normalized) {
        return;
    }

    path_ = normalized;

    updateAppearance();

    emit pathChanged(path_);
}

void PathButton::setSession(tr::app::Session& session)
{
    stopped_connection_ = session.stopped.connect_scoped([this] {
        if (!dialog_.isNull()) {
            dialog_->reject();
        }
    });
}

QSize PathButton::sizeHint() const
{
    auto const sh = QToolButton::sizeHint();
    return { std::min(sh.width(), 150), sh.height() };
}

void PathButton::paintEvent(QPaintEvent* /*event*/)
{
    auto painter = QStylePainter{ this };
    QStyleOptionToolButton option;
    initStyleOption(&option);

    QSize const fake_content_size(100, 100);
    QSize const fake_size_hint = style()->sizeFromContents(QStyle::CT_ToolButton, &option, fake_content_size, this);

    int text_width = width() - (fake_size_hint.width() - fake_content_size.width()) - iconSize().width() - 6;

    if (popupMode() == InstantPopup) {
        text_width -= style()->pixelMetric(QStyle::PM_MenuButtonIndicator, &option, this);
    }

    option.text = escapeMnemonics(fontMetrics().elidedText(displayName(), Qt::ElideMiddle, text_width));

    painter.drawComplexControl(QStyle::CC_ToolButton, option);
}

QString PathButton::displayName() const
{
    if (path_.isEmpty()) {
        return tr("(None)");
    }

    auto const name = QFileInfo{ path_ }.fileName();
    return name.isEmpty() ? path_ : name;
}

void PathButton::onClicked()
{
    auto* dialog = new QFileDialog{ window(), effectiveTitle() };
    dialog->setFileMode(isDirMode() ? QFileDialog::Directory : QFileDialog::ExistingFile);

    if (isDirMode()) {
        dialog->setOption(QFileDialog::ShowDirsOnly);
    }

    if (!name_filter_.isEmpty()) {
        dialog->setNameFilter(name_filter_);
    }

    if (auto const path_info = QFileInfo{ path_ }; !path_.isEmpty() && path_info.exists()) {
        if (path_info.isDir()) {
            dialog->setDirectory(path_info.absoluteFilePath());
        } else {
            dialog->setDirectory(path_info.absolutePath());
            dialog->selectFile(path_info.fileName());
        }
    }

    connect(dialog, &QFileDialog::fileSelected, this, [this](QString const& path) {
        if (!path.isEmpty()) {
            setPath(path);
        }
    });

    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->open();
    dialog_ = dialog;
}

void PathButton::setRecentPaths(QStringList const& paths)
{
    delete menu();

    if (paths.isEmpty()) {
        // without recents, a click opens the chooser directly
        setPopupMode(DelayedPopup);
        update();
        return;
    }

    auto* const menu = new QMenu{ this };
    menu->setToolTipsVisible(true);

    auto const metrics = fontMetrics();
    for (auto const& path : paths) {
        auto const native = QDir::toNativeSeparators(path);
        auto* const action = menu->addAction(escapeMnemonics(metrics.elidedText(native, Qt::ElideLeft, 400)));
        action->setToolTip(Utils::plainToolTip(native));
        connect(action, &QAction::triggered, this, [this, native] { setPath(native); });
    }

    menu->addSeparator();
    connect(menu->addAction(tr("Other\u2026")), &QAction::triggered, this, &PathButton::onClicked);

    // with recents, a click drops down the menu, whose "Other\u2026" opens the chooser
    setMenu(menu);
    setPopupMode(InstantPopup);
    update();
}

void PathButton::updateAppearance()
{
    QFileInfo const path_info{ path_ };

    int const icon_size(style()->pixelMetric(QStyle::PM_SmallIconSize));
    static auto const IconProvider = QFileIconProvider{};

    QIcon icon;

    if (!path_.isEmpty() && path_info.exists()) {
        icon = IconProvider.icon(path_info);
    }

    if (icon.isNull()) {
        icon = IconProvider.icon(isDirMode() ? QFileIconProvider::Folder : QFileIconProvider::File);
    }

    setIconSize(QSize{ icon_size, icon_size });
    setIcon(icon);
    setToolTip(Utils::plainToolTip(path_));
    setAccessibleDescription(path_);
    setAccessibleName(displayName()); // text() is only a placeholder

    update();
}

bool PathButton::isDirMode() const
{
    return mode_ == DirectoryMode;
}

QString PathButton::effectiveTitle() const
{
    if (!title_.isEmpty()) {
        return title_;
    }

    return isDirMode() ? tr("Select Folder") : tr("Select File");
}

void LocationEdit::init(
    QStackedWidget* const stack,
    PathButton* const button,
    QComboBox* const combo,
    QLabel* const label,
    QString const& initial_path,
    std::span<std::string const> const recent_paths,
    bool const is_local)
{
    stack_ = stack;
    button_ = button;
    combo_ = combo;
    label_ = label;

    combo_->completer()->setCaseSensitivity(Qt::CaseSensitive);
    setRecentPaths(recent_paths);
    button_->setPath(initial_path);
    combo_->setCurrentText(initial_path);
    Utils::showStackPage(stack_, is_local ? static_cast<QWidget*>(button_) : combo_, label_);
}

void LocationEdit::setRecentPaths(std::span<std::string const> const paths)
{
    auto recent = QStringList{};
    for (auto const& path : paths) {
        recent << Utils::qstringFromUtf8(path);
    }

    button_->setRecentPaths(recent);

    auto const blocker = QSignalBlocker{ combo_ };
    auto const current_text = combo_->currentText();
    combo_->clear();
    combo_->addItems(recent);
    combo_->setCurrentText(current_text);
}

bool LocationEdit::setLocal(bool const is_local)
{
    auto* const target = is_local ? static_cast<QWidget*>(button_) : combo_;
    if (stack_->currentWidget() == target) {
        return false;
    }

    auto const current = path();
    if (is_local) {
        auto const blocker = QSignalBlocker{ button_ };
        button_->setPath(current);
    } else {
        auto const blocker = QSignalBlocker{ combo_ };
        combo_->setCurrentText(current);
    }

    Utils::showStackPage(stack_, target, label_);
    return true;
}

QString LocationEdit::path() const
{
    return stack_->currentWidget() == button_ ? button_->path() : combo_->currentText();
}
