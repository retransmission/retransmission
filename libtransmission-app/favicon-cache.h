// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility> // std::move()

#include <sigslot/signal.hpp>

namespace tr::app
{

class TorrentList;

namespace detail
{

// `FaviconCache`'s toolkit-free part: which sites to ask, the fetches, and the icons kept on disk.
class FaviconFetcher
{
public:
    struct Options {
        std::string user_cache_dir; // the user's cache folder, which holds a folder per app
        std::function<void(std::function<void()>)> run_on_ui_thread;
        // Whether a fetched response is `sitename`'s icon. Only an accepted one is kept.
        std::function<bool(std::string_view sitename, std::string_view bytes)> accept;
        std::chrono::seconds fetch_timeout = std::chrono::seconds{ 15 };
    };

    FaviconFetcher(TorrentList& torrents, Options options);
    ~FaviconFetcher();
    FaviconFetcher(FaviconFetcher&&) = delete;
    FaviconFetcher(FaviconFetcher const&) = delete;
    FaviconFetcher& operator=(FaviconFetcher&&) = delete;
    FaviconFetcher& operator=(FaviconFetcher const&) = delete;

    // the icon file's bytes that `sitename` has on disk; empty if none
    [[nodiscard]] std::string read_icon(std::string_view sitename) const;

    // The fetch of `sitename`'s icon ended, with or without one. Fired on the UI thread.
    sigslot::signal<std::string_view /*sitename*/> site_answered;

private:
    class Impl;
    std::unique_ptr<Impl> const impl_;
};

} // namespace detail

/**
 * Each tracker site's icon, kept on disk across launches.
 *
 * A site's icon is fetched when `torrents` first lists a tracker on it, from
 * that tracker's host. Each site is asked once, and its answer, icon or none,
 * is remembered across launches. Views look icons up by sitename, and update
 * a site's icon on `site_answered`. An icon on disk is decoded when a view first
 * asks for it.
 */
template<typename Icon>
class FaviconCache : private detail::FaviconFetcher
{
public:
    static constexpr auto Width = 16;
    static constexpr auto Height = 16;

    // the icon in `bytes`, or a default `Icon` if they aren't one
    using Decode = std::function<Icon(std::string_view bytes)>;

    // `run_on_ui_thread` queues a task for the UI thread's loop.
    // A task that runs after the cache is destroyed does nothing.
    FaviconCache(
        TorrentList& torrents,
        std::string_view const user_cache_dir,
        std::function<void(std::function<void()>)> const& run_on_ui_thread,
        Decode decode,
        std::chrono::seconds const fetch_timeout = std::chrono::seconds{ 15 })
        : FaviconFetcher{
            torrents,
            { .user_cache_dir = std::string{ user_cache_dir },
              .run_on_ui_thread = run_on_ui_thread,
              .accept = [this](std::string_view const sitename, std::string_view const bytes) { return keep(sitename, bytes); },
              .fetch_timeout = fetch_timeout }
        }
        , decode_{ std::move(decode) }
    {
    }

    // the icon of `sitename`; a default `Icon` until it is fetched, or if the site has none
    [[nodiscard]] Icon find(std::string_view const sitename) const
    {
        if (auto const iter = icons_.find(sitename); iter != std::end(icons_)) {
            return iter->second;
        }

        auto const bytes = read_icon(sitename);
        if (std::empty(bytes)) {
            return {};
        }

        // Remembered even if it doesn't decode, so it is read once:
        // another client may share the folder and keep icons this one can't read.
        return icons_.try_emplace(std::string{ sitename }, decode_(bytes)).first->second;
    }

    using FaviconFetcher::site_answered;

private:
    // a fetch's UI task, which runs only while the cache is alive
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
