// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::ranges::count()
#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint>
#include <ctime> // time_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility> // std::move
#include <vector>

#include <fmt/format.h>

#include <archive.h>
#include <archive_entry.h>

#include "libtransmission/transmission.h"

#include "libtransmission/announce-list.h"
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h" // tr_file_save()
#include "libtransmission/file.h" // tr_sys_path_remove()
#include "libtransmission/list-download.h"
#include "libtransmission/log.h"
#include "libtransmission/session.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h" // tr_pathbuf
#include "libtransmission/utils.h" // _(), tr_time()
#include "libtransmission/web-utils.h" // tr_webGetResponseStr()
#include "libtransmission/web.h"

using namespace std::literals;

namespace tr::list_download
{
namespace
{
using namespace std::chrono_literals;

// how often to automatically re-download a list
auto constexpr UpdateInterval = std::chrono::hours{ 24 * 7 };

// wait this long after startup before the first auto-update, so we don't
// hammer the network the instant the app launches
auto constexpr StartupDelay = std::chrono::seconds{ 60 };

// Read the first regular file out of `body`, transparently gunzipping it first,
// using whichever archive formats `configure` enables. Returns nullopt when
// `body` is none of those formats, so the caller can try a different format set,
// or when the file can't be read in full; `found` tells the two apart.
[[nodiscard]] std::optional<std::string> read_archive(
    std::string_view const body,
    size_t const max_size,
    bool& found,
    void (*configure)(struct archive*))
{
    auto* const arc = archive_read_new();
    if (arc == nullptr) {
        return {};
    }
    auto const arc_uniq = std::unique_ptr<struct archive, decltype(&archive_read_free)>{ arc, archive_read_free };
    archive_read_support_filter_gzip(arc);
    configure(arc);

    if (archive_read_open_memory(arc, std::data(body), std::size(body)) != ARCHIVE_OK) {
        return {};
    }

    struct archive_entry* entry = nullptr;
    for (;;) {
        // ARCHIVE_WARN still hands back a usable entry; only EOF or a fatal error stops us
        if (auto const header = archive_read_next_header(arc, &entry); header != ARCHIVE_OK && header != ARCHIVE_WARN) {
            break;
        }

        // a list is a single regular file; skip anything that isn't one
        // (directories, symlinks, ...) and take the first regular file we find
        if (archive_entry_filetype(entry) != AE_IFREG) {
            continue;
        }
        found = true;

        auto content = std::string{};
        content.reserve(std::size(body)); // exact for plain text, a lower bound once decompressed
        auto buf = std::array<char, 16U * 1024U>{};
        for (;;) {
            auto const n_read = archive_read_data(arc, std::data(buf), std::size(buf));
            if (n_read == 0) {
                break; // clean end of the entry
            }
            if (n_read < 0) {
                // decode error (corrupt or truncated stream): drop it so a
                // partial list isn't installed as if it were complete
                return {};
            }
            content.append(std::data(buf), static_cast<size_t>(n_read));
            if (std::size(content) > max_size) {
                // likely a decompression bomb; discard it entirely so a
                // truncated prefix isn't mistaken for a valid list
                tr_logAddWarn(
                    fmt::format(
                        "Downloaded list is larger than {limit} MiB; ignoring it",
                        fmt::arg("limit", max_size / (1024U * 1024U))));
                return {};
            }
        }
        return content;
    }

    // an empty body, or a gzip stream that holds nothing, is an empty list
    if (archive_format(arc) == ARCHIVE_FORMAT_EMPTY) {
        return std::string{};
    }
    return {};
}
} // namespace

// Decompress a downloaded list: txt, gz, tar, tgz, or zip. Other libarchive
// formats stay disabled -- we don't need them and they widen the attack surface.
std::optional<std::string> decompress(std::string_view const body, size_t const max_size)
{
    // Container formats first, then raw: libarchive's raw reader can't safely
    // share a reader with tar/zip, so plain/gzip take a separate fallback pass.
    // It runs only if tar/zip found no file, since it would read a broken
    // archive's own bytes as the list.
    auto found = false;
    auto content = read_archive(body, max_size, found, [](struct archive* arc) {
        archive_read_support_format_tar(arc);
        archive_read_support_format_zip(arc);
    });
    if (!found) {
        content = read_archive(body, max_size, found, [](struct archive* arc) {
            archive_read_support_format_raw(arc);
            archive_read_support_format_empty(arc); // for zero bytes, which raw won't open
        });
    }
    return content;
}

// Per-request state, kept alive by the tr_web fetch callback during the fetch.
// Its waiters are the callers this fetch answers: whoever started it, plus any
// inherited from a request it superseded.
struct Pending {
    Updater* updater = nullptr;
    std::vector<tr_list_update_func> waiters;
};

namespace
{
// Answer a request's waiters and clear them, so no caller is answered twice.
void deliver(Pending& pending, tr_list_update_result const& result)
{
    for (auto const& on_done : std::exchange(pending.waiters, {})) {
        if (on_done) {
            on_done(result);
        }
    }
}
} // namespace

void Updater::finish_request(tr_web::FetchResponse const& response, std::shared_ptr<Pending> const& pending)
{
    // already delivered, superseded, or cancelled -- nothing left to do
    if (std::empty(pending->waiters)) {
        return;
    }

    auto& mediator = pending->updater->mediator_;
    auto result = tr_list_update_result{};

    if (response.errmsg || response.status != 200) {
        result.status = tr_list_update_status::DownloadError;
        auto const msgs = mediator.messages();
        result.message = response.errmsg ? fmt::format(
                                               fmt::runtime(msgs.fetch_failed_errmsg),
                                               fmt::arg("errmsg", *response.errmsg),
                                               fmt::arg("error", tr_webGetResponseStr(response.status)),
                                               fmt::arg("error_code", response.status)) :
                                           fmt::format(
                                               fmt::runtime(msgs.fetch_failed),
                                               fmt::arg("error", tr_webGetResponseStr(response.status)),
                                               fmt::arg("error_code", response.status));
        deliver(*pending, result);
        return;
    }

    auto const content = decompress(response.body, mediator.max_size());
    if (!content) {
        // couldn't decompress the body; leave the existing list in place
        result.status = tr_list_update_status::InvalidData;
        deliver(*pending, result);
        return;
    }

    // Defer to the parser for the verdict; the download path deliberately
    // doesn't inspect the payload itself.
    auto error = std::string{};
    auto const n_entries = mediator.set_content(*content, error);
    if (n_entries) {
        result.status = tr_list_update_status::Ok;
        result.n_entries = *n_entries;
        // Push an armed auto-update timer out to a full interval before deliver() can tear down Updater.
        pending->updater->on_update_succeeded();
    } else if (!std::empty(error)) {
        // couldn't write the downloaded content to disk
        result.status = tr_list_update_status::SaveError;
        result.message = std::move(error);
    } else {
        // the content isn't a valid list; leave the existing list in place
        result.status = tr_list_update_status::InvalidData;
    }

    deliver(*pending, result);
}

Updater::Updater(Mediator& mediator)
    : mediator_{ mediator }
    , timer_{ mediator.timer_maker().create([this] { on_auto_update_timer(); }) }
{
}

Updater::Updater(std::unique_ptr<Mediator> mediator)
    : owned_mediator_{ std::move(mediator) }
    , mediator_{ *owned_mediator_ }
    , timer_{ mediator_.timer_maker().create([this] { on_auto_update_timer(); }) }
{
}

Updater::~Updater()
{
    // Answer whoever still waits on an in-flight fetch, e.g. an RPC client's list update.
    // Drop `alive_` first so our own auto-update waiter skips logging on shutdown.
    alive_.reset();
    if (auto const pending = latest_.lock()) {
        // A status without a message: composing one allocates, and a
        // destructor has no way to report allocation failure.
        auto const result = tr_list_update_result{
            .status = tr_list_update_status::DownloadError,
            .n_entries = 0U,
            .message = {},
        };
        deliver(*pending, result);
    }
}

void Updater::update(tr_list_update_func on_done)
{
    // Supersede any in-flight request so only the newest one updates the
    // list. The older fetch still runs, since tr_web doesn't have an abort
    // API, but taking its waiters both silences it and moves those callers
    // onto the update that wins.
    auto waiters = std::vector<tr_list_update_func>{};
    if (auto const previous = latest_.lock()) {
        waiters = std::exchange(previous->waiters, {});
    }
    waiters.push_back(std::move(on_done));

    auto const pending = std::make_shared<Pending>(Pending{ .updater = this, .waiters = std::move(waiters) });
    latest_ = pending;
    auto options = tr_web::FetchOptions{
        mediator_.url(),
        [pending](tr_web::FetchResponse const& response) { finish_request(response, pending); },
        nullptr,
    };
    options.max_file_size = mediator_.max_size();
    mediator_.fetch(std::move(options));
}

void Updater::cancel() noexcept
{
    if (auto const pending = latest_.lock()) {
        pending->waiters.clear();
    }
}

void Updater::update_timer()
{
    if (std::empty(mediator_.url()) || !mediator_.updates_enabled()) {
        timer_->stop();
        timer_armed_ = false;
        return;
    }

    auto const now = std::chrono::seconds{ tr_time() };
    auto const due = std::chrono::seconds{ mediator_.mtime() } + UpdateInterval;
    auto const wait = due > now + StartupDelay ? due - now : StartupDelay;
    // tr::Timer::start() ignores a running timer, so a restart is stop then start.
    timer_->stop();
    timer_->start_single_shot(wait);
    timer_armed_ = true;
}

void Updater::on_update_succeeded()
{
    if (timer_armed_ && !std::empty(mediator_.url()) && mediator_.updates_enabled()) {
        timer_->stop();
        timer_->start_single_shot(UpdateInterval);
    }
}

void Updater::on_auto_update_timer()
{
    if (std::empty(mediator_.url()) || !mediator_.updates_enabled()) {
        timer_armed_ = false;
        return;
    }

    // Re-arm for the next interval before update() regardless of this attempt's outcome,
    // so a broken URL retries on the normal cadence instead of hot-looping, and so
    // synchronous fetch completion cannot touch destroyed or disarmed state.
    timer_->stop();
    timer_->start_single_shot(UpdateInterval);
    timer_armed_ = true;

    update([this, alive = std::weak_ptr{ alive_ }](tr_list_update_result const& result) {
        if (alive.expired()) {
            return;
        }

        if (result.status == tr_list_update_status::Ok) {
            tr_logAddInfo(fmt::format(fmt::runtime(mediator_.messages().auto_updated), fmt::arg("count", result.n_entries)));
        } else if (!std::empty(result.message)) {
            tr_logAddWarn(std::string{ result.message });
        } else {
            tr_logAddWarn(std::string{ mediator_.messages().auto_update_failed });
        }
    });
}

namespace
{
[[nodiscard]] bool save_list(std::string_view const filename, std::string_view const content, std::string& error)
{
    auto err = tr_error{};
    if (tr_file_save(filename, content, &err)) {
        return true;
    }

    error = fmt::format(
        fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
        fmt::arg("path", filename),
        fmt::arg("error", err.message()),
        fmt::arg("error_code", err.code()));
    return false;
}

[[nodiscard]] std::optional<size_t> install_blocklist(tr_session& session, std::string_view const content, std::string& error)
{
    // tr_blocklistSetContent() needs a source file, so persist the decompressed
    // content into a tmpfile first, then clean it up.
    auto const filename = tr_pathbuf{ session.configDir(), "/blocklist.tmp"sv };
    if (!save_list(filename, content, error)) {
        return std::nullopt;
    }

    auto const n_rules = tr_blocklistSetContent(&session, filename);
    tr_sys_path_remove(filename);
    return n_rules;
}

[[nodiscard]] std::optional<size_t> install_default_trackers(
    tr_session& session,
    std::string_view const content,
    std::string& error)
{
    // Cap lines before parsing, then trackers and bytes before every public
    // torrent deduplicates them against its own announce list.
    static auto constexpr MaxLines = 2000;
    static auto constexpr MaxTrackers = size_t{ 500U };
    static auto constexpr MaxKiB = size_t{ 64U };

    if (std::ranges::count(content, '\n') + (content.ends_with('\n') ? 0 : 1) > MaxLines) {
        tr_logAddWarn(
            fmt::format("Downloaded tracker list has more than {limit} lines; ignoring it", fmt::arg("limit", MaxLines)));
        return std::nullopt;
    }

    auto trackers = tr_announce_list{};
    auto const serialized = trackers.parse_lenient(content, MaxTrackers) ? std::optional{ trackers.to_string() } : std::nullopt;
    if (!serialized || std::size(*serialized) > MaxKiB * 1024U) {
        tr_logAddWarn(
            fmt::format(
                "Downloaded tracker list has more than {max_trackers} trackers or {max_kib} KiB of them; ignoring it",
                fmt::arg("max_trackers", MaxTrackers),
                fmt::arg("max_kib", MaxKiB)));
        return std::nullopt;
    }

    if (std::empty(trackers)) {
        return std::nullopt;
    }

    // Save only usable trackers; a session that may not write its config dir uses them unsaved.
    auto mtime = tr_time();
    if (session.mayWriteConfigDir()) {
        auto const filename = session.downloaded_default_trackers_filename();
        if (!save_list(filename, *serialized, error)) {
            return std::nullopt;
        }
        if (auto const info = tr_sys_path_get_info(filename)) {
            mtime = info->last_modified_at;
        }
    }

    auto const n_trackers = std::size(trackers);
    session.set_downloaded_default_trackers(std::move(trackers), mtime);
    return n_trackers;
}

class SessionMediator final : public Updater::Mediator
{
public:
    enum class Kind : uint8_t {
        Blocklist,
        DefaultTrackers,
    };

