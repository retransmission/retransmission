// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cerrno> // ECANCELED, EEXIST
#include <chrono>
#include <cstdint>
#include <future>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/file.h> // tr_sys_path_get_info()
#include <libtransmission/makemeta.h>
#include <libtransmission/quark.h>
#include <libtransmission/timer.h>
#include <libtransmission/tr-assert.h>
#include <libtransmission/transmission.h> // tr::platform::get_home_dir()
#include <libtransmission/values.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-creator.h"

namespace tr::app
{

namespace
{

using namespace std::literals;

[[nodiscard]] constexpr bool ends_with_separator(std::string_view const path) noexcept
{
#ifdef _WIN32
    return path.ends_with('/') || path.ends_with('\\');
#else
    return path.ends_with('/');
#endif
}

[[nodiscard]] std::string make_torrent_path(std::string_view const destination_dir, std::string_view const name)
{
    auto const sep = std::empty(destination_dir) || ends_with_separator(destination_dir) ? ""sv : "/"sv;
    return fmt::format("{:s}{:s}{:s}.torrent", destination_dir, sep, name);
}

// whether `path` is one of the files that `builder` makes a torrent of
[[nodiscard]] bool has_file(tr_metainfo_builder const& builder, std::string_view const path)
{
    auto const parent = tr_sys_path_dirname(builder.top());
    return tr_sys_path_exists(path) &&
        std::ranges::any_of(std::views::iota(tr_file_index_t{ 0U }, builder.file_count()), [&](tr_file_index_t const file) {
               return tr_sys_path_is_same(fmt::format("{:s}/{:s}", parent, builder.path(file)), path);
           });
}

} // namespace

std::optional<TorrentCreator::DataKind> TorrentCreator::data_kind(std::string_view const path)
{
    auto const info = tr_sys_path_get_info(path);
    if (!info) {
        return {};
    }

    if (info->isFile()) {
        return DataKind::File;
    }

    if (info->isFolder()) {
        return DataKind::Folder;
    }

    return {};
}

std::string TorrentCreator::destination_dir(Prefs const& prefs, std::string_view const desktop_dir)
{
    if (auto dir = prefs.get<std::string, TR_KEY_new_torrent_dialog_dir>(); data_kind(dir) == DataKind::Folder) {
        return dir;
    }

    if (data_kind(desktop_dir) == DataKind::Folder) {
        return std::string{ desktop_dir };
    }

    return tr::platform::get_home_dir();
}

TorrentCreator::TorrentCreator(std::string_view const top, tr::TimerMaker& timer_maker)
    : builder_{ top }
    , timer_{ timer_maker.create([this] { poll(); }) }
{
}

TorrentCreator::~TorrentCreator()
{
    // the future's destructor waits for the worker
    cancel();
}

void TorrentCreator::set_piece_size_exponent(int const exponent)
{
    auto const piece_size = uint32_t{ 1U } << std::clamp(exponent, MinPieceSizeExponent, MaxPieceSizeExponent);
    if (piece_size == builder_.piece_size()) {
        return;
    }

    // the worker's hashes belong to the old piece size
    cancel();
    builder_.set_piece_size(piece_size);

    if (progress_.state == Progress::State::Saved) {
        progress_ = {};
        progress_changed();
    }
}

std::optional<tr_announce_list::ParseError> TorrentCreator::start(Choices const& choices, Prefs& prefs)
{
    auto trackers = tr_announce_list{};
    if (auto error = tr_announce_list::ParseError{}; !trackers.parse(choices.trackers, &error)) {
        return error;
    }

    prefs.set(TR_KEY_new_torrent_dialog_dir, choices.destination_dir);

    // stop the timer and wait for any earlier worker before launching a new one,
    // so two workers don't hold buffers and read the same files at once
    timer_->stop();
    builder_.cancel_checksums();
    checksums_ = {};
    cancelled_ = false;
    progress_ = {};

    builder_.set_announce_list(std::move(trackers));
    builder_.set_comment(choices.comment);
    builder_.set_source(choices.source);
    builder_.set_private(choices.is_private);

    torrent_file_ = make_torrent_path(choices.destination_dir, builder_.name());
    if (has_file(builder_, torrent_file_)) {
        progress_.error.set_from_errno(EEXIST);
        progress_.state = Progress::State::Failed;
        progress_changed();
        return {};
    }

    checksums_ = builder_.make_checksums();
    progress_.state = Progress::State::Hashing;
    timer_->start_repeating(PollInterval);
    progress_changed();
    return {};
}

void TorrentCreator::poll()
{
    TR_ASSERT(checksums_.valid());

    if (checksums_.wait_for(std::chrono::seconds{ 0 }) != std::future_status::ready) {
        if (cancelled_) {
            return;
        }

        auto const [current, total] = builder_.checksum_status();
        auto const percent = total == 0U ? tr::Values::Percent{} : tr::Values::Percent{ current, total };
        auto const bytes_hashed = std::min(uint64_t{ current } * builder_.piece_size(), builder_.total_size());
        if (percent == progress_.percent && bytes_hashed == progress_.bytes_hashed) {
            return;
        }

        progress_.percent = percent;
        progress_.bytes_hashed = bytes_hashed;
    } else {
        timer_->stop();

        auto checksums = checksums_.get();
        progress_.percent = tr::Values::Percent{ 1U, 1U };

        // a cancel always ends in `ECANCELED`, even if the worker finished or failed first
        if (std::exchange(cancelled_, false)) {
            progress_.error.set_from_errno(ECANCELED);
        } else {
            progress_.error = std::move(checksums.error);
        }

        if (!progress_.error) {
            progress_.bytes_hashed = builder_.total_size();
            builder_.set_piece_hashes(std::move(checksums.piece_hashes));
            builder_.save(torrent_file_, &progress_.error);
            builder_.set_piece_hashes({});
        }

        progress_.state = progress_.error ? Progress::State::Failed : Progress::State::Saved;
    }

    progress_changed();
}

void TorrentCreator::cancel() noexcept
{
    if (!checksums_.valid()) {
        return;
    }

    builder_.cancel_checksums();
    cancelled_ = true;
}

bool TorrentCreator::can_seed(Session const& session) const noexcept
{
    return progress_.state == Progress::State::Saved && session.is_local_filesystem();
}

void TorrentCreator::seed(Session& session) const
{
    if (can_seed(session)) {
        session.add_created_torrent(torrent_file_, builder_.top());
    }
}

} // namespace tr::app
