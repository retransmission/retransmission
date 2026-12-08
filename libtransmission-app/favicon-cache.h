// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility> // std::pair

#include <fmt/format.h>

#include <sigslot/signal.hpp>

#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/macros.h> // TR_PROJ_APPNAME
#include <libtransmission/quark.h>
#include <libtransmission/web-utils.h>
#include <libtransmission/web.h>

#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

/**
 * Each tracker site's icon, kept on disk across launches.
 *
 * A site's icon is fetched when `torrents` first lists a tracker on it, from
 * that tracker's host. Each site is asked once, and its answer, icon or none,
 * is remembered across launches. Views look icons up by sitename, and update
 * a site's icon on `site_answered`.
 */
template<typename Icon>
class FaviconCache
{
public:
    explicit FaviconCache(TorrentList& torrents)
        : cache_dir_{ fmt::format("{:s}/{:s}", user_cache_dir(), TR_PROJ_APPNAME) }
        , icons_dir_{ fmt::format("{:s}/{:s}", cache_dir_, "favicons") }
        , scraped_sitenames_filename_{ fmt::format("{:s}/favicons-scraped.txt", cache_dir_) }
        , torrents_{ torrents }
    {
        // before any view asks `find()`
        scan_file_cache();

        for (auto const& tor : torrents_.torrents()) {
            fetch_sites(tor);
        }

        torrents_connection_ = torrents.changed.connect_scoped(&FaviconCache::on_torrents_changed, this);
    }

    ~FaviconCache() = default;
    FaviconCache(FaviconCache&&) = delete;
    FaviconCache(FaviconCache const&) = delete;
    FaviconCache& operator=(FaviconCache&&) = delete;
    FaviconCache& operator=(FaviconCache const&) = delete;

    // the icon of `sitename`; a default `Icon` until it is fetched, or if the site has none
    [[nodiscard]] Icon find(std::string_view const sitename) const
    {
        auto const iter = icons_.find(sitename);
        return iter != std::end(icons_) ? iter->second : Icon{};
    }

    // The fetch of `sitename`'s icon ended, with or without one; `find()` tells which. Fired on the UI thread.
    sigslot::signal<std::string_view /*sitename*/> site_answered;

    static constexpr auto Width = 16;
    static constexpr auto Height = 16;

private:
    struct WaitingFetch {
        std::string sitename;
        std::string url;
    };

    [[nodiscard]] Icon create_from_file(std::string_view filename) const;
    [[nodiscard]] Icon create_from_data(void const* data, size_t datalen) const;
    // the user's cache folder, which holds a folder per app
    [[nodiscard]] std::string user_cache_dir() const;
    void add_to_ui_thread(std::function<void()> idlefunc);

    void on_torrents_changed(TorrentList::Changes const& changes)
    {
        for (auto const row : changes.inserted) {
            fetch_sites(torrents_[row]);
        }

        for (auto const& change : changes.changed) {
            if ((change.fields & Torrent::fields<TR_KEY_trackers>()).any()) {
                fetch_sites(torrents_[change.row]);
            }
        }
    }

    // fetches the icons of the sites of `tor`'s trackers
    void fetch_sites(Torrent const& tor)
    {
        for (auto const& tracker : tor.tracker_stats()) {
            // The sitename names a file, so parse it here rather than trust the session's.
            // A placeholder marks a site that is answered or being fetched.
            if (auto const url = tr_urlParse(tracker.announce.sv()); url && !icons_.contains(url->sitename)) {
                fetch(std::string{ url->sitename }, url->host, url->port);
            }
        }
    }

    // starts fetching the icon of `sitename` from `host`
    void fetch(std::string const& sitename, std::string_view const host, int const port)
    {
        icons_.try_emplace(sitename);

        // ports to try
        auto n_ports = 0;
        auto ports = std::array<int, 2>{};
        ports[n_ports++] = 80;
        if (port != 80) {
            ports[n_ports++] = port;
        }

        auto& n_unanswered = in_flight_[sitename];
        auto const queues = std::array{ std::pair{ "http", &waiting_http_ }, std::pair{ "https", &waiting_https_ } };
        for (auto i = 0; i < n_ports; ++i) {
            for (auto const& [scheme, waiting] : queues) {
                for (auto const* const suffix : { "ico", "png", "gif", "jpg" }) {
                    waiting->emplace_back(
                        sitename,
                        fmt::format("{:s}://{:s}:{:d}/favicon.{:s}", scheme, host, ports[i], suffix));
                    ++n_unanswered;
                }
            }
        }

        // tr_web starts a thread, so create it on first use
        if (!web_) {
            web_ = tr_web::create(mediator_);
        }

        fetch_waiting();
    }

