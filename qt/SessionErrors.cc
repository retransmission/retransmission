// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "SessionErrors.h"

#include <string_view>

#include <fmt/format.h>

#include <QtWidgets/QApplication>
#include <QtWidgets/QMessageBox>

#include <libtransmission/quark.h>

#include <libtransmission-app/rpc-client.h>

#include "TrFormat.h"
#include "Utils.h"

namespace
{

// both get escaped: they may hold the session's messages and torrent or file names
[[nodiscard]] QString headlineAndBody(QString const& headline, QString const& body)
{
    auto text = QStringLiteral("<p><b>%1</b></p>").arg(headline.toHtmlEscaped());
    if (!body.isEmpty()) {
        text += QStringLiteral("<p>%1</p>").arg(body.toHtmlEscaped());
    }
    return text;
}

// `text` is rich text, so escape the values in it. With no `detail`, it must open with a tag:
// macOS's native box, used then, shows untagged text as plain text, entities and all.
// `detail` is plain text.
void showMessage(QMessageBox::Icon const icon, QString const& title, QString const& text, QString const& detail = {})
{
    auto* const d = new QMessageBox{ icon, title, text, QMessageBox::Close, QApplication::activeWindow() };
    d->setTextFormat(Qt::RichText);
    d->setDetailedText(detail);
    QObject::connect(d, &QMessageBox::rejected, d, &QMessageBox::deleteLater);
    d->show();
}

} // namespace

SessionErrors::SessionErrors(tr::app::Session& session)
    : connections_{ session.torrent_rename_failed.connect_scoped(&SessionErrors::onRenameFailed),
                    session.torrent_location_failed.connect_scoped(&SessionErrors::onLocationFailed),
                    session.session_stats_reset_failed.connect_scoped(&SessionErrors::onStatsResetFailed),
                    session.session_set_failed.connect_scoped(&SessionErrors::onSessionSetFailed),
                    session.torrent_edit_failed.connect_scoped(&SessionErrors::onTorrentEditFailed),
                    session.torrent_add_report.connect_scoped(&SessionErrors::onAddReport) }
{
}

QString SessionErrors::errorText(tr::app::RequestError const& error)
{
    using Kind = tr::app::RequestError::Kind;

    switch (error.kind) {
    case Kind::Refused:
        return std::empty(error.message) ? tr("unknown error") : Utils::qstringFromUtf8(error.message);
    case Kind::Transport:
        return Utils::qstringFromUtf8(error.message);
    case Kind::NotATorrent:
        return tr("can't be read as a torrent");
    case Kind::NotBitTorrent:
        return tr("This magnet link appears to be intended for something other than BitTorrent.");
    case Kind::NotConnected:
        return tr("not connected to a session");
    case Kind::SessionStopped:
        return tr("session stopped");
    case Kind::TimedOut:
        return tr("request timed out");
    case Kind::CouldNotConnect:
        return tr("couldn't connect to the server");
    case Kind::ConnectionLost:
        return tr("the connection was lost");
    case Kind::RequestTooLarge:
        return TR_FORMAT(
            "request body larger than configured limit in the server, consider increasing '{key}' in the server settings",
            fmt::arg("key", tr_quark_get_string_view(TR_KEY_rpc_max_request_body_size)));
    case Kind::UnexpectedReply:
        return TR_FORMAT("unexpected response (HTTP {status})", fmt::arg("status", error.http_status));
    }

    return {};
}

// ---

void SessionErrors::onRenameFailed(tr::app::Session::RenameError const& error)
{
    auto const summary = TR_FORMAT(
        R"(Unable to rename "{old_path}" as "{path}": {error}.)",
        fmt::arg("old_path", Utils::qstringFromUtf8(error.old_path)),
        fmt::arg("path", Utils::qstringFromUtf8(error.new_name)),
        fmt::arg("error", errorText(error.error)));
    auto const advice = error.may_fix_by_editing() ? tr("Please correct the errors and try again.") : QString{};
    showMessage(QMessageBox::Information, tr("Error Renaming Path"), headlineAndBody(summary, advice));
}

void SessionErrors::onLocationFailed(tr::app::Session::LocationError const& error)
{
    auto const text = headlineAndBody(errorText(error.error), Utils::qstringFromUtf8(error.location));
    showMessage(QMessageBox::Warning, tr("Error Setting Location"), text);
}

void SessionErrors::onStatsResetFailed(tr::app::RequestError const& error)
{
    showMessage(QMessageBox::Warning, tr("Statistics"), headlineAndBody(tr("Couldn't reset statistics"), errorText(error)));
}

void SessionErrors::onSessionSetFailed(tr::app::RequestError const& error)
{
    Utils::showError(QApplication::activeWindow(), tr("Couldn't save settings"), errorText(error));
}

void SessionErrors::onTorrentEditFailed(tr::app::RequestError const& error)
{
    Utils::showError(QApplication::activeWindow(), tr("Couldn't edit torrent"), errorText(error));
}

/***
****
***/

void SessionErrors::onAddReport(tr::app::Session::AddReport const& report)
{
    // One box per list. A lone entry is the box's text; several are a count, with the entries as its details.

    if (auto const& failed = report.failed; std::size(failed) == 1U) {
        auto const text = headlineAndBody(errorText(failed.front().error), Utils::qstringFromUtf8(failed.front().name));
        showMessage(QMessageBox::Warning, tr("Error Adding Torrent"), text);
    } else if (!std::empty(failed)) {
        auto lines = QStringList{};
        for (auto const& failure : failed) {
            lines.push_back(Utils::qstringFromUtf8(failure.name));
            lines.push_back(QStringLiteral("    ") + errorText(failure.error));
        }

        showMessage(
            QMessageBox::Warning,
            tr("Error Adding Torrent"),
            tr("Couldn't add torrents"),
            lines.join(QStringLiteral("\n")));
    }

    auto lines = QStringList{};
    for (auto const& duplicate : report.duplicates) {
        lines.push_back(TR_FORMAT(
            "{torrent_name} (copy of {hash})",
            fmt::arg("torrent_name", duplicate.name),
            fmt::arg("hash", duplicate.short_hash())));
    }

    if (!lines.empty()) {
        // NOLINTNEXTLINE(readability-redundant-casting): Remove this comment when we drop Qt5
        auto const count = static_cast<int>(lines.size());
        auto const title = tr("Duplicate Torrent(s)", "", count);
        auto const detail = lines.join(QStringLiteral("\n"));
        auto const detail_text = TR_FORMAT_N("Unable to add {count:L} duplicate torrent(s)", count, fmt::arg("count", count));
        auto const use_detail = lines.size() > 1;
        auto const text = use_detail ? detail_text : QStringLiteral("<p>%1</p>").arg(detail.toHtmlEscaped());

        showMessage(QMessageBox::Warning, title, text, use_detail ? detail : QString{});
    }
}
