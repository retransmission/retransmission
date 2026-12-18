// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef LIBTRANSMISSION_PEER_MODULE
#error only the libtransmission peer module should #include this header.
#endif

#include <algorithm>
#include <compare>
#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <functional>
#include <limits>
#include <optional>
#include <vector>

#include <small/set.hpp>
#include <small/vector.hpp>

#include "libtransmission/bitfield.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

/**
 * How many requesters each block has, kept in step with their
 * tr_peer::active_requests() bits so that a lookup is O(1) instead of a
 * walk over every connected peer.
 */
class BlockRequesterCounts
{
public:
    // Which blocks are in a piece we want.
    struct Wanted {
        virtual ~Wanted() = default;
        [[nodiscard]] virtual bool is_block_wanted(tr_block_index_t block) const noexcept = 0;
    };

    BlockRequesterCounts() noexcept = default;

    // Without `wanted`, every block is.
    explicit BlockRequesterCounts(Wanted const* const wanted) noexcept
        : wanted_{ wanted }
    {
    }

    [[nodiscard]] uint8_t count(tr_block_index_t const block) const noexcept
    {
        return block < std::size(counts_) ? counts_[block] : uint8_t{};
    }

    // Blocks with at least one requester.
    [[nodiscard]] constexpr size_t requested_block_count() const noexcept
    {
        return n_requested_blocks_;
    }

    // Blocks with at least one requester that are in a wanted piece. A
    // request still in flight for a piece deselected since covers nothing
    // we need.
    [[nodiscard]] constexpr size_t requested_wanted_block_count() const noexcept
    {
        return n_requested_wanted_blocks_;
    }

    // Blocks the storage holds a count for. None until the first request,
    // so a torrent that never downloads never allocates any.
    [[nodiscard]] constexpr size_t storage_size() const noexcept
    {
        return std::size(counts_);
    }

    // `before` is the requester's bitfield before `span` was set; only the
    // bits that change are counted.
    void on_requested(tr_bitfield const& before, tr_block_span_t const span)
    {
        if (span.begin >= span.end) {
            return;
        }

        make_room(span.end);
        for (auto block = span.begin; block < span.end; ++block) {
            if (!before.test(block)) {
                increment(block);
            }
        }
    }

    // a requester that had requested `block` no longer does
    void on_released(tr_block_index_t const block) noexcept
    {
        decrement(block);
        maybe_release();
    }

    // a requester and all its current requests join...
    void add(tr_bitfield const& requests)
    {
        // most join with none, e.g. every peer of a torrent we seed
        if (requests.has_none()) {
            return;
        }

        make_room(requests.size());
        for_each_request(requests, [this](tr_block_index_t const block) { increment(block); });
    }

    // ...or leave
    void remove(tr_bitfield const& requests) noexcept
    {
        for_each_request(requests, [this](tr_block_index_t const block) { decrement(block); });
        maybe_release();
    }

    // The wanted pieces changed, so recount which requested blocks are in
    // them. One pass over the storage, only on a file selection change.
    void on_wanted_changed() noexcept
    {
        n_requested_wanted_blocks_ = 0U;
        for (auto block = tr_block_index_t{}; block < std::size(counts_); ++block) {
            if (counts_[block] != 0U && is_wanted(block)) {
                ++n_requested_wanted_blocks_;
            }
        }
    }

    // We stopped downloading, so free the storage once no block has a
    // requester: now, or when the last request in flight is released.
    // The next request allocates it again.
    void release_when_idle() noexcept
    {
        release_when_idle_ = true;
        maybe_release();
    }

private:
    template<typename Func>
    static void for_each_request(tr_bitfield const& requests, Func const& func)
    {
        auto n_left = requests.count();
        for (auto block = tr_block_index_t{}; n_left > 0U && block < requests.size(); ++block) {
            if (requests.test(block)) {
                func(block);
                --n_left;
            }
        }
    }

    [[nodiscard]] bool is_wanted(tr_block_index_t const block) const noexcept
    {
        return wanted_ == nullptr || wanted_->is_block_wanted(block);
    }

    // a new request means we are downloading again, so keep the storage
    void make_room(size_t const n_blocks)
    {
        release_when_idle_ = false;
        if (std::size(counts_) < n_blocks) {
            counts_.resize(n_blocks);
        }
    }

