// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "OptionsDialog.h"

#include <utility>

#include <QtCore/QSignalBlocker>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <QtWidgets/QComboBox>
#include <QtWidgets/QCompleter>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>

#include <libtransmission/types.h>

#include <libtransmission-app/session.h>

#include "FreeSpaceLabel.h"
#include "Utils.h"

/***
****
***/

OptionsDialog::OptionsDialog(
    tr::app::Session& session,
    tr::app::AddData addme,
    tr::app::AddOptions const& preset,
    QWidget* const parent)
    : BaseDialog{ parent }
    , session_{ session }
    , prompt_{ session, std::move(addme) }
{
    ui_.setupUi(this);

    setWindowTitle(tr("Torrent Options"));

    edit_timer_.setInterval(2000);
    edit_timer_.setSingleShot(true);
    connect(&edit_timer_, &QTimer::timeout, this, &OptionsDialog::onDestinationChanged);

    auto const source_text = Utils::qstringFromUtf8(prompt_.source_text());
    if (prompt_.source_field() == tr::app::AddPrompt::SourceField::File) {
        ui_.sourceStack->setCurrentWidget(ui_.sourceButton);
        ui_.sourceButton->setMode(PathButton::FileMode);
        ui_.sourceButton->setTitle(tr("Open a Torrent"));
        ui_.sourceButton->setNameFilter(tr("Torrent Files (*.torrent);;All Files (*.*)"));
        ui_.sourceButton->setPath(source_text);
        connect(ui_.sourceButton, &PathButton::pathChanged, this, [this](QString const& path) {
            prompt_.set_source(path.toStdString());
        });
    } else {
        ui_.sourceStack->setCurrentWidget(ui_.sourceEdit);
        ui_.sourceEdit->setText(source_text);
        ui_.sourceEdit->selectAll();
        connect(ui_.sourceEdit, &QLineEdit::textEdited, this, [this](QString const& text) {
            prompt_.edit_source(text.toStdString());
            updateAcceptButton();
        });
        connect(ui_.sourceEdit, &QLineEdit::editingFinished, this, [this] {
            prompt_.set_source(ui_.sourceEdit->text().toStdString());
        });
    }

    ui_.sourceStack->setFixedHeight(ui_.sourceStack->currentWidget()->sizeHint().height());
    ui_.sourceLabel->setBuddy(ui_.sourceStack->currentWidget());

    auto const font_metrics = QFontMetrics{ font() };
    int const width = font_metrics.size(0, QStringLiteral("This is a pretty long torrent filename indeed.torrent")).width();
    ui_.sourceStack->setMinimumWidth(width);

    auto const download_dir = Utils::removeTrailingDirSeparator(Utils::qstringFromUtf8(preset.download_dir));
    ui_.freeSpaceLabel->setSession(session_);
    ui_.freeSpaceLabel->setPath(download_dir);

    ui_.destinationButton->setMode(PathButton::DirectoryMode);
    ui_.destinationButton->setTitle(tr("Select Destination Folder"));
    ui_.destinationButton->setPath(download_dir);

    ui_.destinationCombo->completer()->setCaseSensitivity(Qt::CaseSensitive);
    ui_.destinationCombo->setCurrentText(download_dir);
    updateRecentPaths();

    connect(ui_.destinationButton, &PathButton::pathChanged, this, &OptionsDialog::onDestinationChanged);
    connect(ui_.destinationCombo, &QComboBox::editTextChanged, &edit_timer_, qOverload<>(&QTimer::start));
    connect(ui_.destinationCombo->lineEdit(), &QLineEdit::editingFinished, this, &OptionsDialog::onDestinationChanged);
    connect(ui_.destinationCombo, qOverload<int>(&QComboBox::activated), this, &OptionsDialog::onDestinationChanged);

    ui_.filesView->setFiles(prompt_.files());
    ui_.priorityCombo->addItem(tr("High"), TR_PRI_HIGH);
    ui_.priorityCombo->addItem(tr("Normal"), TR_PRI_NORMAL);
    ui_.priorityCombo->addItem(tr("Low"), TR_PRI_LOW);
    ui_.priorityCombo->setCurrentIndex(ui_.priorityCombo->findData(preset.bandwidth_priority.value_or(TR_PRI_NORMAL)));

    ui_.startCheck->setChecked(!preset.paused.value_or(false));
    ui_.trashCheck->setChecked(prompt_.add().trash_source);

    setAttribute(Qt::WA_DeleteOnClose);
    // a click on Cancel leaves the source field focused, so it doesn't end that field's editing
    ui_.dialogButtons->button(QDialogButtonBox::Cancel)->setFocusPolicy(Qt::TabFocus);
    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &OptionsDialog::onAccepted);

    type_changed_connection_ = session_.type_changed.connect_scoped(&OptionsDialog::updateWidgetsLocality, this);
    recent_paths_connection_ = session_.recent_download_paths_changed.connect_scoped(&OptionsDialog::updateRecentPaths, this);
    prompt_changed_connection_ = prompt_.changed.connect_scoped(&OptionsDialog::reload, this);
    prompt_ended_connection_ = prompt_.ended.connect_scoped([this] { reject(); });

    setDestinationWidget(session_.is_local_filesystem());
    reload();
}

