// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "SessionDialog.h"

#include <initializer_list>

#include <QtWidgets/QPushButton>

#include <libtransmission-app/option-ranges.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "TrFormat.h"
#include "Utils.h"

tr::app::SessionSource SessionDialog::source() const
{
    return tr::app::SessionSource{
        .remote = ui_.remoteSessionRadio->isChecked(),
        .host = ui_.hostEdit->text().toStdString(),
        .port = ui_.portSpin->value(),
        .https = ui_.httpsCheck->isChecked(),
        .url_base_path = ui_.rpcEdit->text().toStdString(),
        .requires_authentication = ui_.authCheck->isChecked(),
        .username = ui_.usernameEdit->text().toStdString(),
        .password = ui_.passwordEdit->text().toStdString(),
    };
}

void SessionDialog::accept()
{
    using SourceChange = tr::app::Session::SourceChange;

    switch (session_.change_source(source())) {
    case SourceChange::Applied:
        QDialog::accept();
        break;

    case SourceChange::Invalid:
    case SourceChange::ConfigDirTaken: // already said on this dialog
        break;

    case SourceChange::ConfigDirBusy:
        showConfigDirBusy();
        break;
    }
}

void SessionDialog::showConfigDirBusy()
{
    Utils::showError(
        this,
        tr("Couldn't start the local session"),
        TR_FORMAT(
            "Another program is already using '{path}'. Quit that program, or connect to it as a remote session.",
            fmt::arg("path", session_.config_dir())));
}

void SessionDialog::resensitize() const
{
    auto const source = this->source();

    for (
        QWidget* const w : std::initializer_list<QWidget*>{ ui_.hostLabel,
                                                            ui_.hostEdit,
                                                            ui_.portLabel,
                                                            ui_.portSpin,
                                                            ui_.httpsCheck,
                                                            ui_.authCheck,
                                                            ui_.rpcLabel,
                                                            ui_.rpcEdit }) {
        w->setEnabled(source.has_remote_fields());
    }

    for (
        QWidget* const w :
        std::initializer_list<QWidget*>{ ui_.usernameLabel, ui_.usernameEdit, ui_.passwordLabel, ui_.passwordEdit }) {
        w->setEnabled(source.has_credentials());
    }

    ui_.dialogButtons->button(QDialogButtonBox::Ok)->setEnabled(!source.problem());
}

/***
****
***/

SessionDialog::SessionDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent)
    : QDialog{ parent }
    , session_{ session }
{
    ui_.setupUi(this);

    auto const source = tr::app::SessionSource::from_prefs(prefs);

    ui_.localSessionRadio->setChecked(!source.remote);
    ui_.remoteSessionRadio->setChecked(source.remote);
    connect(ui_.remoteSessionRadio, &QAbstractButton::toggled, this, &SessionDialog::resensitize);

    ui_.hostEdit->setText(Utils::qstringFromUtf8(source.host));
    connect(ui_.hostEdit, &QLineEdit::textChanged, this, &SessionDialog::resensitize);

    Utils::setRange(ui_.portSpin, tr::app::RemoteSessionPortRange);
    ui_.portSpin->setValue(source.port);

    ui_.httpsCheck->setChecked(source.https);

    ui_.authCheck->setChecked(source.requires_authentication);
    connect(ui_.authCheck, &QAbstractButton::toggled, this, &SessionDialog::resensitize);

    ui_.usernameEdit->setText(Utils::qstringFromUtf8(source.username));
    connect(ui_.usernameEdit, &QLineEdit::textChanged, this, &SessionDialog::resensitize);

    ui_.passwordEdit->setText(Utils::qstringFromUtf8(source.password));
    ui_.rpcEdit->setText(Utils::qstringFromUtf8(source.url_base_path));

    resensitize();
}
