// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "FreeSpaceLabel.h"

#include <memory>

#include <QtCore/QDir>
#include <QtCore/QString>

#include <QtWidgets/QLabel>
#include <QtWidgets/QWidget>

#include <libtransmission/values.h>

#include <libtransmission-app/free-space.h>
#include <libtransmission-app/session.h>

#include "Timer.h"
#include "TrFormat.h"
#include "Utils.h"

FreeSpaceLabel::FreeSpaceLabel(QWidget* const parent)
    : QLabel{ parent }
{
}

void FreeSpaceLabel::setSession(tr::app::Session& session)
{
    free_space_ = std::make_unique<tr::app::FreeSpace>(session, QtTimerMaker::instance());
    changed_connection_ = free_space_->changed.connect_scoped(&FreeSpaceLabel::refresh, this);
    refresh();
}

void FreeSpaceLabel::setPath(QString const& path)
{
    free_space_->set_path(path.toStdString());
}

void FreeSpaceLabel::refresh()
{
    auto text = QString{};
    auto tip = QString{};

    switch (free_space_->status()) {
    case tr::app::FreeSpace::Status::Known:
        text = TR_FORMAT(
            "{disk_space} free",
            fmt::arg("disk_space", tr::Values::Storage{ free_space_->bytes(), tr::Values::Storage::Units::Bytes }.to_string()));
        tip = QDir::toNativeSeparators(Utils::qstringFromUtf8(free_space_->path()));
        break;
    case tr::app::FreeSpace::Status::Asking:
        text = tr("<i>Calculating Free Space…</i>");
        break;
    case tr::app::FreeSpace::Status::Idle:
    case tr::app::FreeSpace::Status::Failed:
        break;
    }

    setText(text);
    setToolTip(Utils::plainToolTip(tip));
    setAccessibleDescription(tip);
}
