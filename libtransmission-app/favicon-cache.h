// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <cstddef> // size_t
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility> // std::move()
#include <vector>

#include <sigslot/signal.hpp>

#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

struct tr_url_parsed_t;
struct tr_web_fetch_response;

namespace tr::app
{

class Session;

namespace detail
{

// `FaviconCache`'s toolkit-free part: which sites to ask, the fetches, and the icons kept on disk.
class FaviconFetcher
{
public:
    // keeps `bytes`, a fetched response, if they are `sitename`'s icon; else returns false
    using Keep = std::function<bool(std::string_view sitename, std::string_view bytes)>;

    // `user_cache_dir` is the user's cache folder, which holds a folder per app
    FaviconFetcher(Session& session, std::string_view user_cache_dir, Keep keep, std::chrono::seconds fetch_timeout);
    ~FaviconFetcher() = default;
    FaviconFetcher(FaviconFetcher&&) = delete;
    FaviconFetcher(FaviconFetcher const&) = delete;
    FaviconFetcher& operator=(FaviconFetcher&&) = delete;
    FaviconFetcher& operator=(FaviconFetcher const&) = delete;

    [[nodiscard]] std::string read_icon(std::string_view sitename) const;

    // The fetch of `sitename`'s icon ended, with or without one. Fired on the UI thread.
    sigslot::signal<std::string_view /*sitename*/> site_answered;

private:
    // a site being asked: one fetch at a time, for each suffix at each origin
    struct Site {
        std::string name;
        std::vector<std::string> origins; // the front one is being asked
        size_t suffix = 0; // an index into the suffixes
        bool replied = false; // whether a server did
    };

    void on_torrents_changed(TorrentList::Changes const& changes);
    void ask_sites(Torrent const& tor, TorrentFieldSet const& fields); // for the lists in `fields`
    void ask(tr_url_parsed_t const& url);
    void ask_waiting();
    void on_response(Site site, tr_web_fetch_response const& response);

    [[nodiscard]] bool is_known(std::string_view sitename) const noexcept
    {
        return known_.contains(sitename) || asking_.contains(sitename);
    }

    [[nodiscard]] std::string filename_of(std::string_view sitename) const;

    Session& session_;
    std::string const icons_dir_;
    Keep const keep_;
    std::chrono::seconds const fetch_timeout_;

    std::set<std::string, std::less<>> known_; // the sites answered
    std::set<std::string, std::less<>> asking_; // the sites not answered yet
    std::deque<Site> waiting_; // those of `asking_` whose turn hasn't come

    // expires with the fetcher, which fetches can outlive
    std::shared_ptr<bool> const alive_ = std::make_shared<bool>();

    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection stopped_connection_;
};

} // namespace detail

// Each tracker site's icon, kept on disk across launches. A site is asked once, from the host
// of its first tracker in the session's torrents, and its answer, icon or none, is remembered.
// One whose servers never reply, e.g. for want of a network, is asked again at the next launch.
// An icon on disk is decoded when a view first asks for it.
template<typename Icon>
class FaviconCache : private detail::FaviconFetcher
{
public:
    static constexpr auto Width = 16;
    static constexpr auto Height = 16;

    // the icon in `bytes`, or a default `Icon` if they aren't one
    using Decode = std::function<Icon(std::string_view bytes)>;

    FaviconCache(
        Session& session,
        std::string_view const user_cache_dir,
        Decode decode,
        std::chrono::seconds const fetch_timeout = std::chrono::seconds{ 15 })
        : FaviconFetcher{
            session,
            user_cache_dir,
            [this](std::string_view const sitename, std::string_view const bytes) { return keep(sitename, bytes); },
            fetch_timeout,
        }
        , decode_{ std::move(decode) }
    {
    }

    [[nodiscard]] Icon find(std::string_view const sitename) const
    {
        if (auto const iter = icons_.find(sitename); iter != std::end(icons_)) {
            return iter->second;
        }

        // Remembered even if it can't be read or decoded, so it is read once:
        // another client may share the folder and keep icons this one can't read.
        auto const bytes = read_icon(sitename);
        return icons_.try_emplace(std::string{ sitename }, std::empty(bytes) ? Icon{} : decode_(bytes)).first->second;
    }

    using FaviconFetcher::site_answered;

private:
    [[nodiscard]] bool keep(std::string_view const sitename, std::string_view const bytes)
    {
        auto icon = decode_(bytes);
        if (!icon) { // `operator!`, since Qt's QPixmap has no bool conversion
            return false;
        }

        icons_.insert_or_assign(std::string{ sitename }, std::move(icon));
        return true;
    }

    Decode const decode_;
    mutable std::map<std::string /*sitename*/, Icon, std::less<>> icons_; // as decoded
};

} // namespace tr::app
