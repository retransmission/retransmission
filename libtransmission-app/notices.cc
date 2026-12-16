// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/notices.h"

#include <algorithm> // std::ranges::sort()
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/crypto-utils.h" // tr_sha1_from_string()
#include "libtransmission/quark.h"
#include "libtransmission/string-utils.h" // tr_strv_sep()

#include "libtransmission-app/open-path.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

namespace
{

// an action key's first word; the torrent's info hash follows it
auto constexpr StartNowVerb = std::string_view{ "start-now" };
auto constexpr OpenVerb = std::string_view{ "open" };

void set_action(Notice& notice, Notice::Action const action, Torrent const& tor)
{
    notice.action = action;
    notice.action_key = fmt::format(
        "{:s} {:s}",
        action == Notice::Action::StartNow ? StartNowVerb : OpenVerb,
        tor.hash_string().sv());
}

} // namespace

std::vector<Notice> notices(Session const& session, Prefs const& prefs, TorrentList::Changes const& changes)
{
    auto const& torrents = session.torrents();
    auto ret = std::vector<Notice>{};

    if (prefs.get<bool>(TR_KEY_torrent_added_notification_enabled)) {
        for (auto const* const tor : torrents.find(changes.added)) {
            auto& notice = ret.emplace_back();
            notice.kind = Notice::Kind::Added;
            notice.names.emplace_back(tor->name());
            set_action(notice, Notice::Action::StartNow, *tor);
        }
    }

    if (auto const completed = torrents.find(changes.completed);
        !std::empty(completed) && prefs.get<bool>(TR_KEY_torrent_complete_notification_enabled)) {
        auto& notice = ret.emplace_back();
        notice.kind = Notice::Kind::Completed;
        notice.sound = prefs.get<bool>(TR_KEY_torrent_complete_sound_enabled);

        for (auto const* const tor : completed) {
            notice.names.emplace_back(tor->name());
        }
        std::ranges::sort(notice.names);

        if (std::size(completed) == 1U && can_open_path(session, *completed.front())) {
            set_action(notice, Notice::Action::Open, *completed.front());
        }
    }

    return ret;
}

std::string NoticeService::body(Notice const& notice) const
{
    auto ret = std::string{};

    for (auto const& name : notice.names) {
        if (!std::empty(ret)) {
            ret += '\n';
        }

        if (!body_markup) {
            ret += name;
            continue;
        }

        for (auto const ch : name) {
            switch (ch) {
            case '&':
                ret += "&amp;";
                break;
            case '<':
                ret += "&lt;";
                break;
            case '>':
                ret += "&gt;";
                break;
            default:
                ret += ch;
                break;
            }
        }
    }

    return ret;
}

std::optional<std::string> run_notice_action(Session& session, std::string_view action_key)
{
    auto const verb = tr_strv_sep(&action_key, ' ');
    auto const hash = tr_sha1_from_string(action_key);
    auto const* const tor = hash ? session.torrents().find(*hash) : nullptr;
    if (tor == nullptr) {
        return {};
    }

    if (verb == StartNowVerb) {
        session.send_torrent_verb(TR_KEY_torrent_start_now, { tor->id() });
    } else if (verb == OpenVerb) {
        return open_torrent_path(session, *tor);
    }

    return {};
}

} // namespace tr::app