    SessionMediator(tr_session& session, Kind const kind) noexcept
        : session_{ session }
        , kind_{ kind }
    {
    }

    void fetch(tr_web::FetchOptions&& options) override
    {
        session_.fetch(std::move(options));
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() noexcept override
    {
        return session_.timerMaker();
    }

    [[nodiscard]] time_t mtime() const override
    {
        return is_blocklist() ? session_.blocklist_mtime() : session_.downloaded_default_trackers_mtime();
    }

    [[nodiscard]] std::string url() const override
    {
        auto const lock = session_.unique_lock();
        return is_blocklist() ? session_.blocklistUrl() : session_.default_trackers_url();
    }

    [[nodiscard]] constexpr size_t max_size() const noexcept override
    {
        return is_blocklist() ? 128U * 1024U * 1024U : 1024U * 1024U;
    }

    [[nodiscard]] std::optional<size_t> set_content(std::string_view const content, std::string& error) override
    {
        return is_blocklist() ? install_blocklist(session_, content, error) :
                                install_default_trackers(session_, content, error);
    }

    [[nodiscard]] bool updates_enabled() const override
    {
        auto const lock = session_.unique_lock();
        return is_blocklist() ? (session_.blocklist_enabled() && session_.blocklist_updates_enabled()) :
                                (session_.default_trackers_url_enabled() && session_.default_trackers_updates_enabled());
    }

    [[nodiscard]] Updater::Messages messages() const override
    {
        if (is_blocklist()) {
            return {
                .fetch_failed = _("Couldn't fetch blocklist: {error} ({error_code})"),
                .fetch_failed_errmsg = _("Couldn't fetch blocklist: {errmsg}, response code: {error} ({error_code})"),
                .auto_updated = "Automatically updated blocklist, which now has {count} rules",
                .auto_update_failed = "Couldn't update blocklist",
            };
        }

        return {
            .fetch_failed = _("Couldn't fetch default trackers: {error} ({error_code})"),
            .fetch_failed_errmsg = _("Couldn't fetch default trackers: {errmsg}, response code: {error} ({error_code})"),
            .auto_updated = "Automatically downloaded {count} default trackers",
            .auto_update_failed = "Couldn't update default trackers",
        };
    }

private:
    [[nodiscard]] constexpr bool is_blocklist() const noexcept
    {
        return kind_ == Kind::Blocklist;
    }

    tr_session& session_;
    Kind const kind_;
};
} // namespace

std::unique_ptr<Updater> make_blocklist_updater(tr_session& session)
{
    return std::make_unique<Updater>(std::make_unique<SessionMediator>(session, SessionMediator::Kind::Blocklist));
}

std::unique_ptr<Updater> make_default_trackers_updater(tr_session& session)
{
    return std::make_unique<Updater>(std::make_unique<SessionMediator>(session, SessionMediator::Kind::DefaultTrackers));
}
} // namespace tr::list_download

// --- tr_session

void tr_session::on_blocklist_settings_changed()
{
    run_in_session_thread([this] {
        if (auto* const updater = blocklist_updater()) {
            updater->update_timer();
        }
    });
}

void tr_session::on_default_trackers_settings_changed()
{
    run_in_session_thread([this] {
        if (auto* const updater = default_trackers_updater()) {
            updater->update_timer();
        }
    });
}

// --- C API

void tr_blocklistUpdate(tr_session* const session, tr_list_update_func on_done)
{
    TR_ASSERT(session != nullptr);
    session->run_in_session_thread([session, on_done = std::move(on_done)] mutable {
        if (auto* const updater = session->blocklist_updater()) {
            updater->update(std::move(on_done));
        } else if (on_done) {
            on_done({ .status = tr_list_update_status::DownloadError, .n_entries = 0U, .message = {} });
        }
    });
}

void tr_blocklistUpdateCancel(tr_session* const session)
{
    TR_ASSERT(session != nullptr);
    session->run_in_session_thread([session] {
        if (auto* const updater = session->blocklist_updater()) {
            updater->cancel();
        }
    });
}

time_t tr_blocklistGetMTime(tr_session const* session)
{
    TR_ASSERT(session != nullptr);
    return session->blocklist_mtime();
}

void tr_blocklistSetUpdatesEnabled(tr_session* session, bool enabled)
{
    TR_ASSERT(session != nullptr);
    session->set_blocklist_updates_enabled(enabled);
}