    void scan_file_cache()
    {
        // ensure the folders exist
        tr_sys_dir_create(cache_dir_, TR_SYS_DIR_CREATE_PARENTS, 0700);
        tr_sys_dir_create(icons_dir_, TR_SYS_DIR_CREATE_PARENTS, 0700);

        // remember which hosts we've asked for a favicon so that we
        // don't re-ask them every time we start a new session
        if (auto ifs = std::ifstream{ scraped_sitenames_filename_ }; ifs.is_open()) {
            auto sitename = std::string{};
            while (std::getline(ifs, sitename)) {
                icons_.try_emplace(sitename);
            }
        }

        // load the cached favicons, keeping any that fail to decode: another client may share this folder
        for (auto const& sitename : tr_sys_dir_get_files(icons_dir_)) {
            auto icon = create_from_file(fmt::format("{:s}/{:s}", icons_dir_, sitename));
            if (!icon) { // `operator!`, since Qt's QPixmap has no bool conversion
                continue;
            }

            icons_[sitename] = std::move(icon);
        }
    }

    void mark_site_as_scraped(std::string_view sitename) const
    {
        if (auto ofs = std::ofstream{ scraped_sitenames_filename_, std::ios_base::out | std::ios_base::app }; ofs.is_open()) {
            ofs << sitename << '\n';
        }
    }

    // returns false if the response isn't an icon
    [[nodiscard]] bool cache_icon(std::string const& sitename, std::string const& contents, long const code)
    {
        if (std::empty(contents) || code < 200 || code >= 300) {
            return false;
        }

        auto icon = create_from_data(std::data(contents), std::size(contents));
        if (!icon) {
            return false;
        }

        // cache it in memory
        icons_[sitename] = std::move(icon);

        // cache it on disk
        tr_file_save(fmt::format("{:s}/{:s}", icons_dir_, sitename), contents);

        return true;
    }

    // a member function so tests can specialize it
    [[nodiscard]] static constexpr std::chrono::seconds fetch_timeout() noexcept
    {
        return std::chrono::seconds{ 15 };
    }

    void fetch_waiting()
    {
        while (n_fetches_ < tr_web::MaxTotalConnections) {
            // plain http may all go through one HTTP proxy, which curl can take from the environment
            auto const is_http = !std::empty(waiting_http_) && n_http_fetches_ < tr_web::MaxHostConnections;
            auto& waiting = is_http ? waiting_http_ : waiting_https_;
            if (std::empty(waiting)) {
                return;
            }

            auto fetch = std::move(waiting.front());
            waiting.pop_front();
            if (!in_flight_.contains(fetch.sitename)) { // already answered
                continue;
            }

            ++n_fetches_;
            if (is_http) {
                ++n_http_fetches_;
            }

            auto on_fetch_response =
                [this, alive = std::weak_ptr{ alive_ }, sitename = std::move(fetch.sitename), is_http](auto const& response) {
                    add_to_ui_thread([this, alive, sitename, is_http, body = response.body, code = response.status] {
                        if (!alive.expired()) {
                            check_response(sitename, is_http, body, code);
                        }
                    });
                };
            web_->fetch({ std::move(fetch.url), std::move(on_fetch_response), nullptr, fetch_timeout() });
        }
    }

    void check_response(std::string const& sitename, bool const is_http, std::string const& contents, long const code)
    {
        --n_fetches_;
        if (is_http) {
            --n_http_fetches_;
        }

        auto answered = false;
        if (auto const iter = in_flight_.find(sitename); iter != std::end(in_flight_)) { // not yet answered
            auto& n_unanswered = iter->second;
            --n_unanswered;
            if (cache_icon(sitename, contents, code) || n_unanswered == 0U) {
                mark_site_as_scraped(sitename);
                in_flight_.erase(iter);
                answered = true;
            }
        }

        fetch_waiting();

        if (answered) {
            site_answered(sitename);
        }
    }

    std::string const cache_dir_;
    std::string const icons_dir_;
    std::string const scraped_sitenames_filename_;

    TorrentList const& torrents_;
    sigslot::scoped_connection torrents_connection_;

    std::map<std::string /*sitename*/, Icon, std::less<>> icons_;

    std::map<std::string /*sitename*/, size_t /*n_unanswered*/, std::less<>> in_flight_;
    // Fetches wait here for a free tr_web connection.
    // Waiting in curl's queue instead would spend their timeout.
    std::deque<WaitingFetch> waiting_http_;
    std::deque<WaitingFetch> waiting_https_;
    size_t n_fetches_ = 0; // in tr_web, including those of answered sites
    size_t n_http_fetches_ = 0; // the plain-http part of n_fetches_

    // expires with the cache, which UI tasks can outlive
    std::shared_ptr<bool> const alive_ = std::make_shared<bool>();

    tr_web::Mediator mediator_;

    // ~tr_web() joins its curl thread, so fetch callbacks must not own it
    std::unique_ptr<tr_web> web_;
};

} // namespace tr::app
