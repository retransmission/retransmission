// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "RelocateDialog.h"

#include <utility>

#include <QtCore/QSignalBlocker>
#include <QtCore/QStringList>

#include <QtWidgets/QComboBox>
#include <QtWidgets/QCompleter>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QLineEdit>

#include <libtransmission-app/session.h>

#include "Utils.h"

RelocateDialog::RelocateDialog(tr::app::Session& session, tr::app::TorrentList::Ids ids, QWidget* const parent)
    : BaseDialog{ parent }
    , session_{ session }
    , ids_{ std::move(ids) }
{
    ui_.setupUi(this);
    setAttribute(Qt::WA_DeleteOnClose);

    auto const choices = session_.location_choices(ids_);

    auto recent_paths = QStringList{};
    for (auto const& path : choices.recent_paths) {
        recent_paths << Utils::qstringFromUtf8(path);
    }

    auto const location = Utils::qstringFromUtf8(choices.location);

    ui_.newLocationButton->setMode(PathButton::DirectoryMode);
    ui_.newLocationButton->setTitle(tr("Select Location"));
    ui_.newLocationButton->setRecentPaths(recent_paths);
    ui_.newLocationButton->setPath(location);

    ui_.newLocationCombo->completer()->setCaseSensitivity(Qt::CaseSensitive);
    ui_.newLocationCombo->addItems(recent_paths);
    ui_.newLocationCombo->setCurrentText(location);

    auto const is_local = session_.is_local_filesystem();
    setLocationWidget(is_local);
    if (!is_local) {
        ui_.newLocationCombo->lineEdit()->selectAll();
    }

    (choices.move ? ui_.moveDataRadio : ui_.findDataRadio)->setChecked(true);

    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, &RelocateDialog::close);
    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &RelocateDialog::onSetLocation);

    type_changed_connection_ = session_.type_changed.connect_scoped(&RelocateDialog::updateLocality, this);
    // the ids name torrents in this session's current numbering only
    auto const close_dialog = [this] {
        close();
    };
    stopped_connection_ = session_.stopped.connect_scoped(close_dialog);
    renumbered_connection_ = session_.renumbered.connect_scoped(close_dialog);
}

void RelocateDialog::setLocationWidget(bool const is_local)
{
    ui_.newLocationStack->setCurrentWidget(is_local ? static_cast<QWidget*>(ui_.newLocationButton) : ui_.newLocationCombo);
    ui_.newLocationStack->setFixedHeight(ui_.newLocationStack->currentWidget()->sizeHint().height());
    ui_.newLocationLabel->setBuddy(ui_.newLocationStack->currentWidget());
}

void RelocateDialog::updateLocality()
{
    auto const is_local = session_.is_local_filesystem();
    auto* const target = is_local ? static_cast<QWidget*>(ui_.newLocationButton) : ui_.newLocationCombo;
    if (ui_.newLocationStack->currentWidget() == target) {
        return;
    }

    auto const current = newLocation();
    if (is_local) {
        auto const blocker = QSignalBlocker{ ui_.newLocationButton };
        ui_.newLocationButton->setPath(current);
    } else {
        auto const blocker = QSignalBlocker{ ui_.newLocationCombo };
        ui_.newLocationCombo->setCurrentText(current);
    }

    setLocationWidget(is_local);
}

void RelocateDialog::onSetLocation()
{
    session_.set_torrent_location(ids_, newLocation().toStdString(), ui_.moveDataRadio->isChecked());
    close();
}

QString RelocateDialog::newLocation() const
{
    return ui_.newLocationStack->currentWidget() == ui_.newLocationButton ? ui_.newLocationButton->path() :
                                                                            ui_.newLocationCombo->currentText();
}
