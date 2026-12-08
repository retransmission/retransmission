// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "MakeDialog.h"

#include <cstddef> // size_t

#include <sigslot/signal.hpp>

#include <QtCore/QChar>
#include <QtCore/QMimeData>
#include <QtCore/QStandardPaths>
#include <QtCore/QString>
#include <QtCore/QUrl>

#include <QtGui/QTextCursor>

#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>

#include <libtransmission/announce-list.h>

#include <libtransmission-app/torrent-creator.h>

#include "ColumnResizer.h"
#include "Formatter.h"
#include "Prefs.h"
#include "QtCompat.h"
#include "Session.h"
#include "TrFormat.h"
#include "ui_MakeProgressDialog.h"
#include "Utils.h"

namespace
{

using tr::app::TorrentCreator;

class MakeProgressDialog : public BaseDialog
{
    Q_OBJECT

public:
    MakeProgressDialog(Session& session, TorrentCreator& creator, QWidget* parent = nullptr);

private slots:
    void onButtonBoxClicked(QAbstractButton* button);

private:
    void refresh();

    Session& session_;
    TorrentCreator& creator_;
    Ui::MakeProgressDialog ui_ = {};
    sigslot::scoped_connection progress_connection_;
    sigslot::scoped_connection type_changed_connection_;
};

} // namespace

MakeProgressDialog::MakeProgressDialog(Session& session, TorrentCreator& creator, QWidget* const parent)
    : BaseDialog{ parent }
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

void MakeProgressDialog::onButtonBoxClicked(QAbstractButton* const button)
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

void MakeProgressDialog::refresh()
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

    // buttons
    ui_.dialogButtons->button(QDialogButtonBox::Abort)->setEnabled(!is_done);
    ui_.dialogButtons->button(QDialogButtonBox::Ok)->setEnabled(is_done);
    ui_.dialogButtons->button(QDialogButtonBox::Open)->setEnabled(creator_.can_seed(session_));
}

#include "MakeDialog.moc"

/***
****
***/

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
        showTrackersError(*error);
        return;
    }

    // pop up the dialog
    auto* const dialog = new MakeProgressDialog{ session_, *creator_, this };
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &QDialog::finished, this, [this] {
        if (creator_ && creator_->should_close_dialog()) {
            close();
        }
    });
    dialog->open();
}

void MakeDialog::showTrackersError(tr_announce_list::ParseError const& error)
{
    auto const text = error.kind == tr_announce_list::ParseError::Kind::Duplicate ?
        TR_FORMAT("Line {line} repeats an earlier tracker: {url}", fmt::arg("line", error.line), fmt::arg("url", error.url)) :
        TR_FORMAT("Line {line} is not a tracker announce URL: {url}", fmt::arg("line", error.line), fmt::arg("url", error.url));

    // select the line, ready to fix; count `\n` in `toPlainText()` so soft line breaks match `parse()`
    auto const plain = ui_.trackersEdit->toPlainText();
    auto start = QtrSizeArgType{ 0 };
    for (auto line = size_t{ 1U }; line < error.line; ++line) {
        auto const nl = plain.indexOf(QLatin1Char{ '\n' }, start);
        if (nl < 0) {
            start = plain.size();
            break;
        }
        start = nl + 1;
    }
    auto end = QtrSizeArgType{ plain.indexOf(QLatin1Char{ '\n' }, start) };
    if (end < 0) {
        end = plain.size();
    }

    auto cursor = ui_.trackersEdit->textCursor();
    cursor.setPosition(static_cast<int>(start));
    cursor.setPosition(static_cast<int>(end), QTextCursor::KeepAnchor);
    ui_.trackersEdit->setTextCursor(cursor);
    ui_.trackersEdit->setFocus();

    auto* const box = new QMessageBox{ QMessageBox::Warning, tr("Error"), text, QMessageBox::Ok, this };
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

/***
****
***/

QString MakeDialog::getSource() const
{
    return (ui_.sourceFileRadio->isChecked() ? ui_.sourceFileButton : ui_.sourceFolderButton)->path();
}

/***
****
***/

void MakeDialog::onSourceChanged()
{
    creator_.reset();

    if (auto const filename = getSource(); !filename.isEmpty()) {
        creator_.emplace(filename.toStdString(), timer_maker_);
    }

    updatePiecesLabel();

    if (creator_) {
        ui_.pieceSizeSlider->setValue(creator_->piece_size_exponent());
    }
}

MakeDialog::MakeDialog(Session& session, Prefs& prefs, QWidget* const parent)
    : BaseDialog{ parent }
    , session_{ session }
    , prefs_{ prefs }
{
    ui_.setupUi(this);

    ui_.destinationButton->setMode(PathButton::DirectoryMode);
    auto const desktop_dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation).toStdString();
    ui_.destinationButton->setPath(Utils::qstringFromUtf8(TorrentCreator::destination_dir(prefs_, desktop_dir)));

    ui_.sourceFolderButton->setMode(PathButton::DirectoryMode);
    ui_.sourceFileButton->setMode(PathButton::FileMode);

    ui_.pieceSizeSlider->setRange(TorrentCreator::MinPieceSizeExponent, TorrentCreator::MaxPieceSizeExponent);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.filesSectionLayout);
    cr->addLayout(ui_.propertiesSectionLayout);
    cr->update();

    resize(minimumSizeHint());

    connect(ui_.sourceFolderRadio, &QAbstractButton::toggled, this, &MakeDialog::onSourceChanged);
    connect(ui_.sourceFolderButton, &PathButton::pathChanged, this, &MakeDialog::onSourceChanged);
    connect(ui_.sourceFileRadio, &QAbstractButton::toggled, this, &MakeDialog::onSourceChanged);
    connect(ui_.sourceFileButton, &PathButton::pathChanged, this, &MakeDialog::onSourceChanged);

    connect(ui_.dialogButtons, &QDialogButtonBox::accepted, this, &MakeDialog::makeTorrent);
    connect(ui_.dialogButtons, &QDialogButtonBox::rejected, this, &MakeDialog::close);
    connect(ui_.pieceSizeSlider, &QSlider::valueChanged, this, &MakeDialog::onPieceSizeUpdated);

    onSourceChanged();
}

/***
****
***/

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
        ui_.sourceFolderRadio->setChecked(true);
        ui_.sourceFolderButton->setPath(filename);
    } else if (kind == TorrentCreator::DataKind::File) {
        ui_.sourceFileRadio->setChecked(true);
        ui_.sourceFileButton->setPath(filename);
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
        auto const files = TR_FORMAT_N(
            "{file_count:L} File(s)",
            static_cast<int>(file_count),
            fmt::arg("file_count", file_count));
        auto const pieces = TR_FORMAT_N(
            "{piece_count:L} Piece(s)",
            static_cast<int>(piece_count),
            fmt::arg("piece_count", piece_count));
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
