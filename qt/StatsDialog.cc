// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "StatsDialog.h"

#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>

#include <libtransmission-app/session.h>

#include "ColumnResizer.h"
#include "Formatter.h"
#include "TrFormat.h"

StatsDialog::StatsDialog(tr::app::Session& session, QWidget* parent)
    : BaseDialog{ parent }
    , session_{ session }
{
    ui_.setupUi(this);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.currentSessionSectionLayout);
    cr->addLayout(ui_.totalSectionLayout);
    cr->update();

    ui_.dialogButtons->button(QDialogButtonBox::Close)->setDefault(true);
    connect(ui_.dialogButtons->button(QDialogButtonBox::Reset), &QAbstractButton::clicked, this, &StatsDialog::confirmReset);

    // the session poll refreshes the stats every tick
    stats_connection_ = session_.stats_updated.connect_scoped(&StatsDialog::updateStats, this);
    updateStats();

    // the reset prompt asks about this session's statistics only
    stopped_connection_ = session_.stopped.connect_scoped([this] {
        if (reset_prompt_ != nullptr) {
            reset_prompt_->reject();
        }
    });
}

void StatsDialog::confirmReset()
{
    if (reset_prompt_ != nullptr) {
        reset_prompt_->reject();
    }

    auto* const box = new QMessageBox{ QMessageBox::Question,
                                       windowTitle(),
                                       tr("Reset your statistics?"),
                                       QMessageBox::Reset | QMessageBox::Cancel,
                                       this };
    box->setInformativeText(
        tr("These statistics are for your information only. "
           "Resetting them doesn't affect the statistics logged by your BitTorrent trackers."));
    box->setDefaultButton(QMessageBox::Cancel);
    box->setAttribute(Qt::WA_DeleteOnClose);
    connect(box, &QMessageBox::buttonClicked, this, [this, box](QAbstractButton* const button) {
        if (box->standardButton(button) == QMessageBox::Reset) {
            session_.reset_session_stats();
        }
    });
    reset_prompt_ = box;
    box->open();
}

void StatsDialog::updateStats()
{
    tr_session_stats const& current(session_.stats());
    tr_session_stats const& total(session_.cumulative_stats());

    ui_.currentUploadedValueLabel->setText(Formatter::storageToString(current.uploadedBytes));
    ui_.currentDownloadedValueLabel->setText(Formatter::storageToString(current.downloadedBytes));
    ui_.currentRatioValueLabel->setText(QString::fromStdString(current.ratio.to_string()));
    ui_.currentDurationValueLabel->setText(Formatter::timeToString(current.secondsActive));

    ui_.totalUploadedValueLabel->setText(Formatter::storageToString(total.uploadedBytes));
    ui_.totalDownloadedValueLabel->setText(Formatter::storageToString(total.downloadedBytes));
    ui_.totalRatioValueLabel->setText(QString::fromStdString(total.ratio.to_string()));
    ui_.totalDurationValueLabel->setText(Formatter::timeToString(total.secondsActive));

    ui_.startCountLabel->setText(
        TR_FORMAT_N("Started {count:L} time(s)", static_cast<int>(total.sessionCount), fmt::arg("count", total.sessionCount)));
}