    void maybe_release() noexcept
    {
        if (release_when_idle_ && n_requested_blocks_ == 0U && !std::empty(counts_)) {
            std::vector<uint8_t>{}.swap(counts_); // unlike clear(), frees the storage
            n_requested_wanted_blocks_ = 0U;
        }
    }

    void increment(tr_block_index_t const block) noexcept
    {
        TR_ASSERT(block < std::size(counts_));
        TR_ASSERT(counts_[block] < std::numeric_limits<uint8_t>::max());
        if (block >= std::size(counts_) || counts_[block] == std::numeric_limits<uint8_t>::max()) {
            return;
        }

        if (counts_[block]++ == 0U) {
            ++n_requested_blocks_;
            if (is_wanted(block)) {
                ++n_requested_wanted_blocks_;
            }
        }
    }

    void decrement(tr_block_index_t const block) noexcept
    {
        TR_ASSERT(block < std::size(counts_));
        TR_ASSERT(counts_[block] > 0U);
        if (block >= std::size(counts_) || counts_[block] == 0U) {
            return;
        }

        if (--counts_[block] == 0U) {
            --n_requested_blocks_;
            // on_wanted_changed() keeps this in step with is_wanted()
            TR_ASSERT(!is_wanted(block) || n_requested_wanted_blocks_ > 0U);
            if (is_wanted(block) && n_requested_wanted_blocks_ > 0U) {
                --n_requested_wanted_blocks_;
            }
        }
    }

    Wanted const* wanted_ = nullptr;
    std::vector<uint8_t> counts_;
    size_t n_requested_blocks_ = 0U;
    size_t n_requested_wanted_blocks_ = 0U;
    bool release_when_idle_ = false;
};

/**
 * Figures out what blocks we want to request next.
 */
class Wishlist
{
public:
    struct Mediator {
        // True if we already have the block, or are writing it now.
        // Either way it is not worth requesting.
        [[nodiscard]] virtual bool client_has_block(tr_block_index_t block) const = 0;
        [[nodiscard]] virtual bool client_has_piece(tr_piece_index_t piece) const = 0;
        [[nodiscard]] virtual bool client_wants_piece(tr_piece_index_t piece) const = 0;
        // True if no wanted piece is missing.
        [[nodiscard]] virtual bool client_is_done() const = 0;
        [[nodiscard]] virtual bool is_endgame() const = 0;
        // Requesters among connected BitTorrent peers, capped at 2 since that's
        // the wishlist's max. Does not count webseeds; see is_requested_by_webseed().
        [[nodiscard]] virtual uint8_t count_active_requests(tr_block_index_t block) const = 0;
        // Webseeds can't receive BitTorrent CANCEL messages, so a block they're
        // holding is always treated as saturated, separate from the peer count.
        [[nodiscard]] virtual bool is_requested_by_webseed(tr_block_index_t block) const = 0;
        // Whether a connected BitTorrent peer downloading at no more than
        // `max_speed` (bytes/s) is requesting this block. Only asked in endgame,
        // for blocks already at the two-requester cap.
        [[nodiscard]] virtual bool has_requester_at_most(tr_block_index_t block, uint64_t max_speed) const = 0;
        [[nodiscard]] virtual bool is_sequential_download() const = 0;
        [[nodiscard]] virtual tr_piece_index_t sequential_download_from_piece() const = 0;
        [[nodiscard]] virtual size_t count_piece_replication(tr_piece_index_t piece) const = 0;
        [[nodiscard]] virtual tr_block_span_t block_span(tr_piece_index_t piece) const = 0;
        [[nodiscard]] virtual tr_piece_index_t piece_count() const = 0;
        [[nodiscard]] virtual tr_priority_t priority(tr_piece_index_t piece) const = 0;
        // Blocks requested from any peer and not yet answered.
        [[nodiscard]] virtual tr_bitfield active_requests() const = 0;
        virtual ~Mediator() = default;
    };

private:
    struct Candidate {
        Candidate(
            tr_piece_index_t piece_in,
            tr_piece_index_t salt_in,
            Mediator const* mediator,
            tr_bitfield const& active_requests);

        // Orders candidates from least wanted to most wanted.
        [[nodiscard]] constexpr auto operator<=>(Candidate const& that) const noexcept
        {
            // want pieces closer to completion more, except in sequential mode
            // where we want to prioritize pieces in order.
            if (!is_sequential) {
                if (auto const val = std::size(that.unrequested) <=> std::size(unrequested); val != 0) {
                    return val;
                }
            }

            // want higher priority more
            if (auto const val = priority <=> that.priority; val != 0) {
                return val;
            }

            // want rarer pieces more
            if (auto const val = that.replication <=> replication; val != 0) {
                return val;
            }

            return that.salt <=> salt;
        }