/***
****
***/

void OptionsDialog::reject()
{
    // before the dialog hides, which ends the source field's editing and so would name the typed source
    prompt_.cancel();
    BaseDialog::reject();
}

void OptionsDialog::reload()
{
    if (prompt_.should_clear_source_field()) {
        clearSource();
    }

    ui_.trashCheck->setEnabled(prompt_.can_trash_source());
    updateAcceptButton();

    bool const have_files_to_show = !std::empty(prompt_.files().files());

    ui_.filesView->setVisible(have_files_to_show);
    layout()->setSizeConstraint(have_files_to_show ? QLayout::SetDefaultConstraint : QLayout::SetFixedSize);
    if (have_files_to_show) {
        setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX); // SetFixedSize leaves its limit behind
    }
}

void OptionsDialog::updateAcceptButton()
{
    ui_.dialogButtons->button(QDialogButtonBox::Open)->setEnabled(prompt_.can_accept());
}

void OptionsDialog::updateRecentPaths()
{
    auto recent_download_paths = QStringList{};
    for (auto const& path : session_.recent_download_paths()) {
        recent_download_paths << Utils::qstringFromUtf8(path);
    }

    ui_.destinationButton->setRecentPaths(recent_download_paths);

    auto const blocker = QSignalBlocker{ ui_.destinationCombo };
    auto const current_text = ui_.destinationCombo->currentText();
    ui_.destinationCombo->clear();
    ui_.destinationCombo->addItems(recent_download_paths);
    ui_.destinationCombo->setCurrentText(current_text);
}

QString OptionsDialog::destination() const
{
    return ui_.destinationStack->currentWidget() == ui_.destinationButton ? ui_.destinationButton->path() :
                                                                            ui_.destinationCombo->currentText();
}

void OptionsDialog::setDestinationWidget(bool const is_local)
{
    ui_.destinationStack->setCurrentWidget(is_local ? static_cast<QWidget*>(ui_.destinationButton) : ui_.destinationCombo);
    ui_.destinationStack->setFixedHeight(ui_.destinationStack->currentWidget()->sizeHint().height());
    ui_.destinationLabel->setBuddy(ui_.destinationStack->currentWidget());
}

void OptionsDialog::updateWidgetsLocality()
{
    auto const is_local = session_.is_local_filesystem();
    auto* const target = is_local ? static_cast<QWidget*>(ui_.destinationButton) : ui_.destinationCombo;
    if (ui_.destinationStack->currentWidget() == target) {
        return;
    }

    auto const current = destination();
    if (is_local) {
        auto const blocker = QSignalBlocker{ ui_.destinationButton };
        ui_.destinationButton->setPath(current);
    } else {
        auto const blocker = QSignalBlocker{ ui_.destinationCombo };
        ui_.destinationCombo->setCurrentText(current);
    }

    setDestinationWidget(is_local);
    onDestinationChanged();
}

void OptionsDialog::onAccepted()
{
    auto options = tr::app::AddOptions{};

    options.download_dir = destination().toStdString();
    options.paused = !ui_.startCheck->isChecked();
    options.bandwidth_priority = static_cast<tr_priority_t>(ui_.priorityCombo->currentData().toInt());

    if (prompt_.accept(std::move(options), ui_.trashCheck->isChecked())) {
        accept();
    }
}

void OptionsDialog::clearSource()
{
    if (ui_.sourceStack->currentWidget() == ui_.sourceButton) {
        auto const blocker = QSignalBlocker{ ui_.sourceButton };
        ui_.sourceButton->setPath({});
    } else {
        ui_.sourceEdit->clear();
    }
}

void OptionsDialog::onDestinationChanged()
{
    ui_.freeSpaceLabel->setPath(destination());
}
