// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

// The parts of tr_session that bind its sockets and services to the network,
// and rebind them when the settings or the interface change.

#include <string>
#include <string_view>
#include <utility> // for std::move()
#include <vector>

#include <fmt/format.h>

#include "libtransmission/transmission.h"

#include "libtransmission/announcer.h"
#include "libtransmission/ip-cache.h"
#include "libtransmission/log.h"
#include "libtransmission/net.h"
#include "libtransmission/peer-mgr.h"
#include "libtransmission/port-forwarding.h"
#include "libtransmission/session.h"
#include "libtransmission/torrent.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-dht.h"
#include "libtransmission/tr-lpd.h"
#include "libtransmission/tr-utp.h"
#include "libtransmission/web.h"

namespace
{
// The sockets that a binding refuses fail quietly, so say why here.
void log_binding_policy(tr_interface_binding const& binding)
{
    switch (binding.kind) {
    case tr_interface_binding::Kind::None:
    case tr_interface_binding::Kind::Interface:
        break;
    case tr_interface_binding::Kind::Blocked:
        tr_logAddInfo("Network interface binding is 'blocked': refusing all peer, tracker, and discovery traffic");
        break;
    case tr_interface_binding::Kind::Unavailable:
        if (TrNetCanBindInterface) {
            tr_logAddWarn(
                fmt::format(
                    "Network interface '{interface}' not found; its sockets will fail",
                    fmt::arg("interface", binding.name)));
        } else {
            tr_logAddWarn(
                fmt::format(
                    "Binding to network interface '{interface}' is not supported on this platform; all its sockets will fail",
                    fmt::arg("interface", binding.name)));
        }
        break;
    }
}
} // namespace

void tr_session::check_bind_interface()
{
    // A named interface can be absent when its sockets are bound, or be
    // recreated under a new index later. Either leaves every bound socket
    // useless, so rebind when the setting no longer resolves as it did.
    if (auto const& name = settings_.bind_interface; tr_interface_binding::resolve(name) != interface_binding_) {
        auto const lock = unique_lock();
        tr_logAddInfo(
            fmt::format("Network interface '{interface}' changed; rebinding its sockets", fmt::arg("interface", name)));
        leave_network_binding();
        apply_network_bindings({ .interface_changed = true });
    } else if (lpd_ && lpd_->is_stale()) {
        // an interface can get its IPv4 address after it appears
        auto const lock = unique_lock();
        restart_lpd();
    }
}

void tr_session::leave_network_binding()
{
    // A pending stop happens now: from the next binding, its "stopped" would
    // tell the tracker that both addresses are the same peer.
    for (auto* const tor : torrents()) {
        if (tor->is_stopping()) {
            tor->stop_now();
        }
    }

    tr_peerMgrDisconnectAll(peer_mgr_.get());
    announcer_->leave_binding();
    port_forwarding_->bind_interface_changing();
}

void tr_session::apply_network_bindings(BindingChanges const& changes)
{
    bool const force = changes.force;
    bool const port_changed = changes.port_changed;
    bool const interface_changed = changes.interface_changed;
    auto const& new_settings = settings_;

    // Resolved before any socket is bound: if the interface appears or moves
    // while they are, on_now_timer() sees the difference and rebinds.
    // Other settings changes rebuild only some sockets or none, so they
    // must not hide a difference it has yet to see.
    if (force || interface_changed) {
        interface_binding_ = tr_interface_binding::resolve(new_settings.bind_interface);
        log_binding_policy(interface_binding_);
    }

    // before the fetches that this function starts on the new binding
    if (interface_changed) {
        web_->cancel_fetches();
    }

    bool const ipv4_changed = force || interface_changed || changes.bind_address_ipv4_changed;
    bool const ipv6_changed = force || interface_changed || changes.bind_address_ipv6_changed;

    // a query still in flight on the old binding must not refill the cache.
    // update_addr() asserts its protocol is supported, and the IP cache
    // marks one unsupported for good after EAFNOSUPPORT.
    for (auto const& [type, changed] : { std::pair{ TR_AF_INET, ipv4_changed }, std::pair{ TR_AF_INET6, ipv6_changed } }) {
        if (changed && has_ip_protocol(type)) {
            ip_cache_->invalidate(type);
            ip_cache_->update_addr(type);
        }
    }

    bool addr_changed = false;
    if (new_settings.tcp_enabled) {
        auto const listen = [this](auto& bound, tr_address_type const type) {
            bound.emplace(
                event_base(),
                bind_address(type),
                local_peer_port_,
                interface_binding_,
                &tr_session::onIncomingPeerConnection,
                this);
        };

        if (ipv4_changed || port_changed) {
            listen(bound_ipv4_, TR_AF_INET);
            addr_changed = true;
        }

        if (ipv6_changed || port_changed) {
            listen(bound_ipv6_, TR_AF_INET6);
            addr_changed = true;
        }
    } else {
        bound_ipv4_.reset();
        bound_ipv6_.reset();
        addr_changed = true;
    }

    if (interface_changed) {
        // a public port that NAT-PMP mapped on the old binding is gone
        advertised_peer_port_ = local_peer_port_;
    }

    if (force || changes.port_forwarding_changed) {
        tr_sessionSetPortForwardingEnabled(this, new_settings.port_forwarding_enabled);
    }

    // a mapping made over the old interface is gone, as one for an old port is
    if (interface_changed || port_changed) {
        port_forwarding_->local_port_changed();
    }

    if (interface_changed) {
        // the stops already went out with these IDs; the starts must not
        announcer_udp_->reset_connections();
    }

    bool const udp_core_rebuilt = !udp_core_ || force || addr_changed || port_changed || changes.utp_changed;
    if (udp_core_rebuilt) {
        // DHT uses the core's sockets, and libdht is process-global: the old
        // DHT must uninit before the new one inits, so it goes first.
        dht_.reset();
        if (interface_changed) {
            // its closed sockets would resend over the new core
            tr_utp_close(this);
        }
        // the old core must release the port before the new one binds it
        udp_core_.reset();
        // without a port, it opens no sockets: a binding that refuses them does so by design
        auto const udp_port = interface_binding_.refuses_sockets() ? tr_port{} : udpPort();
        udp_core_ = std::make_unique<tr_session::tr_udp_core>(*this, udp_port);
        if (interface_changed) {
            tr_utp_init(this);
        }
    }

    // Sends out announce messages with advertisedPeerPort(), so this
    // section needs to happen here after the peer port settings changes
    if (force || interface_changed || changes.lpd_changed) {
        restart_lpd();
    }

    // a binding that refuses the DHT's sockets does not refuse the system
    // resolver its bootstrap lookups use, so don't create one
    if (!new_settings.dht_enabled || interface_binding_.refuses_sockets()) {
        dht_.reset();
    } else if (!dht_) {
        start_dht();
    }
}

// ---

std::string tr_sessionGetBindInterface(tr_session const* session)
{
    TR_ASSERT(session != nullptr);

    // callable from any thread, e.g. a GUI's main thread
    auto const lock = session->unique_lock();
    return session->bind_interface();
}

void tr_sessionSetBindInterface(tr_session* session, std::string_view bind_interface)
{
    TR_ASSERT(session != nullptr);

    session->run_in_session_thread([session, bind_interface = std::string{ bind_interface }] {
        auto settings = session->settings_;
        settings.bind_interface = bind_interface;
        session->setSettings(std::move(settings), false);
    });
}