        [[nodiscard]] constexpr auto operator==(Candidate const& that) const noexcept
        {
            return (*this <=> that) == 0;
        }

        [[nodiscard]] constexpr auto block_belongs(tr_block_index_t const block) const noexcept
        {
            return block_span.begin <= block && block < block_span.end;
        }

        tr_piece_index_t piece;
        tr_block_span_t block_span;
        tr_block_span_t raw_block_span;

        // This is sorted in descending order so that smaller blocks indices
        // can be taken from the end of the list, avoiding a move operation.
        small::set<tr_block_index_t, small::default_inline_storage_v<tr_block_index_t>, std::greater<>> unrequested;

        // Caching the following 2 values are highly beneficial, because:
        // - they are often used (mainly because resort_piece() is called
        //   every time we receive a block)
        // - does not change as often compared to missing blocks
        // - calculating their values involves sifting through bitfield(s),
        //   which is expensive.
        size_t replication;
        tr_priority_t priority;

        tr_piece_index_t salt;

        // Picks the ordering in operator<=>, so it must be the same in every candidate.
        bool is_sequential;
    };

    // Kept sorted, least wanted first. A piece completes from among the most
    // wanted, so erasing it moves only the few candidates after it.
    using CandidateVec = std::vector<Candidate>;

public:
    explicit Wishlist(Mediator& mediator_in)
        : mediator_{ mediator_in }
    {
        candidate_list_upkeep();
    }

    void on_files_wanted_changed()
    {
        candidate_list_upkeep();
    }

    void on_got_bad_piece(tr_piece_index_t piece);

    constexpr void on_got_bitfield(tr_bitfield const& bitfield)
    {
        inc_replication_bitfield(bitfield);
    }

    constexpr void on_stale_bitfield(tr_bitfield const& bitfield)
    {
        dec_replication_bitfield(bitfield);
    }

    constexpr void on_got_block(tr_block_index_t const block)
    {
        if (auto const iter = find_by_block(block); iter != std::end(candidates_)) {
            iter->unrequested.erase(block);
            resort_piece(iter);
        }
    }

    void on_got_choke(tr_bitfield const& requests)
    {
        reset_blocks_bitfield(requests);
    }

    constexpr void on_got_have(tr_piece_index_t const piece)
    {
        if (auto const iter = find_by_piece(piece); iter != std::end(candidates_)) {
            ++iter->replication;
            resort_piece(iter);
        }
    }

    constexpr void on_got_have_all() noexcept
    {
        inc_replication();
    }

    void on_got_reject(tr_block_index_t const block)
    {
        reset_block(block);
    }

    void on_peer_disconnect(tr_bitfield const& have, tr_bitfield const& requests)
    {
        dec_replication_bitfield(have);
        reset_blocks_bitfield(requests);
    }

    constexpr void on_piece_completed(tr_piece_index_t const piece)
    {
        remove_piece(piece);
    }

    void on_priority_changed();

    void on_sent_cancel(tr_block_index_t const block)
    {
        reset_block(block);
    }

    constexpr void on_sent_request(tr_block_span_t const block_span)
    {
        requested_block_span(block_span);
    }

    void on_sequential_download_changed()
    {
        recalculate_salt();
    }

    void on_sequential_download_from_piece_changed()
    {
        recalculate_salt();
    }

    // Endgame block that is already at the two-requester cap may still go to
    // a peer at least this many times faster than its slowest requester...
    static auto constexpr EndgameOutpaceFactor = uint64_t{ 4U };
    // ...and at least this many bytes/s faster, so idle peers don't trade
    // blocks back and forth on noise.
    static auto constexpr EndgameOutpaceMinMargin = uint64_t{ 64U } * 1024U;

    // Which endgame duplicates a peer may take. Displacing a slower requester
    // is budget-neutral, since that requester's request is cancelled; any
    // other duplicate adds a request.
    enum class EndgameDuplicates : uint8_t { DisplacementsOnly, Any };

