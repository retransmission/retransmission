// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/favicon-cache.h"

#include <array>
#include <cstddef> // size_t
#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility> // std::move()
#include <vector>

#include <fmt/format.h>

#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/macros.h> // TR_PROJ_APPNAME
#include <libtransmission/quark.h>
#include <libtransmission/web-utils.h>
#include <libtransmission/web.h>

#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

using namespace std::literals;

namespace tr::app::detail
{

class FaviconFetcher::Impl
{
public:
    Impl(FaviconFetcher& owner, Session& session, Options options)
        : owner_{ owner }
        , session_{ session }
        , options_{ std::move(options) }
        , icons_dir_{ fmt::format("{:s}/{:s}/favicons", options_.user_cache_dir, TR_PROJ_APPNAME) }
    {
        scan_file_cache();

        for (auto const& tor : session_.torrents().torrents()) {
            ask_sites(tor, Torrent::all_fields());
        }

        torrents_connection_ = session_.torrents().changed.connect_scoped(&Impl::on_torrents_changed, this);
        stopped_connection_ = session_.stopped.connect_scoped([this] {
            // no fetch in flight gets an answer now; the next session's torrents ask these sites again
            std::erase_if(known_, [this](auto const& sitename) { return asking_.contains(sitename); });
            asking_.clear();
            waiting_.clear();
        });
    }

    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    [[nodiscard]] std::string read_icon(std::string_view const sitename) const
    {
        auto contents = std::vector<char>{};
        if (!known_.contains(sitename) || !tr_file_read_optional(filename_of(sitename), contents)) {
            return {};
        }

        return { std::data(contents), std::size(contents) };
    }

private:
    // Sites asked at once. They share a `tr_web` with the session's announces, or with a daemon's RPCs,
    // so they leave half the connections it allows an HTTP proxy.
    static constexpr auto MaxSites = tr_web::MaxHostConnections / 2U;

    static constexpr auto Suffixes = std::to_array<std::string_view>({ "ico", "png", "gif", "jpg" });

    // a site being asked: one fetch at a time, for each suffix at each origin
    struct Site {
        std::string name;
        std::deque<std::string> origins; // the front one is being asked
        size_t suffix = 0; // an index into `Suffixes`
        bool replied = false; // whether a server did
    };

    void on_torrents_changed(TorrentList::Changes const& changes)
    {
        auto const& torrents = session_.torrents();

        for (auto const row : changes.inserted) {
            ask_sites(torrents[row], Torrent::all_fields());
        }

        for (auto const& change : changes.changed) {
            ask_sites(torrents[change.row], change.fields);
        }
    }

    // for the lists in `fields`
    void ask_sites(Torrent const& tor, TorrentFieldSet const& fields)
    {
        auto const ask_each = [this](auto const& trackers) {
            for (auto const& tracker : trackers) {
                if (known_.contains(tracker.sitename.sv())) {
                    continue;
                }

                // The sitename names a file, so parse it here rather than trust the session's.
                if (auto const url = tr_urlParse(tracker.announce.sv());
                    url && !std::empty(url->sitename) && !known_.contains(url->sitename)) {
                    ask(*url);
                }
            }
        };

        // the filter bar's icons
        if ((fields & Torrent::fields<TR_KEY_trackers>()).any()) {
            ask_each(tor.trackers());
        }

        // the Trackers tab's, e.g. for the session's default trackers
        if ((fields & Torrent::fields<TR_KEY_tracker_stats>()).any()) {
            ask_each(tor.tracker_stats());
        }
    }

    void ask(tr_url_parsed_t const& url)
    {
        known_.emplace(url.sitename);
        asking_.emplace(url.sitename);

        auto& origins = waiting_.emplace_back(std::string{ url.sitename }).origins;
        auto const add_origins = [&origins, &url](int const https_port, int const http_port) {
            origins.push_back(fmt::format("https://{:s}:{:d}", url.host, https_port));
            if (url.scheme != "https"sv) { // else plain http could show the user's cookies for the site
                origins.push_back(fmt::format("http://{:s}:{:d}", url.host, http_port));
            }
        };
        add_origins(443, 80);
        if (url.port != 80 && url.port != 443) {
            add_origins(url.port, url.port);
        }

        ask_waiting();
    }

    void scan_file_cache()
    {
        tr_sys_dir_create(icons_dir_, TR_SYS_DIR_CREATE_PARENTS, 0700);

        // Each site that answered has a file: its icon, or an empty file if it has none.
        // An icon is read and decoded when a view asks for it.
        for (auto& sitename : tr_sys_dir_get_files(icons_dir_)) {
            known_.emplace(std::move(sitename));
        }
    }

    [[nodiscard]] std::string filename_of(std::string_view const sitename) const
    {
        return fmt::format("{:s}/{:s}", icons_dir_, sitename);
    }

    // whether `response` is `sitename`'s icon, which the cache then keeps
    [[nodiscard]] bool accept(std::string_view const sitename, tr_web::FetchResponse const& response) const
    {
        return !std::empty(response.body) && response.status >= 200 && response.status < 300 &&
            options_.accept(sitename, response.body);
    }

    void ask_waiting()
    {
        while (!std::empty(waiting_) && std::size(asking_) - std::size(waiting_) < MaxSites) {
            auto site = std::move(waiting_.front());
            waiting_.pop_front();

            auto url = fmt::format("{:s}/favicon.{:s}", site.origins.front(), Suffixes[site.suffix]);
            session_.fetch(
                std::move(url),
                options_.fetch_timeout,
                [this, alive = std::weak_ptr{ alive_ }, site = std::move(site)](tr_web::FetchResponse const& response) {
                    if (!alive.expired()) {
                        on_response(site, response);
                    }
                });
        }
    }

    void on_response(Site site, tr_web::FetchResponse const& response)
    {
        site.replied |= !response.errmsg && response.status < 500; // a proxy that can't reach the site says 5xx

        auto const has_icon = accept(site.name, response);
        if (!has_icon) {
            // an origin that fails for one suffix, e.g. since no server is there, would fail for the others
            if (response.errmsg || ++site.suffix == std::size(Suffixes)) {
                site.origins.pop_front();
                site.suffix = 0U;
            }

            if (!std::empty(site.origins)) {
                waiting_.push_back(std::move(site)); // so a silent site holds up no other for long
                ask_waiting();
                return;
            }
        }

        if (site.replied) { // else the next launch asks again: this one may have had no network
            tr_file_save(filename_of(site.name), has_icon ? std::string_view{ response.body } : ""sv);
        }
        asking_.erase(site.name);
        ask_waiting();
        owner_.site_answered(site.name);
    }

    FaviconFetcher& owner_;
    Session& session_;
    Options const options_;
    std::string const icons_dir_;

    std::set<std::string, std::less<>> known_; // the sites answered, or being asked
    std::set<std::string, std::less<>> asking_; // the sites not answered yet
    std::deque<Site> waiting_; // those of `asking_` whose turn hasn't come

    // expires with the fetcher, which fetches can outlive
    std::shared_ptr<bool> const alive_ = std::make_shared<bool>();

    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection stopped_connection_;
};

FaviconFetcher::FaviconFetcher(Session& session, Options options)
    : impl_{ std::make_unique<Impl>(*this, session, std::move(options)) }
{
}

FaviconFetcher::~FaviconFetcher() = default;

std::string FaviconFetcher::read_icon(std::string_view const sitename) const
{
    return impl_->read_icon(sitename);
}

} // namespace tr::app::detail
