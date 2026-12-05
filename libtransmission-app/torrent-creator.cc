// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <bit> // std::countr_zero()
#include <cerrno> // ECANCELED
#include <chrono>
#include <cstdint>
#include <future>
#include <optional>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/makemeta.h>
#include <libtransmission/timer.h>
#include <libtransmission/tr-assert.h>

#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-creator.h"

namespace tr::app
{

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

int TorrentCreator::piece_size_exponent() const noexcept
{
    // piece sizes are powers of two
    return std::countr_zero(builder_.piece_size());
}

void TorrentCreator::set_piece_size_exponent(int const exponent) noexcept
{
    builder_.set_piece_size(uint32_t{ 1U } << std::clamp(exponent, MinPieceSizeExponent, MaxPieceSizeExponent));
}

std::optional<tr_announce_list::ParseError> TorrentCreator::start(Choices const& choices)
{
    auto trackers = tr_announce_list{};
    if (auto error = tr_announce_list::ParseError{}; !trackers.parse(choices.trackers, &error)) {
        return error;
    }

    // before `make_checksums()` replaces the state that the old worker polls
    builder_.cancel_checksums();

    builder_.set_announce_list(std::move(trackers));
    builder_.set_comment(choices.comment);
    builder_.set_source(choices.source);
    builder_.set_private(choices.is_private);

    torrent_file_ = fmt::format("{:s}/{:s}.torrent", choices.destination_dir, builder_.name());
    progress_ = {};
    cancelled_ = false;
    checksums_ = builder_.make_checksums();
    timer_->start_repeating(PollInterval);
    return {};
}

void TorrentCreator::poll()
{
    TR_ASSERT(checksums_.valid());

    if (checksums_.wait_for(std::chrono::seconds{ 0 }) != std::future_status::ready) {
        auto const [current, total] = builder_.checksum_status();
        progress_.fraction = total == 0U ? 0.0 : static_cast<double>(current) / total;
        progress_.bytes_hashed = std::min(uint64_t{ current } * builder_.piece_size(), builder_.total_size());
    } else {
        timer_->stop();

        auto checksums = checksums_.get();
        progress_.fraction = 1.0;
        progress_.bytes_hashed = builder_.total_size();
        progress_.error = std::move(checksums.error);

        // the worker may have finished before it saw the cancel
        if (!progress_.error && cancelled_) {
            progress_.error.set_from_errno(ECANCELED);
        }

        if (!progress_.error) {
            builder_.set_piece_hashes(std::move(checksums.piece_hashes));
            builder_.save(torrent_file_, &progress_.error);
        }

        progress_.state = progress_.error ? Progress::State::Failed : Progress::State::Saved;
    }

    progress_changed();
}

void TorrentCreator::cancel() noexcept
{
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
