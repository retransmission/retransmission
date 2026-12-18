// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <memory>
#include <string>

#include <QDir>
#include <QString>
#include <QTest>

#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/variant.h>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "Toolkit.h"

#include "../libtransmission-app/mock-rpc-server.h"

// A daemon too old to name its RPC version, so the client keeps its default style.
// The client reads a reply in that style as a success by its `result`.
class OldDaemon final : public MockRpcServer
{
public:
    OldDaemon()
        : MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/false, R"({"result":"success","arguments":{}})" }
    {
    }
};

// A started Session and what it needs: on `server`, or else on an embedded session
// in `config_dir` that downloads to `download_dir` and stays off the network.
template<typename SessionT = tr::app::Session>
struct TestClient {
    explicit TestClient(QString const& config_dir, MockRpcServer const* const server = nullptr)
        : download_dir{ QDir{ config_dir }.filePath(QStringLiteral("downloads")) }
        , session{ config_dir.toStdString(), configured(config_dir, server), toolkit }
    {
        session.restart();
    }

    QString const download_dir;
    tr::app::Prefs prefs;
    QtToolkit toolkit;
    SessionT session;

private:
    tr::app::Prefs& configured(QString const& config_dir, MockRpcServer const* const server)
    {
        if (server != nullptr) {
            prefs.set(TR_KEY_remote_session_enabled, true);
            prefs.set(TR_KEY_remote_session_host, std::string{ "127.0.0.1" });
            prefs.set(TR_KEY_remote_session_port, static_cast<int>(server->port()));
            return prefs;
        }

        auto settings = tr::Settings{};
        settings.insert_or_assign(TR_KEY_download_dir, download_dir.toStdString());
        for (
            auto const key : { TR_KEY_dht_enabled,
                               TR_KEY_lpd_enabled,
                               TR_KEY_pex_enabled,
                               TR_KEY_port_forwarding_enabled,
                               TR_KEY_utp_enabled }) {
            settings.insert_or_assign(key, false);
        }
        // no public-address lookup, which a closing session would wait on
        settings.insert_or_assign(TR_KEY_ip_endpoints_ipv4, tr_variant::Vector{});
        settings.insert_or_assign(TR_KEY_ip_endpoints_ipv6, tr_variant::Vector{});
        tr::settings::save(tr_sessionGetSettingsFilename(config_dir.toStdString()), settings);
        return prefs;
    }
};

// Waits for the reply to a request sent last, so every reply before it has landed.
// The first reply also completes the CSRF handshake with a `MockRpcServer`.
[[nodiscard]] inline bool drainReplies(tr::app::Session& session)
{
    auto const done = std::make_shared<bool>(false);
    session.send(TR_KEY_session_stats, {}, [done](auto const& /*response*/) { *done = true; });
    return QTest::qWaitFor([done] { return *done; }, 10000);
}
