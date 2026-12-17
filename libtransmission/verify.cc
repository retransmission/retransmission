// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <cstdint> // uint64_t
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <utility> // for std::move()
#include <vector>

#include "libtransmission/block-info.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/error.h"
#include "libtransmission/local-data.h"
#include "libtransmission/timer.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"
#include "libtransmission/verify.h"

using namespace std::chrono_literals;

namespace
{
// how often to look again when every queued verify waits for a move or rename
auto constexpr BarrierPollInterval = 1s;

// pieces known to be missing to report per step
auto constexpr MissingPiecesPerStep = tr_piece_index_t{ 1024U };
} // namespace

tr_verifier::tr_verifier(tr::LocalData& local_data, tr::TimerMaker& timer_maker, std::recursive_mutex& session_mutex)
    : local_data_{ local_data }
    , step_timer_{ timer_maker.create([this, &session_mutex] {
        auto const lock = std::scoped_lock{ session_mutex };
        step();
    }) }
{
}

tr_verifier::~tr_verifier() = default;

void tr_verifier::add(std::unique_ptr<Mediator> mediator, tr_priority_t const priority, bool const has_local_data)
{
    auto const missing_end = has_local_data ? tr_piece_index_t{} : mediator->block_info().piece_count();
    todo_.emplace(Node{ .mediator = std::move(mediator), .priority = priority, .missing_end = missing_end, .sha = nullptr });
    if (!active_) {
        schedule_step();
    }
}

void tr_verifier::remove(tr_torrent_id_t const id)
{
    if (active_ && active_->mediator->id() == id) {
        finish(true);
        return;
    }

    if (auto const iter = std::ranges::find_if(todo_, [id](Node const& node) { return node.mediator->id() == id; });
        iter != std::end(todo_)) {
        auto node = todo_.extract(iter);
        node.value().mediator->on_verify_done(true);
        if (!active_ && std::empty(todo_)) {
            step_timer_->stop();
        }
    }
}

// Hashes the next span of the first verify in line that can go, or
// finishes the active verify once its pieces are done.
void tr_verifier::step()
{
    // Yield between spans only if a move or rename arrived for this torrent
    // or a runnable queued verify ahead of it in priority order can preempt it.
    // A verify with no pieces left stays active to finish below.
    if (active_ && active_->sha && active_->piece < active_->mediator->block_info().piece_count()) {
        if (local_data_.admin_op_pending(active_->mediator->id())) {
            todo_.insert(std::move(*active_));
            active_.reset();
        } else if (auto const iter = find_runnable(&*active_); iter != std::end(todo_)) {
            todo_.insert(std::move(*active_));
            activate(iter);
        }
    }

    if (!active_) {
        start_next();
    }

    // nothing can go, the verify is preparing, or a span is in flight
    if (!active_ || !active_->sha) {
        return;
    }

    auto& active = *active_;
    auto const& block_info = active.mediator->block_info();
    if (active.piece >= block_info.piece_count()) {
        finish(false);
        return;
    }

    if (active.piece < active.missing_end) {
        report_missing(active);
        return;
    }

    in_step_ = true;
    local_data_.hash_span(
        active.mediator->id(),
        next_span(active),
        std::move(active.sha),
        [this, token = active_token_](
            tr_torrent_id_t,
            tr_byte_span_t const span,
            tr_error const& error,
            auto const& hashes,
            auto sha) { on_span_hashed(token, span, error, hashes, std::move(sha)); });
    in_step_ = false;
}

std::set<tr_verifier::Node>::const_iterator tr_verifier::find_runnable(Node const* const limit) const
{
    for (auto iter = std::begin(todo_); iter != std::end(todo_); ++iter) {
        if (limit != nullptr && !(*iter < *limit)) {
            return std::end(todo_);
        }
        if (!local_data_.admin_op_pending(iter->mediator->id())) {
            return iter;
        }
    }

    return std::end(todo_);
}

void tr_verifier::activate(std::set<Node>::const_iterator const& iter)
{
    auto& active = active_.emplace(std::move(todo_.extract(iter).value()));
    ++active_token_;
    if (active.sha) {
        return; // under way
    }

    // The verify may start, fail, or be removed before prepare() returns.
    in_step_ = true;
    active.mediator->prepare([this, token = active_token_](bool const ok) { on_prepared(token, ok); });
    in_step_ = false;
}

void tr_verifier::on_prepared(uint64_t const token, bool const ok)
{
    // a verify that remove() ended
    if (!active_ || token != active_token_) {
        return;
    }

    if (!ok) {
        finish(true);
        return;
    }

    active_->sha = std::make_unique<tr_sha1>();
    active_->mediator->on_verify_started();

    // step() goes on by itself if prepare() answered at once.
    if (!in_step_) {
        step();
    }
}

// The active verify's next span: as many whole pieces as fit in one, or
// the next part of a piece too big to fit. A piece at a time while it
// reads a span that failed again.
tr_byte_span_t tr_verifier::next_span(Node const& node) const
{
    auto const& block_info = node.mediator->block_info();
    auto const max_bytes = uint64_t{ local_data_.hash_span_bytes() };
    auto const piece = node.piece;
    auto n_pieces = std::max(uint64_t{ 1U }, max_bytes / block_info.piece_size());
    if (piece < node.single_piece_spans_end) {
        n_pieces = 1U;
    }
    auto const end_piece = std::min(uint64_t{ block_info.piece_count() }, piece + n_pieces);
    auto const last_piece = static_cast<tr_piece_index_t>(end_piece - 1U);

    auto const begin = block_info.byte_span_for_piece(piece).begin + node.piece_bytes_hashed;
    return { .begin = begin, .end = std::min(block_info.byte_span_for_piece(last_piece).end, begin + max_bytes) };
}

