// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "MakeDialog.h"

#include <sigslot/signal.hpp>

#include <QtCore/QCoreApplication> // Q_DECLARE_TR_FUNCTIONS
#include <QtCore/QMimeData>
#include <QtCore/QSignalBlocker>
#include <QtCore/QStandardPaths>
#include <QtCore/QString>
#include <QtCore/QUrl>

#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QPushButton>

#include <libtransmission/announce-list.h>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-creator.h>

#include "Formatter.h"
#include "Timer.h"
#include "TrFormat.h"
#include "ui_MakeProgressDialog.h"
#include "Utils.h"

namespace
{

using tr::app::TorrentCreator;

class MakeProgressDialog : public QDialog
{
    Q_DECLARE_TR_FUNCTIONS(MakeProgressDialog)

public:
    MakeProgressDialog(tr::app::Session& session, TorrentCreator& creator, QWidget* const parent = nullptr)
        : QDialog{ parent }
        , session_{ session }
        , creator_{ creator }
    {
        ui_.setupUi(this);
        ui_.progressLabel->setTextFormat(Qt::PlainText);

        connect(ui_.dialogButtons, &QDialogButtonBox::clicked, this, &MakeProgressDialog::onButtonBoxClicked);

        // closing the dialog stops a run that is still hashing: Abort, Escape, or the window's close button
        connect(this, &QDialog::rejected, this, [this] { creator_.cancel(); });

        progress_connection_ = creator_.progress_changed.connect_scoped(&MakeProgressDialog::refresh, this);
        // whether the torrent can be seeded also depends on the session's type
        type_changed_connection_ = session_.type_changed.connect_scoped(&MakeProgressDialog::refresh, this);
        refresh();
    }

private:
    void onButtonBoxClicked(QAbstractButton* const button)
    {
        switch (ui_.dialogButtons->standardButton(button)) {
        case QDialogButtonBox::Open:
            creator_.seed(session_);
            accept();
            break;

        case QDialogButtonBox::Ok:
            accept();
            break;

        default: // QDialogButtonBox::Abort
            reject();
            break;
        }
    }

    void refresh()
    {
        using State = TorrentCreator::Progress::State;

        auto const& progress = creator_.progress();
        auto const is_done = progress.state != State::Hashing;
        ui_.progressBar->setValue(static_cast<int>(progress.percent.to_whole()));

        auto const name = creator_.builder().name();
        auto str = QString{};

        switch (progress.state) {
        case State::Idle:
            break;

        case State::Hashing:
            str = TR_FORMAT("Creating '{path}'", fmt::arg("path", name));
            break;

        case State::Saved:
            str = TR_FORMAT("Created '{path}'", fmt::arg("path", name));
            break;

        case State::Failed:
            str = TR_FORMAT(
                "Couldn't create '{path}': {error} ({error_code})",
                fmt::arg("path", name),
                fmt::arg("error", progress.error.message()),
                fmt::arg("error_code", progress.error.code()));
            break;
        }

        ui_.progressLabel->setText(str);

        ui_.dialogButtons->button(QDialogButtonBox::Abort)->setEnabled(!is_done);
        ui_.dialogButtons->button(QDialogButtonBox::Ok)->setEnabled(is_done);
        ui_.dialogButtons->button(QDialogButtonBox::Open)->setEnabled(creator_.can_seed(session_));
    }

    tr::app::Session& session_;
    TorrentCreator& creator_;
    Ui::MakeProgressDialog ui_ = {};
    sigslot::scoped_connection progress_connection_;
    sigslot::scoped_connection type_changed_connection_;
};

} // namespace

void MakeDialog::makeTorrent()
{
    if (!creator_) {
        return;
    }

    auto choices = TorrentCreator::Choices{};
    choices.destination_dir = ui_.destinationButton->path().toStdString();
    choices.trackers = ui_.trackersEdit->toPlainText().toStdString();
    if (ui_.commentCheck->isChecked()) {
        choices.comment = ui_.commentEdit->text().toStdString();
    }
    if (ui_.sourceCheck->isChecked()) {
        choices.source = ui_.sourceEdit->text().toStdString();
    }
    choices.is_private = ui_.privateCheck->isChecked();

    if (auto const error = creator_->start(choices, prefs_)) {
        Utils::showTrackerTextError(ui_.trackersEdit, *error);
        return;
    }

    auto* const dialog = new MakeProgressDialog{ session_, *creator_, this };
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &QDialog::finished, this, [this] {
        if (creator_ && creator_->should_close_dialog()) {
            close();
        }
    });
    dialog->open();
}

