// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "RelocateDialog.h"

#include <utility>

#include <QtCore/QStringList>

#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QLineEdit>

#include <libtransmission-app/session.h>

#include "Session.h"
#include "Utils.h"

RelocateDialog::RelocateDialog(Session& session, tr::app::TorrentList::Ids ids, QWidget* const parent)
    : BaseDialog{ parent }
    , session_{ session }
    , ids_{ std::move(ids) }
{
    ui_.setupUi(this);

    auto const choices = session_.location_choices(ids_);

    auto recent_paths = QStringList{};
    for (auto const& path : choices.recent_paths) {
        recent_paths << Utils::qstringFromUtf8(path);
    }

    auto const location = Utils::qstringFromUtf8(choices.location);

    if (session_.is_local_filesystem()) {
        ui_.newLocationStack->setCurrentWidget(ui_.newLocationButton);
        ui_.newLocationButton->setMode(PathButton::DirectoryMode);
        ui_.newLocationButton->setTitle(tr("Select Location"));
        ui_.newLocationButton->setRecentPaths(recent_paths);
        ui_.newLocationButton->setPath(location);
    } else {
        ui_.newLocationStack->setCurrentWidget(ui_.newLocationCombo);
        ui_.newLocationCombo->addItems(recent_paths);
        ui_.newLocationCombo->setCurrentText(location);
        ui_.newLocationCombo->lineEdit()->selectAll();
    }

    ui_.newLocationStack->setFixedHeight(ui_.newLocationStack->currentWidget()->sizeHint().height());
    ui_.newLocationLabel->setBuddy(ui_.newLocationStack->currentWidget());
    (choices.move ? ui_.moveDataRadio : ui_.findDataRadio)->setChecked(true);

    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, &RelocateDialog::close);
    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &RelocateDialog::onSetLocation);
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