    // the next blocks that we should request from a peer.
    // `max_endgame_duplicates` caps how many endgame duplicates (blocks some
    // other peer is already requesting) the peer may hold in total, counting
    // the ones it already holds; 0 limits it to unrequested blocks. `peer_speed`
    // (bytes/s) lets the peer take a block that is already at the two-requester
    // cap from a much slower requester; the caller is then expected to cancel
    // that slower requester's request. `endgame_duplicates` can limit the
    // peer to such displacements.
    [[nodiscard]] std::vector<tr_block_span_t> next(
        size_t n_wanted_blocks,
        std::function<bool(tr_piece_index_t)> const& peer_has_piece,
        std::function<bool(tr_block_index_t)> const& peer_has_active_request = {},
        size_t max_endgame_duplicates = std::numeric_limits<size_t>::max(),
        uint64_t peer_speed = 0U,
        EndgameDuplicates endgame_duplicates = EndgameDuplicates::Any);

    // whether a peer at `peer_speed` should displace a requester at `slowest_speed`
    [[nodiscard]] static constexpr bool outpaces(uint64_t const peer_speed, uint64_t const slowest_speed) noexcept
    {
        return peer_speed >= slowest_speed * EndgameOutpaceFactor && peer_speed - slowest_speed >= EndgameOutpaceMinMargin;
    }

    // The fastest requester a peer at `peer_speed` outpaces, i.e. outpaces(peer_speed, s)
    // holds exactly for s <= this. Only meaningful if peer_speed >= EndgameOutpaceMinMargin.
    [[nodiscard]] static constexpr uint64_t outpaced_speed_limit(uint64_t const peer_speed) noexcept
    {
        return std::min(peer_speed / EndgameOutpaceFactor, peer_speed - EndgameOutpaceMinMargin);
    }

private:
    // Appends the endgame duplicates this peer may take to `blocks`, up to `n_max` in all.
    void add_endgame_blocks(
        small::vector<tr_block_index_t>& blocks,
        size_t n_max,
        std::function<bool(tr_piece_index_t)> const& peer_has_piece,
        std::function<bool(tr_block_index_t)> const& peer_has_active_request,
        uint64_t peer_speed,
        EndgameDuplicates endgame_duplicates) const;

    [[nodiscard]] bool is_endgame_pick(
        Candidate const& candidate,
        tr_block_index_t block,
        std::function<bool(tr_block_index_t)> const& peer_has_active_request,
        std::optional<uint64_t> outpaced_limit,
        EndgameDuplicates endgame_duplicates) const;

    // Endgame duplicates (blocks with a second requester) this peer already
    // holds, counted up to `max` since the caller only needs to know whether
    // the peer is under it.
    [[nodiscard]] size_t count_endgame_duplicates_held(
        std::function<bool(tr_piece_index_t)> const& peer_has_piece,
        std::function<bool(tr_block_index_t)> const& peer_has_active_request,
        size_t max) const;

    constexpr void dec_replication() noexcept
    {
        std::ranges::for_each(candidates_, [](Candidate& candidate) { --candidate.replication; });
    }

    constexpr void dec_replication_bitfield(tr_bitfield const& bitfield)
    {
        if (bitfield.has_none()) {
            return;
        }

        if (bitfield.has_all()) {
            dec_replication();
            return;
        }

        for (auto& candidate : candidates_) {
            if (bitfield.test(candidate.piece)) {
                --candidate.replication;
            }
        }

        std::ranges::sort(candidates_);
    }

    constexpr void inc_replication() noexcept
    {
        std::ranges::for_each(candidates_, [](Candidate& candidate) { ++candidate.replication; });
    }

    constexpr void inc_replication_bitfield(tr_bitfield const& bitfield)
    {
        if (bitfield.has_none()) {
            return;
        }

        if (bitfield.has_all()) {
            inc_replication();
            return;
        }

        for (auto& candidate : candidates_) {
            if (bitfield.test(candidate.piece)) {
                ++candidate.replication;
            }
        }

        std::ranges::sort(candidates_);
    }

    // ---

    constexpr void requested_block_span(tr_block_span_t const block_span)
    {
        for (auto block = block_span.begin; block < block_span.end;) {
            auto const it_p = find_by_block(block);
            if (it_p == std::end(candidates_)) {
                // std::unreachable();
                break;
            }

            // In endgame a block can be requested again after it left
            // unrequested, so the piece may have nothing left to erase.
            if (auto& unreq = it_p->unrequested; !std::empty(unreq)) {
                auto it_b_end = std::end(unreq);
                it_b_end = *std::prev(it_b_end) >= block_span.begin ? it_b_end : unreq.upper_bound(block_span.begin);

                auto it_b_begin = std::begin(unreq);
                it_b_begin = *it_b_begin < block_span.end ? it_b_begin : unreq.upper_bound(block_span.end);

                unreq.erase(it_b_begin, it_b_end);
            }

            block = it_p->block_span.end;

            resort_piece(it_p);
        }
    }

