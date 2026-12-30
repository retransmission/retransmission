// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "RelocateDialog.h"

#include <utility>

#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QLineEdit>

#include <libtransmission-app/session.h>

#include "Utils.h"

RelocateDialog::RelocateDialog(tr::app::Session& session, tr::app::TorrentList::Ids ids, QWidget* const parent)
    : QDialog{ parent }
    , session_{ session }
    , ids_{ std::move(ids) }
{
    ui_.setupUi(this);
    setAttribute(Qt::WA_DeleteOnClose);

    auto const choices = session_.location_choices(ids_);
    auto const is_local = session_.is_local_filesystem();

    ui_.newLocationButton->setTitle(tr("Select Location"));
    location_.init(
        ui_.newLocationStack,
        ui_.newLocationButton,
        ui_.newLocationCombo,
        ui_.newLocationLabel,
        Utils::qstringFromUtf8(choices.location),
        choices.recent_paths,
        is_local);
    if (!is_local) {
        ui_.newLocationCombo->lineEdit()->selectAll();
    }

    (choices.move ? ui_.moveDataRadio : ui_.findDataRadio)->setChecked(true);

    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, &RelocateDialog::close);
    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &RelocateDialog::onSetLocation);

    type_changed_connection_ = session_.type_changed.connect_scoped(
        [this] { location_.setLocal(session_.is_local_filesystem()); });
    // the ids name torrents in this session's current numbering only
    auto const close_dialog = [this] {
        close();
    };
    stopped_connection_ = session_.stopped.connect_scoped(close_dialog);
    renumbered_connection_ = session_.renumbered.connect_scoped(close_dialog);
}

void RelocateDialog::onSetLocation()
{
    session_.set_torrent_location(ids_, location_.path().toStdString(), ui_.moveDataRadio->isChecked());
    close();
}
