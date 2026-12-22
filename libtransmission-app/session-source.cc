// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

#include "libtransmission/quark.h"
#include "libtransmission/string-utils.h" // tr_strv_strip()
#include "libtransmission/web-utils.h" // tr_addressIsIP()

#include "libtransmission-app/option-ranges.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session-source.h"

namespace tr::app
{
namespace
{

// A host name, an IPv4 address, or an IPv6 one with or without its brackets and zone.
// Bytes past ASCII are allowed: they can spell an internationalized domain name.
[[nodiscard]] constexpr bool is_host_char(char const ch) noexcept
{
    auto const uch = static_cast<unsigned char>(ch);
    if (uch >= 0x80U) {
        return true;
    }

    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
        std::string_view{ "-._:[]%" }.contains(ch);
}

// An IPv6 address, with or without its brackets and zone, e.g. "[fe80::1%eth0]".
// It is the only host with a ':', so "example.com:9091" is not one.
[[nodiscard]] bool is_ipv6_address(std::string_view host)
{
    if (host.starts_with('[') || host.ends_with(']')) {
        if (!host.starts_with('[') || !host.ends_with(']')) {
            return false;
        }

        host.remove_prefix(1U);
        host.remove_suffix(1U);
    }

    host = host.substr(0U, host.find('%'));
    // `tr_addressIsIP()` takes an IPv4 address with a port too, which has only one ':'
    return std::ranges::count(host, ':') >= 2 && tr_addressIsIP(std::string{ host }.c_str());
}

} // namespace

SessionSource SessionSource::from_prefs(Prefs const& prefs)
{
    return SessionSource{
        .remote = prefs.get<bool>(TR_KEY_remote_session_enabled),
        .host = prefs.get<std::string>(TR_KEY_remote_session_host),
        .port = prefs.get<int>(TR_KEY_remote_session_port),
        .https = prefs.get<bool>(TR_KEY_remote_session_https),
        .url_base_path = prefs.get<std::string>(TR_KEY_remote_session_url_base_path),
        .requires_authentication = prefs.get<bool>(TR_KEY_remote_session_requires_authentication),
        .username = prefs.get<std::string>(TR_KEY_remote_session_username),
        .password = prefs.get<std::string>(TR_KEY_remote_session_password),
    };
}

void SessionSource::save(Prefs& prefs) const
{
    auto const source = normalized();
    prefs.set(TR_KEY_remote_session_enabled, source.remote);
    prefs.set(TR_KEY_remote_session_host, source.host);
    prefs.set(TR_KEY_remote_session_port, source.port);
    prefs.set(TR_KEY_remote_session_https, source.https);
    prefs.set(TR_KEY_remote_session_url_base_path, source.url_base_path);
    prefs.set(TR_KEY_remote_session_requires_authentication, source.requires_authentication);
    prefs.set(TR_KEY_remote_session_username, source.username);
    prefs.set(TR_KEY_remote_session_password, source.password);
}

SessionSource SessionSource::normalized() const
{
    auto source = *this;
    source.host = tr_strv_strip(host);
    source.url_base_path = tr_strv_strip(url_base_path);

    if (!source.url_base_path.starts_with('/')) {
        source.url_base_path.insert(0U, 1U, '/');
    }

    if (!source.url_base_path.ends_with('/')) {
        source.url_base_path += '/';
    }

    return source;
}

std::optional<SessionSource::Problem> SessionSource::problem() const
{
    if (!remote) {
        return {};
    }

    auto const source = normalized();

    if (std::empty(source.host)) {
        return Problem::NoHost;
    }

    if (!std::ranges::all_of(source.host, is_host_char) ||
        (source.host.find_first_of(":[]%") != std::string::npos && !is_ipv6_address(source.host))) {
        return Problem::BadHost;
    }

    if (source.port < RemoteSessionPortRange.min || source.port > RemoteSessionPortRange.max) {
        return Problem::BadPort;
    }

    if (source.requires_authentication && std::empty(source.username)) {
        return Problem::NoUsername;
    }

    return {};
}

bool SessionSource::starts_same_session_as(SessionSource const& that) const
{
    auto const lhs = normalized();
    auto const rhs = that.normalized();

    if (lhs.remote != rhs.remote) {
        return false;
    }

    if (!lhs.remote) {
        return true; // the one embedded session
    }

    if (lhs.host != rhs.host || lhs.port != rhs.port || lhs.https != rhs.https || lhs.url_base_path != rhs.url_base_path ||
        lhs.requires_authentication != rhs.requires_authentication) {
        return false;
    }

    return !lhs.requires_authentication || (lhs.username == rhs.username && lhs.password == rhs.password);
}

} // namespace tr::app