    // A released block goes back in the pool only if something still needs
    // it: not the client (already has it) and, in endgame, not a second
    // requester (see other_requester_remains()). This can't be gated on
    // is_endgame() itself, since that can go false from unrelated peer
    // churn while this specific block still has two real requesters.
    void reset_block(tr_block_index_t const block)
    {
        if (mediator_.client_has_block(block) || other_requester_remains(block, OwnRequest::Released)) {
            return;
        }

        if (auto const it_p = find_by_block(block); it_p != std::end(candidates_)) {
            it_p->unrequested.insert(block);
            resort_piece(it_p);
        }
    }

    void reset_blocks_bitfield(tr_bitfield const& requests)
    {
        for (auto& candidate : candidates_) {
            auto const [begin, end] = candidate.block_span;
            if (requests.count(begin, end) == 0U) {
                continue;
            }

            for (auto i = end; i > begin; --i) {
                auto const block = i - 1U;
                if (requests.test(block) && !mediator_.client_has_block(block) &&
                    !other_requester_remains(block, OwnRequest::StillCounted)) {
                    candidate.unrequested.insert(block);
                }
            }
        }

        std::ranges::sort(candidates_);
    }

    // Whether the releasing requester's own request is still in the counts:
    // reset_block()'s caller already cleared its own bit before calling;
    // reset_blocks_bitfield()'s has not, so it always counts as one requester.
    enum class OwnRequest : uint8_t { Released, StillCounted };

    // A webseed holding the block always counts as "other requester remains",
    // since it can't be re-requested elsewhere anyway.
    [[nodiscard]] bool other_requester_remains(tr_block_index_t const block, OwnRequest const own_request) const
    {
        auto const n_own = own_request == OwnRequest::StillCounted ? 1U : 0U;
        return mediator_.is_requested_by_webseed(block) || mediator_.count_active_requests(block) > n_own;
    }

    // ---

    // Searches from the back, where the pieces being downloaded are.
    template<typename Pred>
    [[nodiscard]] constexpr CandidateVec::iterator rfind_if(Pred const& pred)
    {
        auto const iter = std::find_if(std::rbegin(candidates_), std::rend(candidates_), pred);
        return iter == std::rend(candidates_) ? std::end(candidates_) : std::prev(iter.base());
    }

    [[nodiscard]] constexpr CandidateVec::iterator find_by_piece(tr_piece_index_t const piece)
    {
        return rfind_if([piece](auto const& c) { return c.piece == piece; });
    }

    [[nodiscard]] constexpr CandidateVec::iterator find_by_block(tr_block_index_t const block)
    {
        return rfind_if([block](auto const& c) { return c.block_belongs(block); });
    }

    [[nodiscard]] tr_piece_index_t get_salt(tr_piece_index_t piece);

    // ---

    void candidate_list_upkeep();

    // ---

    constexpr void remove_piece(tr_piece_index_t const piece)
    {
        if (auto const iter = find_by_piece(piece); iter != std::end(candidates_)) {
            candidates_.erase(iter);
        }
    }

    // ---

    void recalculate_salt();

    // ---

    constexpr void resort_piece(CandidateVec::iterator const& pos_old)
    {
        auto const pos_begin = std::begin(candidates_);

        // Candidate needs to be moved towards the front of the list
        if (auto const pos_next = std::next(pos_old); pos_old > pos_begin && *pos_old < *std::prev(pos_old)) {
            auto const pos_new = std::lower_bound(pos_begin, pos_old, *pos_old);
            std::rotate(pos_new, pos_old, pos_next);
        }
        // Candidate needs to be moved towards the end of the list
        else if (auto const pos_end = std::end(candidates_); pos_next < pos_end && *pos_next < *pos_old) {
            auto const pos_new = std::lower_bound(pos_next, pos_end, *pos_old);
            std::rotate(pos_old, pos_next, pos_new);
        }
    }

    CandidateVec candidates_;

    tr_salt_shaker<tr_piece_index_t> salter_ = {};

    Mediator& mediator_;
};
