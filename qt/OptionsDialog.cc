// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "OptionsDialog.h"

#include <memory>
#include <optional>
#include <utility>
#include <variant>

#include <QtCore/QFileInfo>
#include <QtCore/QSignalBlocker>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <QtWidgets/QComboBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>

#include <libtransmission/types.h>

#include "FileTreeModel.h"
#include "FreeSpaceLabel.h"
#include "Session.h"
#include "Utils.h"

/***
****
***/

OptionsDialog::OptionsDialog(Session& session, tr::app::AddData addme, tr::app::AddOptions const& preset, QWidget* const parent)
    : BaseDialog{ parent }
    , add_{ std::move(addme) }
    , session_{ session }
{
    ui_.setupUi(this);

    setWindowTitle(tr("Torrent Options"));

    edit_timer_.setInterval(2000);
    edit_timer_.setSingleShot(true);
    connect(&edit_timer_, &QTimer::timeout, this, &OptionsDialog::onDestinationChanged);

    if (add_.type == tr::app::AddData::Type::File) {
        ui_.sourceStack->setCurrentWidget(ui_.sourceButton);
        ui_.sourceButton->setMode(PathButton::FileMode);
        ui_.sourceButton->setTitle(tr("Open a Torrent"));
        ui_.sourceButton->setNameFilter(tr("Torrent Files (*.torrent);;All Files (*.*)"));
        ui_.sourceButton->setPath(Utils::qstringFromUtf8(add_.source));
        connect(ui_.sourceButton, &PathButton::pathChanged, this, &OptionsDialog::onSourceChanged);
    } else {
        ui_.sourceStack->setCurrentWidget(ui_.sourceEdit);
        submitted_source_ = Utils::qstringFromUtf8(add_.readable_name());
        ui_.sourceEdit->setText(submitted_source_);
        ui_.sourceEdit->selectAll();
        connect(ui_.sourceEdit, &QLineEdit::editingFinished, this, &OptionsDialog::onSourceChanged);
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

    ui_.destinationCombo->setCurrentText(download_dir);
    updateRecentPaths();

    connect(ui_.destinationButton, &PathButton::pathChanged, this, &OptionsDialog::onDestinationChanged);
    connect(ui_.destinationCombo, &QComboBox::editTextChanged, &edit_timer_, qOverload<>(&QTimer::start));
    connect(ui_.destinationCombo->lineEdit(), &QLineEdit::editingFinished, this, &OptionsDialog::onDestinationChanged);
    connect(ui_.destinationCombo, qOverload<int>(&QComboBox::activated), this, &OptionsDialog::onDestinationChanged);

    ui_.filesView->setEditable(false);
    ui_.priorityCombo->addItem(tr("High"), TR_PRI_HIGH);
    ui_.priorityCombo->addItem(tr("Normal"), TR_PRI_NORMAL);
    ui_.priorityCombo->addItem(tr("Low"), TR_PRI_LOW);
    ui_.priorityCombo->setCurrentIndex(ui_.priorityCombo->findData(preset.bandwidth_priority.value_or(TR_PRI_NORMAL)));

    ui_.startCheck->setChecked(!preset.paused.value_or(false));
    ui_.trashCheck->setChecked(add_.trash_source);

    // a resolve that lands after the user is done with the dialog must not report a duplicate
    connect(this, &QDialog::rejected, this, [this] { resolving_.reset(); });
    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, [this] {
        resolving_.reset();
        deleteLater();
    });
    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &OptionsDialog::onAccepted);

    connect(ui_.filesView, &FileTreeView::priorityChanged, this, &OptionsDialog::onPriorityChanged);
    connect(ui_.filesView, &FileTreeView::wantedChanged, this, &OptionsDialog::onWantedChanged);

    type_changed_connection_ = session_.type_changed.connect_scoped(&OptionsDialog::updateWidgetsLocality, this);
    recent_paths_connection_ = session_.recent_download_paths_changed.connect_scoped(&OptionsDialog::updateRecentPaths, this);

    setDestinationWidget(session_.is_local_filesystem());
    reload();
}

OptionsDialog::~OptionsDialog() = default;

/***
****
***/

void OptionsDialog::reload()
{
    ui_.filesView->clear();

    files_ = add_.files();

    bool const have_files_to_show = !std::empty(files_);

    ui_.filesView->setVisible(have_files_to_show);
    layout()->setSizeConstraint(have_files_to_show ? QLayout::SetDefaultConstraint : QLayout::SetFixedSize);

    ui_.filesView->update(files_);
    ui_.filesView->hideColumn(FileTreeModel::COL_PROGRESS);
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

void OptionsDialog::onPriorityChanged(file_indices_t const& file_indices, int priority)
{
    for (int const i : file_indices) {
        files_[i].priority = static_cast<tr_priority_t>(priority);
    }
}

void OptionsDialog::onWantedChanged(file_indices_t const& file_indices, bool is_wanted)
{
    for (int const i : file_indices) {
        files_[i].wanted = is_wanted;
    }
}

void OptionsDialog::onAccepted()
{
    auto options = tr::app::AddOptions{};

    options.download_dir = destination().toStdString();
    options.paused = !ui_.startCheck->isChecked();
    options.bandwidth_priority = static_cast<tr_priority_t>(ui_.priorityCombo->currentData().toInt());
    options.set_file_choices(files_);

    add_.trash_source = ui_.trashCheck->isChecked();
    resolving_.reset();
    session_.add_torrent(add_, std::move(options));

    deleteLater();
}

void OptionsDialog::onSourceChanged()
{
    auto add = tr::app::AddData{};

    if (ui_.sourceStack->currentWidget() == ui_.sourceButton) {
        add = tr::app::AddData{ ui_.sourceButton->path().toStdString() };
    } else {
        auto const text = ui_.sourceEdit->text();
        if (text == submitted_source_) {
            return;
        }

        submitted_source_ = text;
        add = tr::app::AddData{ text.toStdString() };
    }

    add_ = add;
    reload();

    resolving_.reset();
    if (add.type == tr::app::AddData::Type::None) {
        return;
    }

    // runs only while `resolving_` is this source's token, so `this` is alive
    resolving_ = std::make_shared<std::monostate const>();
    session_.resolve_add(std::move(add), resolving_, [this](std::optional<tr::app::AddData> resolved) {
        if (resolved) {
            add_ = std::move(*resolved);
        } else {
            // dropped: listed already, or not a torrent. The add report tells the user which.
            add_ = {};
            clearSource();
        }

        reload();
    });
}

void OptionsDialog::clearSource()
{
    if (ui_.sourceStack->currentWidget() == ui_.sourceButton) {
        auto const blocker = QSignalBlocker{ ui_.sourceButton };
        ui_.sourceButton->setPath({});
    } else {
        ui_.sourceEdit->clear();
        submitted_source_.clear();
    }
}

void OptionsDialog::onDestinationChanged()
{
    ui_.freeSpaceLabel->setPath(destination());
}
