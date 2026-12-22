// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/favicon-cache.h"

#include <cstddef> // size_t
#include <deque>
#include <fstream>
#include <functional>
#include <map>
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

#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

using namespace std::literals;

namespace tr::app::detail
{

class FaviconFetcher::Impl
{
public:
    Impl(FaviconFetcher& owner, TorrentList& torrents, Options options)
        : owner_{ owner }
        , options_{ std::move(options) }
        , cache_dir_{ fmt::format("{:s}/{:s}", options_.user_cache_dir, TR_PROJ_APPNAME) }
        , icons_dir_{ fmt::format("{:s}/{:s}", cache_dir_, "favicons") }
        , scraped_sitenames_filename_{ fmt::format("{:s}/favicons-scraped.txt", cache_dir_) }
        , torrents_{ torrents }
    {
        scan_file_cache();

        for (auto const& tor : torrents_.torrents()) {
            fetch_sites(tor, Torrent::all_fields());
        }

        torrents_connection_ = torrents.changed.connect_scoped(&Impl::on_torrents_changed, this);
    }

    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    [[nodiscard]] std::string read_icon(std::string_view const sitename) const
    {
        auto contents = std::vector<char>{};
        if (!on_disk_.contains(sitename) || !tr_file_read(fmt::format("{:s}/{:s}", icons_dir_, sitename), contents)) {
            return {};
        }

        return { std::data(contents), std::size(contents) };
    }

private:
    struct WaitingFetch {
        std::string sitename;
        std::string url;
    };

    void on_torrents_changed(TorrentList::Changes const& changes)
    {
        for (auto const row : changes.inserted) {
            fetch_sites(torrents_[row], Torrent::all_fields());
        }

        for (auto const& change : changes.changed) {
            fetch_sites(torrents_[change.row], change.fields);
        }
    }

    // for the lists in `fields`
    void fetch_sites(Torrent const& tor, TorrentFieldSet const& fields)
    {
        auto const fetch_from = [this](auto const& trackers) {
            for (auto const& tracker : trackers) {
                // The sitename names a file, so parse it here rather than trust the session's.
                if (auto const url = tr_urlParse(tracker.announce.sv());
                    url && !std::empty(url->sitename) && !known_.contains(url->sitename)) {
                    fetch(std::string{ url->sitename }, url->host, url->port);
                }
            }
        };

        // the filter bar's icons
        if ((fields & Torrent::fields<TR_KEY_trackers>()).any()) {
            fetch_from(tor.trackers());
        }

        // the Trackers tab's, e.g. for the session's default trackers
        if ((fields & Torrent::fields<TR_KEY_tracker_stats>()).any()) {
            fetch_from(tor.tracker_stats());
        }
    }

    void fetch(std::string const& sitename, std::string_view const host, int const announce_port)
    {
        known_.emplace(sitename);

        auto& n_unanswered = in_flight_[sitename];
        auto const ask = [&](std::string_view const scheme, int const port, std::deque<WaitingFetch>& waiting) {
            for (auto const* const suffix : { "ico", "png", "gif", "jpg" }) {
                waiting.emplace_back(sitename, fmt::format("{:s}://{:s}:{:d}/favicon.{:s}", scheme, host, port, suffix));
                ++n_unanswered;
            }
        };
        ask("http"sv, 80, waiting_http_);
        ask("https"sv, 443, waiting_https_);
        if (announce_port != 80 && announce_port != 443) {
            ask("http"sv, announce_port, waiting_http_);
            ask("https"sv, announce_port, waiting_https_);
        }

        // tr_web starts a thread, so create it on first use
        if (!web_) {
            web_ = tr_web::create(mediator_);
        }

        fetch_waiting();
    }

    void scan_file_cache()
    {
        tr_sys_dir_create(cache_dir_, TR_SYS_DIR_CREATE_PARENTS, 0700);
        tr_sys_dir_create(icons_dir_, TR_SYS_DIR_CREATE_PARENTS, 0700);

        // sites already asked, so they aren't re-asked every launch
        if (auto ifs = std::ifstream{ scraped_sitenames_filename_ }; ifs.is_open()) {
            auto sitename = std::string{};
            while (std::getline(ifs, sitename)) {
                known_.emplace(sitename);
            }
        }

        // the icons are read and decoded when a view asks for one
        for (auto& sitename : tr_sys_dir_get_files(icons_dir_)) {
            known_.emplace(sitename);
            on_disk_.emplace(std::move(sitename));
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
        if (std::empty(contents) || code < 200 || code >= 300 || !options_.accept(sitename, contents)) {
            return false;
        }

        if (tr_file_save(fmt::format("{:s}/{:s}", icons_dir_, sitename), contents)) {
            on_disk_.emplace(sitename);
        }

        return true;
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
                    options_.run_on_ui_thread([this, alive, sitename, is_http, body = response.body, code = response.status] {
                        if (!alive.expired()) {
                            check_response(sitename, is_http, body, code);
                        }
                    });
                };
            web_->fetch({ std::move(fetch.url), std::move(on_fetch_response), nullptr, options_.fetch_timeout });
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
            owner_.site_answered(sitename);
        }
    }

    FaviconFetcher& owner_;
    Options const options_;
    std::string const cache_dir_;
    std::string const icons_dir_;
    std::string const scraped_sitenames_filename_;

    TorrentList const& torrents_;
    sigslot::scoped_connection torrents_connection_;

    std::set<std::string, std::less<>> known_; // the sites answered, or being fetched
    std::set<std::string, std::less<>> on_disk_; // the sites with an icon file

    std::map<std::string /*sitename*/, size_t /*n_unanswered*/, std::less<>> in_flight_;
    // fetches wait here for a free tr_web connection: in curl's queue they would spend their timeout
    std::deque<WaitingFetch> waiting_http_;
    std::deque<WaitingFetch> waiting_https_;
    size_t n_fetches_ = 0; // in tr_web, including those of answered sites
    size_t n_http_fetches_ = 0; // the plain-http part of n_fetches_

    // expires with the fetcher, which UI tasks can outlive
    std::shared_ptr<bool> const alive_ = std::make_shared<bool>();

    tr_web::Mediator mediator_;

    // ~tr_web() joins its curl thread, so fetch callbacks must not own it
    std::unique_ptr<tr_web> web_;
};

FaviconFetcher::FaviconFetcher(TorrentList& torrents, Options options)
    : impl_{ std::make_unique<Impl>(*this, torrents, std::move(options)) }
{
}

FaviconFetcher::~FaviconFetcher() = default;

std::string FaviconFetcher::read_icon(std::string_view const sitename) const
{
    return impl_->read_icon(sitename);
}

} // namespace tr::app::detail