QString MakeDialog::getSource() const
{
    return (ui_.sourceFileRadio->isChecked() ? ui_.sourceFileButton : ui_.sourceFolderButton)->path();
}

void MakeDialog::onSourceChanged()
{
    auto const filename = getSource().toStdString();
    if (creator_ && creator_->builder().top() == filename) {
        return;
    }

    creator_.reset();

    if (!filename.empty()) {
        creator_.emplace(filename, QtTimerMaker::instance());
        auto const blocker = QSignalBlocker{ ui_.pieceSizeSlider };
        ui_.pieceSizeSlider->setValue(creator_->piece_size_exponent());
    }

    updatePiecesLabel();
}

MakeDialog::MakeDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* const parent)
    : QDialog{ parent }
    , session_{ session }
    , prefs_{ prefs }
{
    ui_.setupUi(this);
    setAttribute(Qt::WA_DeleteOnClose);

    auto const desktop_dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation).toStdString();
    ui_.destinationButton->setPath(Utils::qstringFromUtf8(TorrentCreator::destination_dir(prefs_, desktop_dir)));

    ui_.sourceFileButton->setMode(PathButton::FileMode);

    ui_.pieceSizeSlider->setRange(TorrentCreator::MinPieceSizeExponent, TorrentCreator::MaxPieceSizeExponent);

    Utils::alignFirstColumns({ ui_.filesSectionLayout, ui_.propertiesSectionLayout });

    resize(minimumSizeHint());

    connect(ui_.sourceFolderButton, &PathButton::pathChanged, this, &MakeDialog::onSourceChanged);
    connect(ui_.sourceFileRadio, &QAbstractButton::toggled, this, &MakeDialog::onSourceChanged);
    connect(ui_.sourceFileButton, &PathButton::pathChanged, this, &MakeDialog::onSourceChanged);

    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &MakeDialog::makeTorrent);
    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, &MakeDialog::close);
    connect(ui_.pieceSizeSlider, &QSlider::valueChanged, this, &MakeDialog::onPieceSizeUpdated);

    onSourceChanged();
}

namespace
{

// the local file or folder a drag carries first, or an empty string
[[nodiscard]] QString droppedPath(QMimeData const& mime)
{
    auto const urls = mime.urls();
    return urls.isEmpty() ? QString{} : urls.front().toLocalFile();
}

} // namespace

void MakeDialog::dragEnterEvent(QDragEnterEvent* event)
{
    if (TorrentCreator::data_kind(droppedPath(*event->mimeData()).toStdString())) {
        event->acceptProposedAction();
    }
}

void MakeDialog::dropEvent(QDropEvent* event)
{
    auto const filename = droppedPath(*event->mimeData());
    auto const kind = TorrentCreator::data_kind(filename.toStdString());

    if (kind == TorrentCreator::DataKind::Folder) {
        ui_.sourceFolderButton->setPath(filename);
        ui_.sourceFolderRadio->setChecked(true);
    } else if (kind == TorrentCreator::DataKind::File) {
        ui_.sourceFileButton->setPath(filename);
        ui_.sourceFileRadio->setChecked(true);
    }
}

void MakeDialog::updatePiecesLabel()
{
    QString text;

    if (!creator_) {
        text = QStringLiteral("<i>%1</i>").arg(tr("No source selected"));
        ui_.pieceSizeSlider->setEnabled(false);
    } else {
        auto const& builder = creator_->builder();
        auto const file_count = builder.file_count();
        auto const piece_count = builder.piece_count();
        auto const files = TR_FORMAT_N("{file_count:L} File(s)", file_count, fmt::arg("file_count", file_count));
        auto const pieces = TR_FORMAT_N("{piece_count:L} Piece(s)", piece_count, fmt::arg("piece_count", piece_count));
        //: {files} is "{file_count} File(s)" and {pieces} is "{piece_count} Piece(s)"
        text = TR_FORMAT(
            "{total_size} in {files}; {pieces} @ {piece_size}",
            fmt::arg("total_size", Formatter::storageToString(builder.total_size())),
            fmt::arg("files", files),
            fmt::arg("pieces", pieces),
            fmt::arg("piece_size", Formatter::memoryToString(builder.piece_size())));
        ui_.pieceSizeSlider->setEnabled(true);
    }

    ui_.sourceSizeLabel->setText(text);
}

void MakeDialog::onPieceSizeUpdated(int const value)
{
    if (creator_) {
        creator_->set_piece_size_exponent(value);
    }

    updatePiecesLabel();
}
