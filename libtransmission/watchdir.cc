// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cerrno>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#define LIBTRANSMISSION_WATCHDIR_MODULE

#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/log.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/watchdir-base.h"

using namespace std::literals;

namespace tr
{
namespace
{

[[nodiscard]] std::optional<tr_sys_path_info> regularFileInfo(std::string_view const dir, std::string_view const name)
{
    auto const path = tr_pathbuf{ dir, '/', name };

    auto error = tr_error{};
    auto const info = tr_sys_path_get_info(path, 0, &error);
    if (error && !error.is_enoent()) {
        tr_logAddWarn(
            fmt::format(
                "Skipping '{path}': {error} ({error_code})",
                fmt::arg("path", path),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
    }

    return info && info->isFile() ? info : std::nullopt;
}

[[nodiscard]] bool isReadable(std::string_view const dir, std::string_view const name)
{
    auto const fd = tr_sys_file_open(tr_pathbuf{ dir, '/', name }, TR_SYS_FILE_READ, 0);
    if (fd == TR_BAD_SYS_FILE) {
        return false;
    }

    auto byte = char{};
    auto const ok = tr_sys_file_read(fd, &byte, sizeof(byte), nullptr);
    tr_sys_file_close(fd);
    return ok;
}

} // namespace

namespace impl
{

void BaseWatchdir::processFile(std::string_view const basename, bool const is_retry)
{
    if (handled_.contains(basename)) {
        return;
    }

    auto const file = regularFileInfo(dirname_, basename);
    if (!file) {
        forgetFile(basename);
        return;
    }

    auto stamp = Stamp{ file->last_changed_at, file->size };
    if (auto const iter = pending_.find(basename); !is_retry && iter != std::end(pending_) && iter->second.stamp == stamp) {
        return;
    }

    // an error that ends by itself, e.g. a share's, leaves the file's own stamp as it was
    auto const is_readable = isReadable(dirname_, basename);
    if (!is_readable) {
        stamp = {};
    }

    auto const action = is_readable ? callback_(dirname_, basename) : Action::Retry;
    tr_logAddDebug(fmt::format("{:s} '{:s}'", action == Action::Done ? "Done with" : "Will retry", basename));
    if (action == Action::Done) {
        forgetFile(basename);
        handled_.emplace(basename);
        return;
    }

    auto& pending = pending_[std::string{ basename }];
    if (pending.stamp != stamp) {
        pending = { .stamp = stamp };
    } else if (++pending.n_retries == MaxRetries) {
        tr_logAddWarn(fmt::format("Couldn't add torrent file '{path}'", fmt::arg("path", basename)));
        if (is_readable) {
            return;
        }
    }

    retry_timer_->start_single_shot(RetryInterval);
}

void BaseWatchdir::onRetryTimer()
{
    auto due = std::vector<std::string>{}; // a copy, since processFile() may forget one
    for (auto const& [basename, pending] : pending_) {
        if (pending.n_retries < MaxRetries || pending.stamp == Stamp{}) {
            due.push_back(basename);
        }
    }

    for (auto const& basename : due) {
        processFile(basename, true);
    }
}

void BaseWatchdir::forgetFile(std::string_view const basename)
{
    if (auto const iter = handled_.find(basename); iter != std::end(handled_)) {
        handled_.erase(iter);
    }

    if (auto const iter = pending_.find(basename); iter != std::end(pending_)) {
        pending_.erase(iter);
    }
}

void BaseWatchdir::logWatchError(int const error_code) const
{
    tr_logAddError(
        fmt::format(
            "Couldn't watch '{path}': {error} ({error_code})",
            fmt::arg("path", dirname()),
            fmt::arg("error", tr_strerror(error_code)),
            fmt::arg("error_code", error_code)));
}

void BaseWatchdir::scan()
{
    // tr_sys_dir_get_files() lists a missing dir as empty, which would hide a mistyped path
    // and forget every handled name while a share whose mount point goes away is unmounted
    auto error = tr_error{};
    auto files = std::vector<std::string>{};
    if (auto const info = tr_sys_path_get_info(dirname_, 0, &error); info && info->isFolder()) {
        files = tr_sys_dir_get_files(
            dirname_,
            [this](std::string_view const name) { return tr_basename_is_not_dotfile(name) && (!filter_ || filter_(name)); },
            &error);
    } else if (info) {
        error.set_from_errno(ENOTDIR);
    }

    if (error) {
        // once per failure, since a generic watch dir rescans on a timer
        if (error.code() != scan_error_code_) {
            tr_logAddWarn(
                fmt::format(
                    "Couldn't read '{path}': {error} ({error_code})",
                    fmt::arg("path", dirname()),
                    fmt::arg("error", error.message()),
                    fmt::arg("error_code", error.code())));
        }
    } else {
        // only a complete listing shows which files have left
        std::ranges::sort(files);
        auto const is_gone = [&files](std::string_view const name) {
            return !std::ranges::binary_search(files, name);
        };
        std::erase_if(handled_, is_gone);
        std::erase_if(pending_, [&is_gone](auto const& entry) { return is_gone(entry.first); });
    }
    scan_error_code_ = error.code();

    for (auto const& file : files) {
        processFile(file);
    }
}

} // namespace impl
} // namespace tr
