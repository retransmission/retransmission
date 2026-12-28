// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <ctime> // time_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant> // std::monostate

#include "libtransmission/types.h" // tr_list_update_func
#include "libtransmission/web.h" // tr_web::FetchOptions

struct tr_session;

namespace tr
{
class Timer;
class TimerMaker;
} // namespace tr

namespace tr::list_download
{
// opaque per-request state; defined in list-download.cc
struct Pending;

// Peel off any container/compressor a list provider might wrap a list in
// (gzip, tar (possibly gzipped), zip) and return the first regular file's
// contents; a plain, unwrapped list is returned as-is. Returns nullopt when
// that file can't be read in full: a corrupt or truncated archive, or a list
// past `max_size`. Exposed here so the format matrix can be tested directly,
// without a session or a download.
[[nodiscard]] std::optional<std::string> decompress(std::string_view body, size_t max_size);

// Downloads a list from its URL, decompresses it (see decompress()), installs
// the result, and reports the outcome. Also owns the periodic auto-update timer.
// Session thread only.
class Updater
{
public:
    // How one list's messages read, as fmt format strings. The ones a user
    // sees come from _(), so they get translated.
    struct Messages {
        std::string_view fetch_failed; // {error}, {error_code}
        std::string_view fetch_failed_errmsg; // {errmsg}, {error}, {error_code}
        std::string_view auto_updated; // logged; {count}
        std::string_view auto_update_failed; // logged
    };

    // Seam to the outside world. A session mediator in production, a mock in tests.
    struct Mediator {
        virtual ~Mediator() = default;

        virtual void fetch(tr_web::FetchOptions&& options) = 0;
        [[nodiscard]] virtual time_t mtime() const = 0;
        [[nodiscard]] virtual std::string url() const = 0;
        [[nodiscard]] constexpr virtual size_t max_size() const noexcept = 0;
        // Install `content` as the list and return its entry count. Returns
        // nullopt on failure: `error` is set when the content couldn't be
        // saved, and left empty when it isn't a valid list.
        [[nodiscard]] virtual std::optional<size_t> set_content(std::string_view content, std::string& error) = 0;
        // whether to re-download the list periodically
        [[nodiscard]] virtual bool updates_enabled() const = 0;
        [[nodiscard]] virtual Messages messages() const = 0;
        [[nodiscard]] virtual tr::TimerMaker& timer_maker() noexcept = 0;
    };

    explicit Updater(Mediator& mediator);
    explicit Updater(std::unique_ptr<Mediator> mediator);
    Updater(Updater const&) = delete;
    Updater(Updater&&) = delete;
    Updater& operator=(Updater const&) = delete;
    Updater& operator=(Updater&&) = delete;
    ~Updater();

    // Start a one-shot update. `on_done` is invoked exactly once, on the
    // session thread, with the outcome of the update that installs a list: if a
    // newer update() takes over first, `on_done` waits for that one instead. It
    // is not invoked at all if cancel() is called first.
    // If the Updater is destroyed first, `on_done` gets a DownloadError.
    void update(tr_list_update_func on_done);

    // Abandon the most recent in-flight update: its `on_done` will not fire.
    void cancel() noexcept;

    // (Re)arm or disarm the periodic auto-update timer to match the current
    // settings (URL set + updates enabled).
    void update_timer();

    [[nodiscard]] constexpr bool is_auto_update_armed() const noexcept
    {
        return timer_armed_;
    }

private:
    static void finish_request(tr_web::FetchResponse const& response, std::shared_ptr<Pending> const& pending);
    void on_auto_update_timer();
    void on_update_succeeded();

    std::unique_ptr<Mediator> owned_mediator_; // declared before mediator_ so it outlives timer_ and ~Updater
    Mediator& mediator_;
    std::unique_ptr<tr::Timer> timer_;
    std::weak_ptr<Pending> latest_;
    std::shared_ptr<std::monostate> alive_ = std::make_shared<std::monostate>();
    bool timer_armed_ = false;
};

[[nodiscard]] std::unique_ptr<Updater> make_blocklist_updater(tr_session& session);
[[nodiscard]] std::unique_ptr<Updater> make_default_trackers_updater(tr_session& session);

} // namespace tr::list_download
