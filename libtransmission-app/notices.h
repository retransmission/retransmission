// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // uint8_t
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "libtransmission-app/torrent-list.h"

namespace tr::app
{

class Prefs;
class Session;

// A desktop notification that torrents were added or completed.
// Each client words it and sends it through its own notification service.
struct Notice {
    enum class Kind : uint8_t {
        Added,
        Completed,
    };

    // what the notice offers to do with its torrent
    enum class Action : uint8_t {
        None,
        StartNow,
        Open, // the torrent's file, or its folder, as `open_torrent_path()` picks
    };

    Kind kind = Kind::Added;
    std::vector<std::string> names; // the torrents', sorted
    Action action = Action::None;
    // What a notification service reports when the user picks `action`, for `run_notice_action()`.
    // It names the torrent by info hash, so the action never reaches a torrent that took over its id.
    std::string action_key;
    bool sound = false; // with the completion sound

    [[nodiscard]] bool operator==(Notice const&) const = default;
};

// The notices for one `TorrentList` update that the prefs ask for: one for each torrent added,
// and one for every torrent that completed. An added torrent's notice offers to start it now.
// A completion notice that names one torrent offers to open it, when `can_open_path()`;
// one that names several offers nothing.
[[nodiscard]] std::vector<Notice> notices(Session const& session, Prefs const& prefs, TorrentList::Changes const& changes);

// What a client's notification service (org.freedesktop.Notifications) supports, from its
// `GetCapabilities` reply, and so what the client's `Notify` for a notice sends.
struct NoticeService {
    bool actions = false; // shows a notice's action
    bool body_markup = false; // parses a body as markup

    // Records `capability`, one of the reply's.
    constexpr void add_capability(std::string_view const capability) noexcept
    {
        if (capability == "actions") {
            actions = true;
        } else if (capability == "body-markup") {
            body_markup = true;
        }
    }

    // whether `Notify` offers `notice`'s action
    [[nodiscard]] constexpr bool offers_action(Notice const& notice) const noexcept
    {
        return actions && notice.action != Notice::Action::None;
    }

    // The `Notify` body for `notice`: its names, one per line, escaped when the service
    // parses markup, so that a name with '&' or '<' shows as it is.
    [[nodiscard]] std::string body(Notice const& notice) const;
};

// Runs the action that a notice's `action_key` names, if the session still has that torrent.
// Returns the path to open, for `Open`.
std::optional<std::string> run_notice_action(Session& session, std::string_view action_key);

} // namespace tr::app
