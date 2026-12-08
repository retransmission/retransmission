// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // uint8_t
#include <optional>
#include <string>

namespace tr::app
{

class Prefs;

// Which session the app runs: an embedded one, or a daemon's, as the `remote_session_*`
// prefs name it. A client's connection dialog edits one and hands it to
// `Session::change_source()`.
struct SessionSource {
    // Why a source can't be applied, for a client to say which.
    enum class Problem : uint8_t {
        NoHost,
        BadHost, // has a character no host name or address has, e.g. a space, a '/' or a port's ':'
        BadPort, // outside `RemoteSessionPortRange`
        NoUsername, // authentication is required, so the daemon needs a user name
    };

    bool remote = false;
    std::string host;
    int port = 0;
    bool https = false;
    std::string url_base_path; // the daemon's `rpc_url`, e.g. "/transmission/"
    bool requires_authentication = false;
    std::string username;
    std::string password;

    [[nodiscard]] static SessionSource from_prefs(Prefs const& prefs);

    // writes every field, normalized, to the `remote_session_*` prefs
    void save(Prefs& prefs) const;

    // The fields as a session started from them reads them: `host` trimmed, and
    // `url_base_path` with a leading and a trailing '/', as the daemon's `rpc_url` has.
    [[nodiscard]] SessionSource normalized() const;

    // The first problem that keeps the normalized source from being applied.
    // A source that isn't remote has none: its remote fields are only kept for later.
    [[nodiscard]] std::optional<Problem> problem() const;

    // A dialog edits the remote fields only for a remote source,
    // and the user name and password only when authentication is required too.
    [[nodiscard]] constexpr bool has_remote_fields() const noexcept
    {
        return remote;
    }

    [[nodiscard]] constexpr bool has_credentials() const noexcept
    {
        return remote && requires_authentication;
    }

    // Whether a session started from this source is the one `that` starts: the same
    // embedded one, or the same daemon reached the same way, with the same credentials.
    // Compares the normalized sources, and ignores the fields neither one uses.
    [[nodiscard]] bool starts_same_session_as(SessionSource const& that) const;
};

} // namespace tr::app
