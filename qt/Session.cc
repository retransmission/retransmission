// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Session.h"

#include <string_view>

#include <fmt/format.h>

#include <QtGui/QClipboard>
#include <QtGui/QDesktopServices>

#include <QtWidgets/QApplication>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QStyle>

#include <libtransmission/quark.h>

#include <libtransmission-app/rpc-client.h>

#include "Prefs.h"
#include "TrFormat.h"
#include "Utils.h"

namespace
{

// `headline` in bold over `body`, as rich text. Both are plain text, so each is
// escaped: they may hold the session's messages and torrent or file names.
[[nodiscard]] QString headlineAndBody(QString const& headline, QString const& body)
{
    auto text = QStringLiteral("<p><b>%1</b></p>").arg(headline.toHtmlEscaped());
    if (!body.isEmpty()) {
        text += QStringLiteral("<p>%1</p>").arg(body.toHtmlEscaped());
    }
    return text;
}

} // namespace

/***
****
***/

void Session::copyMagnetLinkToClipboard(int const torrent_id)
{
    fetch_magnet_link(torrent_id, [](std::string_view const link) {
        QApplication::clipboard()->setText(Utils::qstringFromUtf8(link));
    });
}

/***
****
***/

Session::Session(QString const& config_dir, Prefs& prefs, RpcClient& rpc)
    : tr::app::Session{ config_dir.toStdString(), prefs, rpc.impl(), Utils::trashOrRemove }
{
    rename_failed_connection_ = torrent_rename_failed.connect_scoped(&Session::onRenameFailed, this);
    location_failed_connection_ = torrent_location_failed.connect_scoped(&Session::onLocationFailed, this);
    stats_reset_failed_connection_ = session_stats_reset_failed.connect_scoped(&Session::onStatsResetFailed, this);
    add_report_connection_ = torrent_add_report.connect_scoped(&Session::onAddReport, this);
    connect(&rpc, &RpcClient::httpAuthenticationRequired, this, &Session::httpAuthenticationRequired);
    connect(&rpc, &RpcClient::dataReadProgress, this, &Session::dataReadProgress);
    connect(&rpc, &RpcClient::dataSendProgress, this, &Session::dataSendProgress);
    connect(&rpc, &RpcClient::networkResponse, this, &Session::networkResponse);
}

Session::~Session() = default;

QString Session::errorText(tr::app::RequestError const& error)
{
    using Kind = tr::app::RequestError::Kind;

    switch (error.kind) {
    case Kind::Refused:
        return std::empty(error.message) ? tr("unknown error") : Utils::qstringFromUtf8(error.message);
    case Kind::Transport:
        return Utils::qstringFromUtf8(error.message);
    case Kind::NotATorrent:
        return tr("can't be read as a torrent");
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

QUrl Session::getRemoteUrl() const
{
    return QUrl{ Utils::qstringFromUtf8(remote_url()) };
}

// ---

void Session::onRenameFailed(RenameError const& error) const
{
    auto const summary = TR_FORMAT(
        R"(Unable to rename "{old_path}" as "{path}": {error}.)",
        fmt::arg("old_path", Utils::qstringFromUtf8(error.old_path)),
        fmt::arg("path", Utils::qstringFromUtf8(error.new_name)),
        fmt::arg("error", errorText(error.error)));
    auto const advice = error.may_fix_by_editing() ? tr("Please correct the errors and try again.") : QString{};
    showMessage(QMessageBox::Information, tr("Error Renaming Path"), headlineAndBody(summary, advice));
}

void Session::onLocationFailed(LocationError const& error) const
{
    auto const text = headlineAndBody(errorText(error.error), Utils::qstringFromUtf8(error.location));
    showMessage(QMessageBox::Warning, tr("Error Setting Location"), text);
}

void Session::onStatsResetFailed(tr::app::RequestError const& error) const
{
    showMessage(QMessageBox::Warning, tr("Statistics"), headlineAndBody(tr("Couldn't reset statistics"), errorText(error)));
}

void Session::showMessage(QMessageBox::Icon const icon, QString const& title, QString const& text, QString const& detail) const
{
    auto* const d = new QMessageBox{ icon, title, text, QMessageBox::Close, QApplication::activeWindow() };
    d->setTextFormat(Qt::RichText);
    d->setDetailedText(detail);
    QObject::connect(d, &QMessageBox::rejected, d, &QMessageBox::deleteLater);
    d->show();
}

/***
****
***/

void Session::onAddReport(AddReport const& report) const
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

/***
****
***/

void Session::launchWebInterface() const
{
    QDesktopServices::openUrl(QUrl{ Utils::qstringFromUtf8(web_client_url()) });
}