// Makes the first verify in line whose torrent has no move or rename
// pending the active one.
void tr_verifier::start_next()
{
    auto const iter = find_runnable();
    if (iter == std::end(todo_)) {
        // Nothing says when a move or rename is done, so look again later.
        if (!std::empty(todo_)) {
            step_timer_->start_single_shot(BarrierPollInterval);
        }
        return;
    }

    activate(iter);
}

// Reports a batch of the pieces known to be missing, unread, so that each
// turn of the session thread is short.
void tr_verifier::report_missing(Node& active)
{
    auto const n_pieces = std::min(active.missing_end - active.piece, MissingPiecesPerStep);
    for (auto i = tr_piece_index_t{}; i < n_pieces && report_piece(active, std::nullopt); ++i) {
    }

    schedule_step();
}

// Reports the active verify's next piece, and moves past it.
// False if the torrent ended the verify.
bool tr_verifier::report_piece(Node& active, std::optional<tr_sha1_digest_t> const& hash)
{
    auto const token = active_token_;
    auto const piece = active.piece++;
    active.mediator->on_piece_hashed(piece, hash);
    return active_ && token == active_token_;
}

// The end of the pieces, from the active verify's next one, that are
// missing now that `span` failed with `error`: the rest of the span's file
// if the file is missing, or else the span's one piece. Nothing if the span
// held several pieces, each of which may read on its own.
std::optional<tr_piece_index_t> tr_verifier::missing_end_after(
    Node const& node,
    tr_byte_span_t const span,
    tr_error const& error)
{
    auto const& block_info = node.mediator->block_info();
    if (auto const file = node.mediator->file_span(span.begin); error.is_enoent() && span.end <= file.end) {
        return block_info.byte_loc(file.end - 1U).piece + 1U;
    }

    if (block_info.byte_loc(span.end - 1U).piece == node.piece) {
        return node.piece + 1U;
    }

    return {};
}

void tr_verifier::on_span_hashed(
    uint64_t const token,
    tr_byte_span_t const span,
    tr_error const& error,
    std::vector<tr_sha1_digest_t> const& hashes,
    std::unique_ptr<tr_sha1> sha)
{
    // a verify that remove() ended
    if (!active_ || token != active_token_) {
        return;
    }

    auto& active = *active_;
    active.sha = std::move(sha);

    auto const& block_info = active.mediator->block_info();
    if (!error) {
        // The span may end partway through the piece after those it finished.
        auto const next_piece = active.piece + static_cast<tr_piece_index_t>(std::size(hashes));
        auto const next_begin = next_piece < block_info.piece_count() ? block_info.byte_span_for_piece(next_piece).begin :
                                                                        span.end;
        TR_ASSERT(next_begin <= span.end);
        active.piece_bytes_hashed = span.end - next_begin;

        for (auto const& hash : hashes) {
            if (!report_piece(active, hash)) {
                break;
            }
        }
    } else if (auto const missing_end = missing_end_after(active, span, error); missing_end) {
        // the next steps report them unread
        active.missing_end = *missing_end;
        active.sha->clear();
        active.piece_bytes_hashed = 0U;
    } else {
        // read them again a piece at a time, so that the readable ones count
        active.single_piece_spans_end = block_info.byte_loc(span.end - 1U).piece + 1U;
    }

    // A threaded backend answers on a turn of its own, so go on at once.
    // The synchronous one answers inside step(), which mustn't recurse.
    if (in_step_ || sleep_due()) {
        schedule_step();
    } else {
        step();
    }
}

void tr_verifier::finish(bool const aborted)
{
    auto const node = std::exchange(active_, std::nullopt);
    TR_ASSERT(node);
    if (!node) {
        return;
    }

    node->mediator->on_verify_done(aborted);
    schedule_step();
}

// Sleeping a few msec once a second goes a long way toward reducing the IO
// load. Only a verify under way sleeps: either `active_`, or first in `todo_`
// when yielded for a move, rename, or preemption.
bool tr_verifier::sleep_due() const
{
    auto const under_way = active_ || (!std::empty(todo_) && std::begin(todo_)->sha != nullptr);
    return under_way && sleep_per_seconds_during_verify_ > 0ms && std::chrono::steady_clock::now() - last_slept_at_ >= 1s;
}

void tr_verifier::schedule_step()
{
    if (!active_ && std::empty(todo_)) {
        step_timer_->stop();
        return;
    }

    if (sleep_due()) {
        last_slept_at_ = std::chrono::steady_clock::now();
        step_timer_->start_single_shot(sleep_per_seconds_during_verify_);
        return;
    }

    step_timer_->start_single_shot(0ms);
}

bool tr_verifier::Node::operator<(Node const& that) const noexcept
{
    // Verifies under way first, so that one that waited for a move or rename
    // goes on. Then higher priority, then smaller torrents, which verify faster.
    return std::tuple{ !sha, -priority, mediator->block_info().total_size(), mediator->id() } <
        std::tuple{ !that.sha, -that.priority, that.mediator->block_info().total_size(), that.mediator->id() };
}
