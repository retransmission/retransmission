// This file Copyright (C) 2021-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <vector>

#define LIBTRANSMISSION_PEER_MODULE

#include <libtransmission/bitfield.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/peer-mgr-wishlist.h>
#include <libtransmission/types.h>

#include "test-fixtures.h"

namespace
{
class PeerMgrWishlistTest : public ::tr::test::TransmissionTest
{
protected:
    struct MockMediator final : public Wishlist::Mediator {
        mutable std::map<tr_piece_index_t, tr_block_span_t> block_span_;
        mutable std::map<tr_piece_index_t, tr_priority_t> piece_priority_;
        mutable std::map<tr_piece_index_t, size_t> piece_replication_;
        mutable std::set<tr_block_index_t> client_has_block_;
        mutable std::set<tr_piece_index_t> client_has_piece_;
        mutable std::set<tr_piece_index_t> client_wants_piece_;
        // how often the wishlist asked about a single piece
        mutable size_t n_piece_queries_ = 0;
        tr_bitfield active_requests_{ 0U };
        // Each peer's active requests. count_active_requests() counts the
        // peers requesting a block, as the swarm's BlockRequesterCounts does.
        mutable std::vector<tr_bitfield> peer_requests_;
        // download speed of peer_requests_[i]; missing entries count as 0
        mutable std::vector<uint64_t> peer_speeds_;
        mutable std::set<tr_block_index_t> webseed_requests_;
        bool is_endgame_ = false;
        bool is_sequential_download_ = false;
        tr_piece_index_t sequential_download_from_piece_ = 0;

        MockMediator() = default;

        [[nodiscard]] bool client_has_block(tr_block_index_t block) const override
        {
            return client_has_block_.contains(block);
        }

        [[nodiscard]] bool client_has_piece(tr_piece_index_t piece) const override
        {
            ++n_piece_queries_;
            return client_has_piece_.contains(piece);
        }

        [[nodiscard]] bool client_wants_piece(tr_piece_index_t piece) const override
        {
            ++n_piece_queries_;
            return client_wants_piece_.contains(piece);
        }

        [[nodiscard]] bool client_is_done() const override
        {
            for (tr_piece_index_t piece = 0, n_pieces = piece_count(); piece < n_pieces; ++piece) {
                if (client_wants_piece_.contains(piece) && !client_has_piece_.contains(piece)) {
                    return false;
                }
            }

            return true;
        }

        [[nodiscard]] bool is_endgame() const override
        {
            return is_endgame_;
        }

        [[nodiscard]] uint8_t count_active_requests(tr_block_index_t block) const override
        {
            auto count = uint8_t{};
            for (auto const& requests : peer_requests_) {
                if (requests.test(block) && ++count >= 2U) {
                    break;
                }
            }
            return count;
        }

        [[nodiscard]] bool is_requested_by_webseed(tr_block_index_t block) const override
        {
            return webseed_requests_.contains(block);
        }

        [[nodiscard]] bool has_requester_at_most(tr_block_index_t block, uint64_t max_speed) const override
        {
            for (size_t i = 0; i < std::size(peer_requests_); ++i) {
                auto const speed = i < std::size(peer_speeds_) ? peer_speeds_[i] : uint64_t{};
                if (peer_requests_[i].test(block) && speed <= max_speed) {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool is_sequential_download() const override
        {
            return is_sequential_download_;
        }

        [[nodiscard]] tr_piece_index_t sequential_download_from_piece() const override
        {
            return sequential_download_from_piece_;
        }

        [[nodiscard]] size_t count_piece_replication(tr_piece_index_t piece) const override
        {
            return piece_replication_[piece];
        }

        [[nodiscard]] tr_block_span_t block_span(tr_piece_index_t piece) const override
        {
            return block_span_[piece];
        }

        [[nodiscard]] tr_piece_index_t piece_count() const override
        {
            return std::size(block_span_);
        }

        [[nodiscard]] tr_priority_t priority(tr_piece_index_t piece) const override
        {
            return piece_priority_[piece];
        }

        // Like the real mediator: every peer's and webseed's requests.
        [[nodiscard]] tr_bitfield active_requests() const override
        {
            auto requests = active_requests_;
            for (auto const& peer_requests : peer_requests_) {
                requests |= peer_requests;
            }
            if (!std::empty(webseed_requests_)) {
                auto webseed = tr_bitfield{ *webseed_requests_.rbegin() + 1U };
                for (auto const block : webseed_requests_) {
                    webseed.set(block);
                }
                requests |= webseed;
            }
            return requests;
        }
    };

    // which blocks BlockRequesterCounts counts as wanted; all of them at first
    struct MockWanted final : public BlockRequesterCounts::Wanted {
        explicit MockWanted(tr_block_index_t const block_count)
            : wanted_{ block_count }
        {
            wanted_.set_has_all();
        }

        [[nodiscard]] bool is_block_wanted(tr_block_index_t const block) const noexcept override
        {
            return wanted_.test(block);
        }

        tr_bitfield wanted_;
    };

    static auto constexpr PeerHasAllPieces = [](tr_piece_index_t) {
        return true;
    };
};
} // namespace

TEST_F(PeerMgrWishlistTest, doesNotRequestPiecesThatAreNotWanted)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 250 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // but we only want the first piece
    mediator.client_wants_piece_.insert(0);

    // we should only get the first piece back
    auto const spans = Wishlist{ mediator }.next(1000, PeerHasAllPieces);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(mediator.block_span_[0].begin, spans[0].begin);
    EXPECT_EQ(mediator.block_span_[0].end, spans[0].end);
}

TEST_F(PeerMgrWishlistTest, doesNotRequestPiecesThatClientHas)
{
    auto mediator = MockMediator{};

    // setup: three pieces
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 250 };

    // we have pieces 0, 1
    mediator.client_has_piece_.insert(0);
    mediator.client_has_piece_.insert(1);

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // we want all three pieces
    mediator.client_wants_piece_.insert(0);
    mediator.client_wants_piece_.insert(1);
    mediator.client_wants_piece_.insert(2);

    // we should only get piece 2
    auto const spans = Wishlist{ mediator }.next(1000, PeerHasAllPieces);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(mediator.block_span_[2].begin, spans[0].begin);
    EXPECT_EQ(mediator.block_span_[2].end, spans[0].end);
}

TEST_F(PeerMgrWishlistTest, onlyRequestBlocksThePeerHas)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 250 };

    // peer has piece 1
    mediator.piece_replication_[0] = 0;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 0;

    // and we want all three pieces
    mediator.client_wants_piece_.insert(0);
    mediator.client_wants_piece_.insert(1);
    mediator.client_wants_piece_.insert(2);

    // but the peer only has the second piece, we don't want to
    // request blocks other than these
    static auto constexpr IsPieceOne = [](tr_piece_index_t p) {
        return p == 1U;
    };

    // even if we ask wishlist for more blocks than what the peer has,
    // it should only return blocks [100..200)
    auto const spans = Wishlist{ mediator }.next(250, IsPieceOne);
    auto requested = tr_bitfield{ 250 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(100U, requested.count());
    EXPECT_EQ(0U, requested.count(0, 100));
    EXPECT_EQ(100U, requested.count(100, 200));
    EXPECT_EQ(0U, requested.count(200, 250));
}

TEST_F(PeerMgrWishlistTest, doesNotRequestSameBlockTwice)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 250 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // and we want all three pieces
    mediator.client_wants_piece_.insert(0);
    mediator.client_wants_piece_.insert(1);
    mediator.client_wants_piece_.insert(2);

    // allow the wishlist to build its cache
    auto wishlist = Wishlist{ mediator };

    // but we've already requested blocks [0..10) from this peer,
    // so we don't want to send repeated requests
    wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 10 });

    // even if we ask wishlist for all the blocks,
    // it should omit blocks [0..10) from the return set
    auto const spans = wishlist.next(250, PeerHasAllPieces);
    auto requested = tr_bitfield{ 250 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(240U, requested.count());
    EXPECT_EQ(0U, requested.count(0, 10));
    EXPECT_EQ(240U, requested.count(10, 250));
}

TEST_F(PeerMgrWishlistTest, endgameRequestsEachInFlightBlockFromOnlyOneAdditionalPeer)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 10 };
    mediator.piece_replication_[0] = 2;
    mediator.client_wants_piece_.insert(0);

    // A second peer gets no work under normal selection here -- the slow-tail
    // condition endgame exists for.
    mediator.peer_requests_.emplace_back(10);
    mediator.peer_requests_[0].set_span(0, 10);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 10 });
    EXPECT_TRUE(std::empty(wishlist.next(10, PeerHasAllPieces)));

    // Peer 1 already has the first half itself (e.g. from an earlier
    // backup), so it is only offered the second half.
    mediator.is_endgame_ = true;
    mediator.peer_requests_.emplace_back(10);
    mediator.peer_requests_[1].set_span(0, 5);
    static auto constexpr PeerHasFirstHalfInFlight = [](tr_block_index_t block) {
        return block < 5U;
    };
    auto spans = wishlist.next(10, PeerHasAllPieces, PeerHasFirstHalfInFlight);
    auto requested = tr_bitfield{ 10 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(5U, requested.count());
    EXPECT_EQ(0U, requested.count(0, 5));
    EXPECT_EQ(5U, requested.count(5, 10));

    // Peer 0 and peer 1 now both have all 10 blocks, so every block is at
    // its two-requester cap and a third peer gets nothing.
    mediator.peer_requests_[1].set_span(5, 10);
    wishlist.on_sent_request({ .begin = 5, .end = 10 });
    EXPECT_TRUE(std::empty(wishlist.next(10, PeerHasAllPieces)));

    // Peer 1's request for block 5 is rejected. Peer 0 still holds it, so
    // block 5 is a valid, capped endgame candidate again, not a free-for-all.
    mediator.peer_requests_[1].unset(5);
    wishlist.on_got_reject(5);
    spans = wishlist.next(1, PeerHasAllPieces);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(5U, spans[0].begin);
    EXPECT_EQ(6U, spans[0].end);

    // Once peer 0 also lets go, block 5 has no requesters left; it is
    // available the same way, this time through the plain unrequested path.
    mediator.peer_requests_[0].unset(5);
    wishlist.on_got_reject(5);
    spans = wishlist.next(1, PeerHasAllPieces);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(5U, spans[0].begin);
    EXPECT_EQ(6U, spans[0].end);
}

TEST_F(PeerMgrWishlistTest, endgameCapsDuplicatesPerPeer)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 10 };
    mediator.piece_replication_[0] = 3;
    mediator.client_wants_piece_.insert(0);

    // peer 0 holds every block, so all remaining work is endgame duplicates
    mediator.peer_requests_.emplace_back(10);
    mediator.peer_requests_[0].set_span(0, 10);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 10 });
    mediator.is_endgame_ = true;

    // a slow peer (cap 1) gets one duplicate, not all ten
    auto spans = wishlist.next(10, PeerHasAllPieces, {}, 1U);
    ASSERT_EQ(1U, std::size(spans));
    ASSERT_EQ(1U, spans[0].end - spans[0].begin);
    auto const dup = spans[0].begin;

    // once it holds that duplicate, it gets no more
    mediator.peer_requests_.emplace_back(10);
    mediator.peer_requests_[1].set(dup);
    auto const peer1_has_request = [&mediator](tr_block_index_t block) {
        return mediator.peer_requests_[1].test(block);
    };
    EXPECT_TRUE(std::empty(wishlist.next(10, PeerHasAllPieces, peer1_has_request, 1U)));

    // a peer allowed three gets three
    spans = wishlist.next(10, PeerHasAllPieces, {}, 3U);
    auto requested = tr_bitfield{ 10 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(3U, requested.count());
}

TEST_F(PeerMgrWishlistTest, endgameDuplicatesPreferHighPriorityPieces)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 10 };
    mediator.block_span_[1] = { .begin = 10, .end = 20 };
    mediator.block_span_[2] = { .begin = 20, .end = 30 };
    for (tr_piece_index_t piece = 0; piece < 3U; ++piece) {
        mediator.piece_replication_[piece] = 2;
        mediator.client_wants_piece_.insert(piece);
    }

    // the most wanted piece is neither first nor last by index
    mediator.piece_priority_[0] = TR_PRI_LOW;
    mediator.piece_priority_[1] = TR_PRI_HIGH;
    mediator.piece_priority_[2] = TR_PRI_NORMAL;

    // peer 0 holds every block, so all remaining work is endgame duplicates
    mediator.peer_requests_.emplace_back(30);
    mediator.peer_requests_[0].set_span(0, 30);
    mediator.is_endgame_ = true;

    auto wishlist = Wishlist{ mediator };
    for (auto const cap : { size_t{ 1U }, size_t{ 2U } }) {
        auto const spans = wishlist.next(30, PeerHasAllPieces, {}, cap);
        ASSERT_EQ(1U, std::size(spans));
        EXPECT_EQ(10U, spans[0].begin);
        EXPECT_EQ(10U + cap, spans[0].end);
    }
}

TEST_F(PeerMgrWishlistTest, endgameDuplicatesFollowSequentialOrder)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 10 };
    mediator.block_span_[1] = { .begin = 10, .end = 20 };
    mediator.block_span_[2] = { .begin = 20, .end = 30 };
    for (tr_piece_index_t piece = 0; piece < 3U; ++piece) {
        mediator.piece_replication_[piece] = 2;
        mediator.client_wants_piece_.insert(piece);
    }
    mediator.is_sequential_download_ = true;

    // peer 0 holds every block, so all remaining work is endgame duplicates
    mediator.peer_requests_.emplace_back(30);
    mediator.peer_requests_[0].set_span(0, 30);
    mediator.is_endgame_ = true;

    // sequential mode wants the first piece most
    auto const spans = Wishlist{ mediator }.next(30, PeerHasAllPieces, {}, 2U);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(0U, spans[0].begin);
    EXPECT_EQ(2U, spans[0].end);
}

TEST_F(PeerMgrWishlistTest, endgameCapDoesNotLimitUnrequestedBlocks)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 10 };
    mediator.block_span_[1] = { .begin = 10, .end = 20 };
    mediator.piece_replication_[0] = 2;
    mediator.piece_replication_[1] = 2;
    mediator.client_wants_piece_.insert(0);
    mediator.client_wants_piece_.insert(1);

    mediator.peer_requests_.emplace_back(20);
    mediator.peer_requests_[0].set_span(0, 10);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 10 });

    // outside endgame, the cap changes nothing: all 10 unrequested blocks
    auto spans = wishlist.next(20, PeerHasAllPieces, {}, 1U);
    auto requested = tr_bitfield{ 20 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(10U, requested.count());
    EXPECT_EQ(10U, requested.count(10, 20));

    // in endgame, unrequested blocks still come first and in full, plus
    // only the one allowed duplicate
    mediator.is_endgame_ = true;
    spans = wishlist.next(20, PeerHasAllPieces, {}, 1U);
    requested = tr_bitfield{ 20 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(11U, requested.count());
    EXPECT_EQ(10U, requested.count(10, 20));
    EXPECT_EQ(1U, requested.count(0, 10));
}

TEST_F(PeerMgrWishlistTest, endgameFastPeerDisplacesSlowRequester)
{
    static auto constexpr Slow = uint64_t{ 25U } * 1024U;
    static auto constexpr Fast = uint64_t{ 4U } * 1024U * 1024U;

    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 4 };
    mediator.piece_replication_[0] = 3;
    mediator.client_wants_piece_.insert(0);

    // a fast peer and a slow peer already hold every block: both slots taken
    mediator.peer_requests_.emplace_back(4);
    mediator.peer_requests_.emplace_back(4);
    mediator.peer_requests_[0].set_span(0, 4);
    mediator.peer_requests_[1].set_span(0, 4);
    mediator.peer_speeds_ = { Fast, Slow };

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 4 });
    mediator.is_endgame_ = true;

    // not past the cap without a speed, or less than 4x the slowest holder
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces, {}, 4U)));
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces, {}, 4U, Slow * 3U)));

    // a much faster peer gets them, still bounded by its duplicate cap
    auto spans = wishlist.next(4, PeerHasAllPieces, {}, 2U, Fast);
    auto requested = tr_bitfield{ 4 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(2U, requested.count());

    // but not where both holders are fast
    mediator.peer_speeds_ = { Fast, Fast };
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces, {}, 4U, Fast)));

    // a requester with no measured speed yet counts as slow, but only a
    // peer faster by the absolute margin displaces it
    mediator.peer_speeds_ = { Fast };
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces, {}, 4U, Wishlist::EndgameOutpaceMinMargin - 1U)));
    spans = wishlist.next(4, PeerHasAllPieces, {}, 4U, Wishlist::EndgameOutpaceMinMargin);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(0U, spans[0].begin);
    EXPECT_EQ(4U, spans[0].end);
}

TEST_F(PeerMgrWishlistTest, endgameRejectDoesNotFreeABlockStillHeldByAnotherPeer)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 1 };
    mediator.piece_replication_[0] = 2;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;

    // Two peers already hold this block, capping it at two requesters. A
    // reject or cancel of just one must not open the door to a third.
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_[0].set(0);
    mediator.peer_requests_[1].set(0);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 1 });

    // Real peers clear their own bit before notifying the wishlist (see
    // tr_peerMsgsImpl::cancel_block_request and the reject handler in
    // peer-msgs.cc); reproduce that ordering here.
    mediator.peer_requests_[0].unset(0);
    wishlist.on_got_reject(0);

    // Peer 1 still holds the block, so this must return nothing even with
    // endgame off -- a wrongly freed block would come back via the plain,
    // uncapped unrequested path instead.
    mediator.is_endgame_ = false;
    EXPECT_TRUE(std::empty(wishlist.next(1, PeerHasAllPieces)));

    // Once peer 1 also lets go, the block is free again.
    mediator.peer_requests_[1].unset(0);
    wishlist.on_sent_cancel(0);
    EXPECT_FALSE(std::empty(wishlist.next(1, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, reselectedPieceLeavesRequestedBlocksToTheirRequesters)
{
    static auto constexpr FastSpeed = uint64_t{ 1024U } * 1024U;

    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 4 };
    mediator.piece_replication_[0] = 3;
    mediator.client_wants_piece_.insert(0);

    // two fast peers request block 0, one of them block 1, and a webseed block 2
    mediator.peer_requests_.assign(2, tr_bitfield{ 4 });
    mediator.peer_requests_[0].set_span(0, 2);
    mediator.peer_requests_[1].set(0);
    mediator.peer_speeds_ = { FastSpeed, FastSpeed };
    mediator.webseed_requests_.insert(2);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 3 });

    // deselecting the piece doesn't cancel its requests
    mediator.client_wants_piece_.erase(0);
    wishlist.on_files_wanted_changed();
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces)));
    mediator.client_wants_piece_.insert(0);
    wishlist.on_files_wanted_changed();

    // a slower peer only gets the block that nobody requested
    auto const spans = wishlist.next(4, PeerHasAllPieces, {}, 4, FastSpeed / 2U);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(3U, spans.front().begin);
    EXPECT_EQ(4U, spans.front().end);

    // a block goes back in the pool once its last requester lets go
    mediator.peer_requests_[0].unset(1);
    wishlist.on_got_reject(1);
    auto const freed = wishlist.next(4, PeerHasAllPieces);
    ASSERT_EQ(2U, std::size(freed));
    EXPECT_EQ(1U, freed.front().begin);
    EXPECT_EQ(2U, freed.front().end);
}

TEST_F(PeerMgrWishlistTest, endgameGuardDoesNotDependOnEndgameStillBeingActive)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 1 };
    mediator.piece_replication_[0] = 2;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;

    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_[0].set(0);
    mediator.peer_requests_[1].set(0);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 1 });

    // The torrent leaves endgame (e.g. unrelated peer churn dropped total
    // in-flight bytes below what's left to download) *before* peer 0's
    // request ends, not after. The block still has a real second requester;
    // whether the torrent as a whole currently reads as "in endgame" is a
    // different question and must not decide this.
    mediator.is_endgame_ = false;
    mediator.peer_requests_[0].unset(0);
    wishlist.on_got_reject(0);

    EXPECT_TRUE(std::empty(wishlist.next(1, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, cancelForAnAlreadyDeliveredBlockDoesNotReviveIt)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 1 };
    mediator.piece_replication_[0] = 2;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;

    // Two peers hold the block, an endgame duplicate.
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_[0].set(0);
    mediator.peer_requests_[1].set(0);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 1 });

    // Peer 0 delivers the block first. Production cancels the redundant
    // request before it tells the wishlist or torrent that the block arrived.
    mediator.peer_requests_[0].unset(0);
    mediator.peer_requests_[1].unset(0);
    wishlist.on_sent_cancel(0);

    // The block is then recorded as received. It must not remain in the pool
    // for a third peer to redundantly fetch.
    mediator.client_has_block_.insert(0);
    wishlist.on_got_block(0);

    EXPECT_TRUE(std::empty(wishlist.next(1, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, endgameChokeDoesNotFreeABlockStillHeldByAnotherPeer)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 1 };
    mediator.piece_replication_[0] = 2;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;

    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_[0].set(0);
    mediator.peer_requests_[1].set(0);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 1 });

    // Unlike a reject or cancel, a choking peer's own bit is still set when
    // the wishlist is notified (tr_peerMsgsImpl clears it right after), so
    // the guard must not count it as an extra peer.
    auto const choked = mediator.peer_requests_[0];
    wishlist.on_got_choke(choked);
    mediator.peer_requests_[0].unset(0);

    // Peer 1 still holds the block, even with endgame now off.
    mediator.is_endgame_ = false;
    EXPECT_TRUE(std::empty(wishlist.next(1, PeerHasAllPieces)));

    // Peer 1 disconnects next, with the same still-set-at-call-time ordering.
    mediator.is_endgame_ = true;
    auto const disconnected = mediator.peer_requests_[1];
    wishlist.on_peer_disconnect(tr_bitfield{ 300 }, disconnected);
    mediator.peer_requests_[1].unset(0);

    mediator.is_endgame_ = false;
    EXPECT_FALSE(std::empty(wishlist.next(1, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, endgameSkipsBlockAlreadyRequestedByWebseed)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 1 };
    mediator.piece_replication_[0] = 1;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;

    // Only a webseed holds this block; count_active_requests() alone would
    // read 0 and wrongly offer it to a peer too.
    mediator.webseed_requests_.insert(0);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 1 });

    EXPECT_TRUE(std::empty(wishlist.next(1, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, rejectDoesNotFreeABlockStillHeldByAWebseed)
{
    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 1 };
    mediator.piece_replication_[0] = 1;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;

    // Peer and webseed both hold the block. The peer's request is rejected,
    // the webseed's isn't, so the block stays out of the pool.
    mediator.peer_requests_.emplace_back(1);
    mediator.peer_requests_[0].set(0);
    mediator.webseed_requests_.insert(0);

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 1 });

    mediator.peer_requests_[0].unset(0);
    wishlist.on_got_reject(0);

    mediator.is_endgame_ = false;
    EXPECT_TRUE(std::empty(wishlist.next(1, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, endgameStateMatchesActiveRequestsThroughRandomEvents)
{
    auto constexpr BlockCount = tr_block_index_t{ 64 };
    auto constexpr PeerCount = size_t{ 8 };
    auto constexpr QueueSize = size_t{ 4 };

    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = BlockCount };
    mediator.piece_replication_[0] = PeerCount;
    mediator.client_wants_piece_.insert(0);
    mediator.is_endgame_ = true;
    mediator.peer_requests_ = std::vector<tr_bitfield>(PeerCount, tr_bitfield{ BlockCount });

    auto wishlist = Wishlist{ mediator };
    auto is_available = std::vector<bool>(BlockCount);
    auto is_complete = std::vector<bool>(BlockCount);

    // The wishlist gets the same sent-request notification the peer manager
    // would send in production.
    for (auto block = tr_block_index_t{}; block < BlockCount; ++block) {
        mediator.peer_requests_[block % PeerCount].set(block);
    }
    wishlist.on_sent_request({ .begin = 0, .end = BlockCount });

    auto const active_request_count = [&mediator](tr_block_index_t const block) {
        return std::ranges::count_if(mediator.peer_requests_, [block](auto const& requests) { return requests.test(block); });
    };

    auto const seed = std::array<uint32_t, 1>{ 0x8935U };
    auto seed_sequence = std::seed_seq{ seed.begin(), seed.end() };
    auto random = std::minstd_rand{ seed_sequence };
    for (auto iteration = size_t{}; iteration < 1000U; ++iteration) {
        auto const peer = iteration % PeerCount;
        auto const peer_has_active_request = [&mediator, peer](tr_block_index_t const block) {
            return mediator.peer_requests_[peer].test(block);
        };

        auto n_normal = size_t{};
        auto n_endgame = size_t{};
        for (auto block = tr_block_index_t{}; block < BlockCount; ++block) {
            if (is_complete[block] || peer_has_active_request(block)) {
                continue;
            }

            if (is_available[block]) {
                ++n_normal;
            } else if (active_request_count(block) < 2U) {
                ++n_endgame;
            }
        }

        auto const expected = std::min(QueueSize, n_normal + n_endgame);
        auto const spans = wishlist.next(QueueSize, PeerHasAllPieces, peer_has_active_request);
        auto n_selected = size_t{};
        for (auto const& [begin, end] : spans) {
            for (auto block = begin; block < end; ++block) {
                ASSERT_FALSE(is_complete[block]);
                ASSERT_FALSE(peer_has_active_request(block));
                ASSERT_TRUE(is_available[block] || active_request_count(block) < 2U);
                mediator.peer_requests_[peer].set(block);
                is_available[block] = false;
                ++n_selected;
            }
            wishlist.on_sent_request({ .begin = begin, .end = end });
        }
        ASSERT_EQ(expected, n_selected);

        // Releasing one of two requesters must leave the block off-limits to
        // the plain unrequested pool as long as the other one remains.
        auto const first = static_cast<tr_block_index_t>(random() % BlockCount);
        auto block = first;
        while (is_complete[block] || active_request_count(block) == 0U) {
            block = (block + 1U) % BlockCount;
            if (block == first) {
                break;
            }
        }

        if (is_complete[block] || active_request_count(block) == 0U) {
            break;
        }

        auto const request_peer = std::ranges::find_if(mediator.peer_requests_, [block](auto const& requests) {
            return requests.test(block);
        });
        ASSERT_NE(std::end(mediator.peer_requests_), request_peer);
        request_peer->unset(block);
        auto const remaining = active_request_count(block);

        switch (random() % 3U) {
        case 0U:
            is_available[block] = remaining == 0;
            wishlist.on_got_reject(block);
            break;

        case 1U:
            is_available[block] = remaining == 0;
            wishlist.on_sent_cancel(block);
            break;

        default:
            is_complete[block] = true;
            mediator.client_has_block_.insert(block);
            wishlist.on_got_block(block);
            break;
        }
    }
}

TEST_F(PeerMgrWishlistTest, endgameDisplacementsOnlyAddNoNewDuplicates)
{
    static auto constexpr Slow = uint64_t{ 25U } * 1024U;
    static auto constexpr Fast = uint64_t{ 4U } * 1024U * 1024U;
    static auto constexpr DisplacementsOnly = Wishlist::EndgameDuplicates::DisplacementsOnly;

    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 4 };
    mediator.piece_replication_[0] = 3;
    mediator.client_wants_piece_.insert(0);

    // two slow peers hold blocks 0-1, only the first holds blocks 2-3
    mediator.peer_requests_.emplace_back(4);
    mediator.peer_requests_.emplace_back(4);
    mediator.peer_requests_[0].set_span(0, 4);
    mediator.peer_requests_[1].set_span(0, 2);
    mediator.peer_speeds_ = { Slow, Slow };

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 4 });
    mediator.is_endgame_ = true;

    // without displacements, blocks 2-3 would be new duplicates: none
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces, {}, 4U, Slow, DisplacementsOnly)));

    // a fast peer still displaces a slow requester of blocks 0-1, which
    // costs no budget, but takes no new duplicate of blocks 2-3
    auto const spans = wishlist.next(4, PeerHasAllPieces, {}, 4U, Fast, DisplacementsOnly);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(0U, spans[0].begin);
    EXPECT_EQ(2U, spans[0].end);

    // with any duplicates allowed it takes those too
    auto const all = wishlist.next(4, PeerHasAllPieces, {}, 4U, Fast, Wishlist::EndgameDuplicates::Any);
    ASSERT_EQ(1U, std::size(all));
    EXPECT_EQ(0U, all[0].begin);
    EXPECT_EQ(4U, all[0].end);
}

TEST_F(PeerMgrWishlistTest, endgameDisplacementsOnlySkipsDuplicateCountForSlowPeer)
{
    static auto constexpr Slow = uint64_t{ 25U } * 1024U;
    static auto constexpr Fast = uint64_t{ 4U } * 1024U * 1024U;
    static auto constexpr DisplacementsOnly = Wishlist::EndgameDuplicates::DisplacementsOnly;

    auto mediator = MockMediator{};
    mediator.block_span_[0] = { .begin = 0, .end = 4 };
    mediator.piece_replication_[0] = 3;
    mediator.client_wants_piece_.insert(0);
    mediator.peer_requests_.emplace_back(4);
    mediator.peer_requests_.emplace_back(4);
    mediator.peer_requests_[0].set_span(0, 4);
    mediator.peer_requests_[1].set_span(0, 2);
    mediator.peer_speeds_ = { Slow, Slow };

    auto wishlist = Wishlist{ mediator };
    wishlist.on_sent_request({ .begin = 0, .end = 4 });
    mediator.is_endgame_ = true;

    // the duplicate count is the only caller of this callback when no block
    // is picked, so a call means the count ran
    auto n_calls = 0U;
    auto const peer_has_active_request = [&n_calls](tr_block_index_t) {
        ++n_calls;
        return false;
    };

    // a peer that can't displace anyone never needs the count
    EXPECT_TRUE(std::empty(wishlist.next(4, PeerHasAllPieces, peer_has_active_request, 4U, Slow, DisplacementsOnly)));
    EXPECT_EQ(0U, n_calls);

    // a fast peer does
    EXPECT_FALSE(std::empty(wishlist.next(4, PeerHasAllPieces, peer_has_active_request, 4U, Fast, DisplacementsOnly)));
    EXPECT_GT(n_calls, 0U);
}

TEST_F(PeerMgrWishlistTest, outpacedSpeedLimitMatchesOutpaces)
{
    for (
        auto const peer_speed :
        { Wishlist::EndgameOutpaceMinMargin, uint64_t{ 100U } * 1024U, uint64_t{ 4U } * 1024U * 1024U }) {
        auto const limit = Wishlist::outpaced_speed_limit(peer_speed);
        for (
            auto const speed :
            { uint64_t{}, std::max(limit, uint64_t{ 1U }) - 1U, limit, limit + 1U, peer_speed / 2U, peer_speed }) {
            EXPECT_EQ(Wishlist::outpaces(peer_speed, speed), speed <= limit) << peer_speed << ' ' << speed;
        }
    }
}

TEST_F(PeerMgrWishlistTest, blockRequesterCountsFollowActiveRequests)
{
    static auto constexpr BlockCount = tr_block_index_t{ 8 };

    auto counts = BlockRequesterCounts{};
    auto first = tr_bitfield{ BlockCount };
    auto second = tr_bitfield{ BlockCount };

    // the same order as tr_peer: counts first, then the bits
    auto const request = [&counts](tr_bitfield& requests, tr_block_span_t const span) {
        counts.on_requested(requests, span);
        requests.set_span(span.begin, span.end);
    };
    auto const release = [&counts](tr_bitfield& requests, tr_block_span_t const span) {
        for (auto block = span.begin; block < span.end; ++block) {
            if (requests.test(block)) {
                counts.on_released(block);
                requests.unset(block);
            }
        }
    };
    auto const expect_counts = [&counts](std::array<uint8_t, BlockCount> const& expected) {
        for (auto block = tr_block_index_t{}; block < BlockCount; ++block) {
            EXPECT_EQ(expected[block], counts.count(block)) << block;
        }
        EXPECT_EQ(
            static_cast<size_t>(std::ranges::count_if(expected, [](uint8_t const n) { return n > 0U; })),
            counts.requested_block_count());
    };

    request(first, { .begin = 0, .end = 4 });
    expect_counts({ 1, 1, 1, 1, 0, 0, 0, 0 });

    // overlapping spans only count the blocks that change
    request(first, { .begin = 2, .end = 6 });
    expect_counts({ 1, 1, 1, 1, 1, 1, 0, 0 });

    // a requester joins with requests it already holds
    second.set_span(3, 8);
    counts.add(second);
    expect_counts({ 1, 1, 1, 2, 2, 2, 1, 1 });

    // releasing twice only counts once
    release(first, { .begin = 0, .end = 4 });
    release(first, { .begin = 0, .end = 4 });
    expect_counts({ 0, 0, 0, 1, 2, 2, 1, 1 });

    // a requester leaves
    counts.remove(second);
    expect_counts({ 0, 0, 0, 0, 1, 1, 0, 0 });

    EXPECT_EQ(0U, counts.count(BlockCount * 2U));
}

TEST_F(PeerMgrWishlistTest, blockRequesterCountsHoldStorageOnlyWhileDownloading)
{
    static auto constexpr BlockCount = tr_block_index_t{ 8 };

    auto counts = BlockRequesterCounts{};
    auto requests = tr_bitfield{ BlockCount };

    // a peer joining a torrent we only seed allocates nothing
    counts.add(requests);
    counts.on_requested(requests, { .begin = 3, .end = 3 });
    EXPECT_EQ(0U, counts.storage_size());

    // the first real request does
    counts.on_requested(requests, { .begin = 2, .end = 4 });
    requests.set_span(2, 4);
    EXPECT_LE(4U, counts.storage_size());

    // the torrent stops downloading with requests still in flight...
    counts.release_when_idle();
    EXPECT_EQ(1U, counts.count(2));
    counts.on_released(2);
    requests.unset(2);
    EXPECT_EQ(1U, counts.count(3));

    // ...so the storage goes with the last of them
    counts.remove(requests);
    requests.set_has_none();
    EXPECT_EQ(0U, counts.storage_size());
    EXPECT_EQ(0U, counts.requested_block_count());
    EXPECT_EQ(0U, counts.count(3));

    // downloading again allocates it again, and keeps it between requests
    counts.on_requested(requests, { .begin = 0, .end = 1 });
    requests.set(0);
    EXPECT_EQ(1U, counts.count(0));
    counts.on_released(0);
    requests.unset(0);
    EXPECT_NE(0U, counts.storage_size());

    // with nothing in flight, it goes at once
    counts.release_when_idle();
    EXPECT_EQ(0U, counts.storage_size());
}

TEST_F(PeerMgrWishlistTest, blockRequesterCountsLeaveOutDeselectedBlocks)
{
    static auto constexpr BlockCount = tr_block_index_t{ 8 };

    auto wanted = MockWanted{ BlockCount };
    auto counts = BlockRequesterCounts{ &wanted };
    auto requests = tr_bitfield{ BlockCount };

    // two blocks left, one of them requested: not every wanted block is covered
    counts.on_requested(requests, { .begin = 6, .end = 7 });
    requests.set(6);
    EXPECT_EQ(1U, counts.requested_wanted_block_count());

    // a request for a piece deselected while in flight covers nothing we need,
    // so it must not make the remaining wanted block look requested
    counts.on_requested(requests, { .begin = 0, .end = 1 });
    requests.set(0);
    wanted.wanted_.unset_span(0, 4);
    counts.on_wanted_changed();
    EXPECT_EQ(2U, counts.requested_block_count());
    EXPECT_EQ(1U, counts.requested_wanted_block_count());

    // requests in a deselected piece come and go without counting
    counts.on_requested(requests, { .begin = 1, .end = 3 });
    requests.set_span(1, 3);
    EXPECT_EQ(1U, counts.requested_wanted_block_count());
    counts.on_released(0);
    requests.unset(0);
    EXPECT_EQ(1U, counts.requested_wanted_block_count());

    // reselected, they count again
    wanted.wanted_.set_span(0, 4);
    counts.on_wanted_changed();
    EXPECT_EQ(3U, counts.requested_wanted_block_count());

    counts.remove(requests);
    EXPECT_EQ(0U, counts.requested_wanted_block_count());
}

TEST_F(PeerMgrWishlistTest, blockRequesterCountsMatchBitfieldsThroughRandomChanges)
{
    static auto constexpr BlockCount = tr_block_index_t{ 64 };
    static auto constexpr RequesterCount = size_t{ 4 };

    auto wanted = MockWanted{ BlockCount };
    auto counts = BlockRequesterCounts{ &wanted };
    auto requests = std::vector<tr_bitfield>(RequesterCount, tr_bitfield{ BlockCount });
    auto is_counted = std::vector<bool>(RequesterCount, true);

    auto const seed = std::array<uint32_t, 1>{ 0x5eedU };
    auto seed_sequence = std::seed_seq{ seed.begin(), seed.end() };
    auto random = std::minstd_rand{ seed_sequence };
    for (auto iteration = size_t{}; iteration < 2000U; ++iteration) {
        auto const requester = random() % RequesterCount;
        auto& bits = requests[requester];
        if (random() % 20U == 0U) {
            // a file selection change
            auto const begin = static_cast<tr_block_index_t>(random() % BlockCount);
            auto const end = std::min(BlockCount, begin + 1U + static_cast<tr_block_index_t>(random() % 16U));
            wanted.wanted_.set_span(begin, end, random() % 2U == 0U);
            counts.on_wanted_changed();
        } else if (random() % 10U == 0U) {
            // a requester leaves or rejoins
            if (is_counted[requester]) {
                counts.remove(bits);
            } else {
                counts.add(bits);
            }
            is_counted[requester] = !is_counted[requester];
        } else {
            auto const begin = static_cast<tr_block_index_t>(random() % BlockCount);
            auto const end = std::min(BlockCount, begin + 1U + static_cast<tr_block_index_t>(random() % 8U));
            auto const requested = random() % 2U == 0U;
            if (is_counted[requester] && requested) {
                counts.on_requested(bits, { .begin = begin, .end = end });
            } else if (is_counted[requester]) {
                for (auto block = begin; block < end; ++block) {
                    if (bits.test(block)) {
                        counts.on_released(block);
                    }
                }
            }
            bits.set_span(begin, end, requested);
        }

        auto n_requested = size_t{};
        auto n_requested_wanted = size_t{};
        for (auto block = tr_block_index_t{}; block < BlockCount; ++block) {
            auto expected = size_t{};
            for (size_t i = 0; i < RequesterCount; ++i) {
                expected += is_counted[i] && requests[i].test(block) ? 1U : 0U;
            }
            ASSERT_EQ(expected, counts.count(block)) << iteration << ' ' << block;
            n_requested += expected > 0U ? 1U : 0U;
            n_requested_wanted += expected > 0U && wanted.wanted_.test(block) ? 1U : 0U;
        }
        ASSERT_EQ(n_requested, counts.requested_block_count()) << iteration;
        ASSERT_EQ(n_requested_wanted, counts.requested_wanted_block_count()) << iteration;
    }
}

TEST_F(PeerMgrWishlistTest, sequentialDownload)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 250 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want all three pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);

        // we enabled sequential download
        mediator.is_sequential_download_ = true;

        return Wishlist{ mediator }.next(n_wanted, PeerHasAllPieces);
    };

    // first piece is downloaded first, then last piece, since in sequential
    // mode we do not prefer pieces close to completion.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;

    // when nothing is downloaded yet: 100 blocks should all come from piece 0
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 250 };
        auto const spans = get_spans(100);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 250));
    }

    // Same premise as previous test, but ask for more blocks:
    // 100 from piece 0, then piece 2 (last) before piece 1.
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 250 };
        auto const spans = get_spans(150);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 200));
        EXPECT_EQ(50U, requested.count(200, 250));
    }
}

TEST_F(PeerMgrWishlistTest, sequentialDownloadFromPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: four pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };
        mediator.block_span_[3] = { .begin = 300, .end = 400 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // and we want all pieces
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // we enabled sequential download, from piece 2
        mediator.is_sequential_download_ = true;
        mediator.sequential_download_from_piece_ = 2;

        return Wishlist{ mediator }.next(n_wanted, PeerHasAllPieces);
    };

    // First and last piece come first in sequential download mode regardless
    // of "sequential download from piece", piece 2 comes next.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;

    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 400 };
        auto const spans = get_spans(300);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(300U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 200));
        // piece 2 should be downloaded before piece 1
        EXPECT_EQ(100U, requested.count(200, 300));
        EXPECT_EQ(100U, requested.count(300, 400));
    }
}

TEST_F(PeerMgrWishlistTest, doesNotRequestTooManyBlocks)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 250 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // and we want everything
    for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
        mediator.client_wants_piece_.insert(i);
    }

    // but we only ask for 10 blocks,
    // so that's how many we should get back
    static constexpr auto NumWanted = 10U;
    auto const spans = Wishlist{ mediator }.next(NumWanted, PeerHasAllPieces);
    auto n_got = size_t{};
    for (auto const& [begin, end] : spans) {
        n_got += end - begin;
    }
    EXPECT_EQ(NumWanted, n_got);
}

TEST_F(PeerMgrWishlistTest, prefersHighPriorityPieces)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // and the second piece is high priority
        mediator.piece_priority_[1] = TR_PRI_HIGH;

        return Wishlist{ mediator }.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist should pick the high priority piece's blocks first.
    //
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(10);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(10U, requested.count());
        EXPECT_EQ(0U, requested.count(0, 100));
        EXPECT_EQ(10U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, prefersNearlyCompletePieces)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, same size
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // but some pieces are closer to completion than others
        static auto constexpr MissingBlockCount = std::array{ 10U, 20U, 100U };
        static_assert(std::size(MissingBlockCount) == 3);
        for (tr_piece_index_t piece = 0; piece < 3; ++piece) {
            auto const& [begin, end] = mediator.block_span_[piece];
            auto const have_end = end - MissingBlockCount[piece];

            for (tr_piece_index_t i = begin; i < have_end; ++i) {
                mediator.client_has_block_.insert(i);
            }
        }

        return Wishlist{ mediator }.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to get pieces completed ASAP, so it
    // should pick the ones with the fewest missing blocks first.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(10);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(10U, requested.count());
        EXPECT_EQ(10U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the second piece is also the second-closest to completion,
    // those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(20);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(20U, requested.count());
        EXPECT_EQ(10U, requested.count(0, 100));
        EXPECT_EQ(10U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, prefersRarerPieces)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // but some pieces are rarer than others
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 3;
        mediator.piece_replication_[2] = 2;

        return Wishlist{ mediator }.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to request rarer pieces, so it
    // should pick the ones with the smallest replication.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(100);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the third piece is the second-rarest, those blocks
    // should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 200));
        EXPECT_EQ(50U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, peerDisconnectDecrementsReplication)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // all pieces had the same rarity
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // a peer that has only the first piece disconnected, now the
        // first piece should be the rarest piece according to the cache
        auto have = tr_bitfield{ 3 };
        have.set(0);
        wishlist.on_peer_disconnect(have, tr_bitfield{ 300 });

        // this is what a real mediator should return at this point:
        // mediator.piece_replication_[0] = 1;

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to request rarer pieces, so it
    // should pick the ones with the smallest replication.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(100);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the second and third piece are the second-rarest,
    // those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(50U, requested.count(100, 300));
    }
}

TEST_F(PeerMgrWishlistTest, gotBadPieceResetsPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // all pieces had the same rarity
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we already requested 50 blocks each from every piece
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 50 });
        wishlist.on_sent_request(tr_block_span_t{ .begin = 100, .end = 150 });
        wishlist.on_sent_request(tr_block_span_t{ .begin = 200, .end = 250 });

        // we request the rest of a random piece
        auto const random_piece = tr_rand_int(3U);
        wishlist.on_sent_request(tr_block_span_t{ .begin = (random_piece * 100U) + 50U, .end = (random_piece + 1U) * 100U });

        // the random piece turns out to be corrupted, so all blocks should be missing again
        wishlist.on_got_bad_piece(random_piece);

        return std::pair{ wishlist.next(n_wanted, PeerHasAllPieces), random_piece };
    };

    // The wishlist should request the bad piece last, since it now became
    // the piece with the most unrequested blocks.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const [spans, bad_piece] = get_spans(101);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(101U, requested.count());
        EXPECT_EQ(1U, requested.count(bad_piece * size_t{ 100U }, (bad_piece + 1U) * size_t{ 100U }));
    }
}

TEST_F(PeerMgrWishlistTest, gotBitfieldIncrementsReplication)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // all pieces had the same rarity
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // a peer with first 2 pieces connected and sent a bitfield, now the
        // third piece should be the rarest piece according to the cache
        auto have = tr_bitfield{ 3 };
        have.set_span(0, 2);
        wishlist.on_got_bitfield(have);

        // this is what a real mediator should return at this point:
        // mediator.piece_replication_[0] = 3;
        // mediator.piece_replication_[1] = 3;

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to request rarer pieces, so it
    // should pick the ones with the smallest replication.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(100);
        auto requested = tr_bitfield{ 300 };
        for (auto const& span : spans) {
            requested.set_span(span.begin, span.end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(0U, requested.count(0, 200));
        EXPECT_EQ(100U, requested.count(200, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the first and second piece are the second-rarest,
    // those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& span : spans) {
            requested.set_span(span.begin, span.end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(50U, requested.count(0, 200));
        EXPECT_EQ(100U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, staleBitfieldDecrementsReplication)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // all pieces had the same rarity
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // a peer that has only the first piece sent a duplicated
        // bitfield message. We need to undo the bookkeeping from
        // the previous bitfield message.
        auto have = tr_bitfield{ 3 };
        have.set(0);
        wishlist.on_stale_bitfield(have);

        // this is what a real mediator should return at this point:
        // mediator.piece_replication_[0] = 1;

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to request rarer pieces, so it
    // should pick the ones with the smallest replication.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(100);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the second and third piece are the second-rarest,
    // those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(50U, requested.count(100, 300));
    }
}

TEST_F(PeerMgrWishlistTest, sentRequestsResortsPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we requested block 0 from someone, the wishlist should resort the
        // candidate list cache
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 1 });

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to get pieces completed ASAP, so it
    // should pick the ones with the fewest unrequested blocks first.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(100);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(99U, requested.count(0, 100));
        EXPECT_EQ(1U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the first and second piece are the second nearest
    // to completion, those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(99U, requested.count(0, 100));
        EXPECT_EQ(51U, requested.count(100, 300));
    }
}

TEST_F(PeerMgrWishlistTest, gotBlockResortsPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we received block 0 from someone, the wishlist should resort the
        // candidate list cache
        wishlist.on_got_block(0);

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to get pieces completed ASAP, so it
    // should pick the ones with the fewest unrequested blocks first.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(100);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(100U, requested.count());
        EXPECT_EQ(99U, requested.count(0, 100));
        EXPECT_EQ(1U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the first and second piece are the second nearest
    // to completion, those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(99U, requested.count(0, 100));
        EXPECT_EQ(51U, requested.count(100, 300));
    }
}

TEST_F(PeerMgrWishlistTest, gotHaveIncrementsReplication)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // all pieces had the same rarity
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // a peer sent a "Have" message for the first piece, now the
        // first piece should be the least rare piece according to the cache
        wishlist.on_got_have(0);

        // this is what a real mediator should return at this point:
        // mediator.piece_replication_[0] = 3;

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to request rarer pieces, so it
    // should pick the ones with the smallest replication.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(200);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(200U, requested.count());
        EXPECT_EQ(0U, requested.count(0, 100));
        EXPECT_EQ(200U, requested.count(100, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    // Since the first and second piece are the second-rarest,
    // those blocks should be next in line.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(250);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(250U, requested.count());
        EXPECT_EQ(50U, requested.count(0, 100));
        EXPECT_EQ(200U, requested.count(100, 300));
    }
}

TEST_F(PeerMgrWishlistTest, gotChokeResetsRequestedBlocks)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peers has all pieces
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we have active requests to the first 250 blocks
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 250 });

        // a peer sent a "Choke" message, which cancels some active requests
        tr_bitfield requested{ 300 };
        requested.set_span(0, 10);
        wishlist.on_got_choke(requested);

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist only picks blocks with no active requests, which are
    // [0, 10) and [250, 300).
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(300);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(60U, requested.count());
        EXPECT_EQ(10U, requested.count(0, 10));
        EXPECT_EQ(0U, requested.count(10, 250));
        EXPECT_EQ(50U, requested.count(250, 300));
    }
}

TEST_F(PeerMgrWishlistTest, requestsSentBeforeTheWishlistExistedAreNotRepeated)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing and wanted, that peers have
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 300 };
    for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
        mediator.piece_replication_[i] = 1;
        mediator.client_wants_piece_.insert(i);
    }

    // setup: requests in flight to [50, 150) and [280, 290)
    mediator.active_requests_ = tr_bitfield{ 300 };
    mediator.active_requests_.set_span(50, 150);
    mediator.active_requests_.set_span(280, 290);

    auto wishlist = Wishlist{ mediator };

    auto requested = tr_bitfield{ 300 };
    for (auto const& [begin, end] : wishlist.next(300, PeerHasAllPieces)) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(190U, requested.count());
    EXPECT_EQ(0U, requested.count(50, 150));
    EXPECT_EQ(0U, requested.count(280, 290));
}

TEST_F(PeerMgrWishlistTest, requestsInFlightForAPieceWantedAgainAreNotRepeated)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing and wanted, that peers have
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 300 };
    for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
        mediator.piece_replication_[i] = 1;
        mediator.client_wants_piece_.insert(i);
    }

    auto wishlist = Wishlist{ mediator };

    // setup: requests in flight to [100, 150)
    mediator.active_requests_ = tr_bitfield{ 300 };
    mediator.active_requests_.set_span(100, 150);
    wishlist.on_sent_request({ .begin = 100, .end = 150 });

    // piece 1 stops being wanted, then is wanted again, while those requests are in flight
    mediator.client_wants_piece_.erase(1);
    wishlist.on_files_wanted_changed();
    mediator.client_wants_piece_.insert(1);
    wishlist.on_files_wanted_changed();

    auto requested = tr_bitfield{ 300 };
    for (auto const& [begin, end] : wishlist.next(300, PeerHasAllPieces)) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(250U, requested.count());
    EXPECT_EQ(0U, requested.count(100, 150));
}

TEST_F(PeerMgrWishlistTest, gotHaveAllDoesNotAffectOrder)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // all pieces have different rarity
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 3;

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // a peer sent a "Have All" message, this should not affect the piece order
        wishlist.on_got_have_all();

        // this is what a real mediator should return at this point:
        // mediator.piece_replication_[0] = 2;
        // mediator.piece_replication_[1] = 3;
        // mediator.piece_replication_[2] = 4;

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist prefers to request rarer pieces, so it
    // should pick the ones with the smallest replication.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(150);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(50U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(250);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(250U, requested.count());
        EXPECT_EQ(200U, requested.count(0, 200));
        EXPECT_EQ(50U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, gotRejectResetsBlock)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peers has all pieces
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we have active requests to the first 250 blocks
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 250 });

        // a peer sent some "Reject" messages, which cancels active requests
        auto rejected_bitfield = tr_bitfield{ 300 };
        for (tr_block_index_t i = 0, n = tr_rand_int(250U); i <= n; ++i) {
            auto const block = tr_rand_int(250U);
            rejected_bitfield.set(block);
            wishlist.on_got_reject(block);
        }

        return std::pair{ wishlist.next(n_wanted, PeerHasAllPieces), std::move(rejected_bitfield) };
    };

    // wishlist only picks blocks with no active requests, which are
    // [250, 300) and some other random blocks.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const [spans, expected] = get_spans(300);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(50U + expected.count(), requested.count());
        EXPECT_EQ(50U, requested.count(250, 300));
        for (tr_block_index_t i = 0; i < 250; ++i) {
            EXPECT_EQ(expected.test(i), requested.test(i));
        }
    }
}

TEST_F(PeerMgrWishlistTest, gotRejectResortsPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: two pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };

        // peers has all pieces
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;

        // and we want everything
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we have active requests to the first 50 blocks of each piece
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 50 });
        wishlist.on_sent_request(tr_block_span_t{ .begin = 100, .end = 150 });

        // a peer sent a "Reject" messages, which cancels active requests
        auto const random_piece = tr_rand_int(2U);
        wishlist.on_got_reject(mediator.block_span_[random_piece].begin);

        return std::pair{ wishlist.next(n_wanted, PeerHasAllPieces), 1U - random_piece };
    };

    // wishlist prioritises pieces that have fewer unrequested blocks.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const [spans, expected_piece] = get_spans(1);
        auto requested = tr_bitfield{ 200 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(1U, requested.count());
        EXPECT_TRUE(requested.test((expected_piece * 100U) + 50U));
    }
}

TEST_F(PeerMgrWishlistTest, sentCancelResetsBlocks)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peers has all pieces
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we have active requests to the first 250 blocks
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 250 });

        // we sent some "Cancel" messages
        auto cancelled_bitfield = tr_bitfield{ 300 };
        for (tr_block_index_t i = 0, n = tr_rand_int(250U); i <= n; ++i) {
            auto const block = tr_rand_int(250U);
            cancelled_bitfield.set(block);
            wishlist.on_sent_cancel(block);
        }

        return std::pair{ wishlist.next(n_wanted, PeerHasAllPieces), std::move(cancelled_bitfield) };
    };

    // wishlist only picks blocks with no active requests, which are
    // [250, 300) and some other random blocks.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const [spans, expected] = get_spans(300);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(50U + expected.count(), requested.count());
        EXPECT_EQ(50U, requested.count(250, 300));
        for (tr_block_index_t i = 0; i < 250; ++i) {
            EXPECT_EQ(expected.test(i), requested.test(i));
        }
    }
}

TEST_F(PeerMgrWishlistTest, doesNotRequestBlockAfterBlockCompleted)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peers has all pieces
        mediator.piece_replication_[0] = 2;
        mediator.piece_replication_[1] = 2;
        mediator.piece_replication_[2] = 2;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we sent "Request" messages
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 120 });

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist only picks blocks with no active requests, which are
    // [0, 120).
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(300);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(180U, requested.count());
        EXPECT_EQ(0U, requested.count(0, 120));
        EXPECT_EQ(180U, requested.count(120, 300));
    }
}

TEST_F(PeerMgrWishlistTest, doesNotRequestPieceAfterPieceCompleted)
{
    auto mediator = MockMediator{};

    // setup: three pieces, piece 0 is nearly complete
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 300 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // and we want everything
    for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
        mediator.client_wants_piece_.insert(i);
    }

    // allow the wishlist to build its cache, it should have all 3 pieces
    // at this point
    auto wishlist = Wishlist{ mediator };

    // we just completed piece 0
    wishlist.on_sent_request(mediator.block_span_[0]);
    for (auto [block, end] = mediator.block_span_[0]; block < end; ++block) {
        mediator.client_has_block_.insert(block);
        wishlist.on_got_block(block);
    }
    mediator.client_has_piece_.insert(0);
    wishlist.on_piece_completed(0);

    // receiving a "piece_completed" signal removes the piece from the
    // wishlist's cache, its blocks should not be in the return set.
    auto const spans = wishlist.next(10, PeerHasAllPieces);
    auto requested = tr_bitfield{ 300 };
    for (auto const& [begin, end] : spans) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(10U, requested.count());
    EXPECT_EQ(0U, requested.count(0, 100));
    EXPECT_EQ(10U, requested.count(100, 300));
}

TEST_F(PeerMgrWishlistTest, completedPiecesLeaveTheRestInOrder)
{
    auto mediator = MockMediator{};

    // eight pieces of ten blocks, the later ones rarer, so wanted in the
    // order 7, 6, 5, 4, 3, 2, 1, 0
    static auto constexpr NPieces = tr_piece_index_t{ 8U };
    for (tr_piece_index_t piece = 0U; piece < NPieces; ++piece) {
        mediator.block_span_[piece] = { .begin = piece * 10U, .end = (piece + 1U) * 10U };
        mediator.piece_replication_[piece] = 1U + NPieces - piece;
        mediator.client_wants_piece_.insert(piece);
    }
    auto wishlist = Wishlist{ mediator };

    // the most wanted piece completes as usual, from its requests
    wishlist.on_sent_request(mediator.block_span_[7]);
    for (auto [block, end] = mediator.block_span_[7]; block < end; ++block) {
        mediator.client_has_block_.insert(block);
        wishlist.on_got_block(block);
    }

    // and the least wanted, and one in between, without requests
    for (auto const piece : { 7U, 0U, 4U }) {
        mediator.client_has_piece_.insert(piece);
        wishlist.on_piece_completed(piece);
    }

    // the rest come out most wanted first
    for (auto const piece : { 6U, 5U, 3U, 2U, 1U }) {
        auto const spans = wishlist.next(10U, PeerHasAllPieces);
        ASSERT_EQ(1U, std::size(spans)) << piece;
        EXPECT_EQ(mediator.block_span_[piece].begin, spans[0].begin) << piece;
        EXPECT_EQ(mediator.block_span_[piece].end, spans[0].end) << piece;
        wishlist.on_sent_request(spans[0]);
    }
    EXPECT_TRUE(std::empty(wishlist.next(10U, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, settingPriorityResortsCandidates)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // a file priority changed, the cache should be rebuilt.
        // let's say the file was in piece 1
        mediator.piece_priority_[1] = TR_PRI_HIGH;
        wishlist.on_priority_changed();

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // wishlist should pick the high priority piece's blocks first.
    //
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto const spans = get_spans(10);
        auto requested = tr_bitfield{ 300 };
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(10U, requested.count());
        EXPECT_EQ(0U, requested.count(0, 100));
        EXPECT_EQ(10U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, settingSequentialDownloadResortsCandidates)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: three pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;

        // and we want everything
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // the sequential download setting was changed,
        // the cache should be rebuilt
        mediator.is_sequential_download_ = true;
        wishlist.on_sequential_download_changed();

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // we should get pieces in sequential order when we ask for blocks,
    // except the last piece should follow immediately after the first piece
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 300 };
        auto spans = get_spans(150);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(150U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 200));
        EXPECT_EQ(50U, requested.count(200, 300));
    }

    // Same premise as previous test, but ask for more blocks.
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 300 };
        auto spans = get_spans(250);
        for (auto const& span : spans) {
            requested.set_span(span.begin, span.end);
        }
        EXPECT_EQ(250U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(50U, requested.count(100, 200));
        EXPECT_EQ(100U, requested.count(200, 300));
    }
}

TEST_F(PeerMgrWishlistTest, settingSequentialDownloadStopsPreferringNearlyCompletePieces)
{
    auto mediator = MockMediator{};

    // setup: three pieces, all missing
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 300 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // and we want everything
    for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
        mediator.client_wants_piece_.insert(i);
    }

    // allow the wishlist to build its cache
    auto wishlist = Wishlist{ mediator };

    // we already requested most of piece 1, which puts it
    // first in line as long as the download is not sequential
    wishlist.on_sent_request(tr_block_span_t{ .begin = 100, .end = 190 });

    // the sequential download setting was changed
    mediator.is_sequential_download_ = true;
    wishlist.on_sequential_download_changed();

    // the first piece comes first, then the last piece, then piece 1
    auto requested = tr_bitfield{ 300 };
    for (auto const& [begin, end] : wishlist.next(205, PeerHasAllPieces)) {
        requested.set_span(begin, end);
    }
    EXPECT_EQ(205U, requested.count());
    EXPECT_EQ(100U, requested.count(0, 100));
    EXPECT_EQ(5U, requested.count(100, 200));
    EXPECT_EQ(100U, requested.count(200, 300));
}

TEST_F(PeerMgrWishlistTest, sequentialDownloadFromPieceResortsCandidates)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: four pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };
        mediator.block_span_[3] = { .begin = 300, .end = 400 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // and we want all pieces
        for (tr_piece_index_t i = 0; i < mediator.piece_count(); ++i) {
            mediator.client_wants_piece_.insert(i);
        }

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we enabled sequential download, from piece 2
        mediator.is_sequential_download_ = true;
        wishlist.on_sequential_download_changed();
        mediator.sequential_download_from_piece_ = 2;
        wishlist.on_sequential_download_from_piece_changed();

        // the sequential download setting was changed,
        // the candidate list should be resorted
        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // First and last piece come first in sequential download mode regardless
    // of "sequential download from piece", piece 2 comes next.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;

    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 400 };
        auto const spans = get_spans(300);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(300U, requested.count());
        EXPECT_EQ(100U, requested.count(0, 100));
        EXPECT_EQ(0U, requested.count(100, 200));
        // piece 2 should be downloaded before piece 1
        EXPECT_EQ(100U, requested.count(200, 300));
        EXPECT_EQ(100U, requested.count(300, 400));
    }
}

TEST_F(PeerMgrWishlistTest, setFileWantedUpdatesCandidateListAdd)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: four pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };
        mediator.block_span_[3] = { .begin = 300, .end = 400 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially only want the first 2 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // now we want the file that consists of piece 2 and piece 3 also
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);
        wishlist.on_files_wanted_changed();

        // a candidate should be inserted into the wishlist for
        // piece 2 and piece 3
        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // We should request all 4 pieces here.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 400 };
        auto const spans = get_spans(400);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(400U, requested.count());
        EXPECT_NE(0U, requested.count(0, 100));
        EXPECT_NE(0U, requested.count(100, 200));
        EXPECT_NE(0U, requested.count(200, 300));
        EXPECT_NE(0U, requested.count(300, 400));
    }
}

TEST_F(PeerMgrWishlistTest, doesNotWalkPiecesWhenClientIsDone)
{
    auto mediator = MockMediator{};

    // setup: three pieces
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };
    mediator.block_span_[2] = { .begin = 200, .end = 300 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;
    mediator.piece_replication_[2] = 1;

    // we have the two pieces that we want
    mediator.client_has_piece_.insert(0);
    mediator.client_has_piece_.insert(1);
    mediator.client_wants_piece_.insert(0);
    mediator.client_wants_piece_.insert(1);

    // no piece is looked at to find that there is nothing to request
    auto wishlist = Wishlist{ mediator };
    EXPECT_EQ(0U, mediator.n_piece_queries_);
    EXPECT_TRUE(std::empty(wishlist.next(1000, PeerHasAllPieces)));

    // now we want the missing piece too
    mediator.client_wants_piece_.insert(2);
    wishlist.on_files_wanted_changed();

    // so it should be requested
    auto const spans = wishlist.next(1000, PeerHasAllPieces);
    ASSERT_EQ(1U, std::size(spans));
    EXPECT_EQ(mediator.block_span_[2].begin, spans[0].begin);
    EXPECT_EQ(mediator.block_span_[2].end, spans[0].end);
}

TEST_F(PeerMgrWishlistTest, setFileWantedClearsCandidateListWhenClientIsDone)
{
    auto mediator = MockMediator{};

    // setup: two pieces
    mediator.block_span_[0] = { .begin = 0, .end = 100 };
    mediator.block_span_[1] = { .begin = 100, .end = 200 };

    // peer has all pieces
    mediator.piece_replication_[0] = 1;
    mediator.piece_replication_[1] = 1;

    // we have piece 0 and want both
    mediator.client_has_piece_.insert(0);
    mediator.client_wants_piece_.insert(0);
    mediator.client_wants_piece_.insert(1);

    // allow the wishlist to build its cache
    auto wishlist = Wishlist{ mediator };

    // now we don't want the missing piece anymore
    mediator.client_wants_piece_.erase(1);
    wishlist.on_files_wanted_changed();

    // so there is nothing left to request
    EXPECT_TRUE(std::empty(wishlist.next(1000, PeerHasAllPieces)));
}

TEST_F(PeerMgrWishlistTest, setFileWantedUpdatesCandidateListAddHad)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: four pieces
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };
        mediator.block_span_[3] = { .begin = 300, .end = 400 };

        // we have pieces 2, 3
        mediator.client_has_piece_.insert(2);
        mediator.client_has_piece_.insert(3);

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially wanted the first 2 pieces only
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // now we want piece 2 and piece 3
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);
        wishlist.on_files_wanted_changed();

        // the candidate list should remain unchanged
        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // We should only request pieces 0, 1 here.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 400 };
        auto const spans = get_spans(350);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(200U, requested.count());
        EXPECT_NE(0U, requested.count(0, 100));
        EXPECT_NE(0U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 300));
        EXPECT_EQ(0U, requested.count(300, 400));
    }
}

TEST_F(PeerMgrWishlistTest, setFileWantedUpdatesCandidateListRemove)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: four pieces, all missing
        mediator.block_span_[0] = { .begin = 0, .end = 100 };
        mediator.block_span_[1] = { .begin = 100, .end = 200 };
        mediator.block_span_[2] = { .begin = 200, .end = 300 };
        mediator.block_span_[3] = { .begin = 300, .end = 400 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we no longer want the file that consists of piece 2 and piece 3
        mediator.client_wants_piece_.erase(2);
        mediator.client_wants_piece_.erase(3);
        wishlist.on_files_wanted_changed();

        // the candidate objects for piece 2 and piece 3 should be removed
        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // We should request only the first 2 pieces here.
    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 400 };
        auto const spans = get_spans(400);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(200U, requested.count());
        EXPECT_NE(0U, requested.count(0, 100));
        EXPECT_NE(0U, requested.count(100, 200));
        EXPECT_EQ(0U, requested.count(200, 300));
        EXPECT_EQ(0U, requested.count(300, 400));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrent)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each, all missing
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get 1 span, instead of
        // [0, 34), [33, 67), [66, 134)
        EXPECT_EQ(std::size(spans), 1);

        // Since the spans might overlap if we didn't handle unaligned
        // torrents correctly, we might not get all 134 blocks if there
        // is a bug
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_TRUE(requested.has_all());
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentPartiallyCompletedPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // We have the first and last 10 blocks of piece 1
        for (tr_block_index_t block = 33; block < 43; ++block) {
            mediator.client_has_block_.insert(block);
        }
        for (tr_block_index_t block = 57; block < 67; ++block) {
            mediator.client_has_block_.insert(block);
        }

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get 3 spans
        // [0, 33), [43, 57), [67, 134)
        EXPECT_EQ(std::size(spans), 3);

        // If we didn't handle the overlapping spans correctly, we might mistakenly
        // erase blocks from the unrequested set despite not needing to.
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(114U, requested.count());
        EXPECT_EQ(33U, requested.count(0, 34));
        EXPECT_FALSE(requested.test(33));
        EXPECT_EQ(14U, requested.count(34, 67));
        EXPECT_EQ(14U, requested.count(43, 57));
        EXPECT_EQ(33U, requested.count(67, 100));
        EXPECT_FALSE(requested.test(66));
        EXPECT_EQ(34U, requested.count(100, 134));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentPartiallyCompleted)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // We have pieces 0, 2, 3
        mediator.client_has_piece_.insert(0);
        mediator.client_has_piece_.insert(2);
        mediator.client_has_piece_.insert(3);

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get [33, 67), not any shrunken spans like [34, 67)
        EXPECT_EQ(std::size(spans), 1);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(34U, requested.count());
        EXPECT_EQ(34U, requested.count(33, 67));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentGotBadPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // requested all blocks and "download" piece 1,
        // as well as parts of piece 0 and piece 2 that
        // is next to piece 1
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 134 });
        for (auto block = mediator.block_span_[0].end - 10; block < mediator.block_span_[1].end + 10; ++block) {
            mediator.client_has_block_.insert(block);
            wishlist.on_got_block(block);
        }

        // piece 1 turned out to be corrupt, needs to be re-downloaded
        for (auto [block, end] = mediator.block_span_[1]; block < end; ++block) {
            mediator.client_has_block_.erase(block);
        }
        wishlist.on_got_bad_piece(1);

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get [33, 67), not any shrunken spans like [34, 67)
        EXPECT_EQ(std::size(spans), 1);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(34U, requested.count());
        EXPECT_EQ(34U, requested.count(33, 67));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentGotBadPieceSurroundingCompleted)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // pieces 0, 2 completed normally, piece 3 has pending requests
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 134 });
        for (tr_block_index_t block = 0; block < 120; ++block) {
            mediator.client_has_block_.insert(block);
            wishlist.on_got_block(block);
        }
        mediator.client_has_piece_.insert(0);
        wishlist.on_piece_completed(0);
        mediator.client_has_piece_.insert(2);
        wishlist.on_piece_completed(2);

        // piece 1 turned out to be corrupt, needs to be re-downloaded
        for (auto [block, end] = mediator.block_span_[1]; block < end; ++block) {
            mediator.client_has_block_.erase(block);
        }
        wishlist.on_got_bad_piece(1);

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get [33, 67), not any shrunken spans like [34, 67)
        EXPECT_EQ(std::size(spans), 1);
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(34U, requested.count());
        EXPECT_EQ(34U, requested.count(33, 67));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentGot2ConsectutiveBadPieces)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // pieces 0, 3 completed normally
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 134 });
        for (tr_block_index_t block = 0; block < 134; ++block) {
            mediator.client_has_block_.insert(block);
            wishlist.on_got_block(block);
        }
        mediator.client_has_piece_.insert(0);
        wishlist.on_piece_completed(0);
        mediator.client_has_piece_.insert(3);
        wishlist.on_piece_completed(3);

        // pieces 1, 2 turned out to be corrupt, need to be re-downloaded
        for (auto [block, end] = mediator.block_span_[1]; block < end; ++block) {
            mediator.client_has_block_.erase(block);
        }
        wishlist.on_got_bad_piece(1);
        for (auto [block, end] = mediator.block_span_[2]; block < end; ++block) {
            mediator.client_has_block_.erase(block);
        }
        wishlist.on_got_bad_piece(2);

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(67);

        // We should get 1 span [33, 100),
        // not [33, 67), [66, 100)
        EXPECT_EQ(std::size(spans), 1);

        // Since the spans might overlap if we didn't handle unaligned
        // torrents correctly, we might not get all 67 blocks if there
        // is a bug
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(67U, requested.count());
        EXPECT_EQ(67U, requested.count(33, 100));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentPreviouslyCompletedPieceCorrupted)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // pieces 0, 2, 3 completed normally
        wishlist.on_sent_request(tr_block_span_t{ .begin = 0, .end = 134 });
        for (tr_block_index_t block = 0; block < 134; ++block) {
            mediator.client_has_block_.insert(block);
            wishlist.on_got_block(block);
        }
        mediator.client_has_piece_.insert(0);
        wishlist.on_piece_completed(0);
        mediator.client_has_piece_.insert(3);
        wishlist.on_piece_completed(3);
        mediator.client_has_piece_.insert(2);
        wishlist.on_piece_completed(2);

        // piece 1 turned out to be corrupt, needs to be re-downloaded
        for (auto [block, end] = mediator.block_span_[1]; block < end; ++block) {
            mediator.client_has_block_.erase(block);
        }
        wishlist.on_got_bad_piece(1);

        // receive the boundary block 66
        mediator.client_has_block_.insert(66);
        wishlist.on_got_block(66);

        // piece 2 fails the re-check and needs to be re-downloaded
        for (auto [block, end] = mediator.block_span_[2]; block < end; ++block) {
            mediator.client_has_block_.erase(block);
        }
        mediator.client_has_piece_.erase(2);
        wishlist.on_got_bad_piece(2);

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(67);

        // We should get 1 span [33, 100),
        // not [33, 67), [66, 100), or any one of them
        EXPECT_EQ(std::size(spans), 1);

        // Since the spans might overlap if we didn't handle unaligned
        // torrents correctly, we might not get all 67 blocks if there
        // is a bug
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(67U, requested.count());
        EXPECT_EQ(67U, requested.count(33, 100));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentPartiallyWanted)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each, all missing
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we want pieces 0, 2
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(2);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get [0, 34), [66, 100)
        EXPECT_EQ(std::size(spans), 2);

        // If we don't handle overlapping spans correctly, we might get
        // incorrectly shrunken spans and the download will never complete
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(68, requested.count());
        EXPECT_EQ(34, requested.count(0, 34));
        EXPECT_EQ(34, requested.count(66, 100));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentDeselectedPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each, all missing
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially wanted all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we don't want piece 1 anymore
        tr_file_index_t constexpr Deselected = 1;
        mediator.client_wants_piece_.erase(Deselected);
        wishlist.on_files_wanted_changed();

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get [0, 34), [66, 134)
        EXPECT_EQ(std::size(spans), 2);

        // If we don't handle overlapping spans correctly, we might get
        // incorrectly shrunken spans and the download will never complete
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(102, requested.count());
        EXPECT_EQ(34, requested.count(0, 34));
        EXPECT_EQ(68, requested.count(66, 134));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentDeselected2ConsecutivePieces)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each, all missing
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially wanted all 4 pieces
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(1);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we don't want pieces 1, 2 anymore
        auto constexpr Deselected = std::to_array<tr_file_index_t>({ 1, 2 });
        for (auto const idx : Deselected) {
            mediator.client_wants_piece_.erase(idx);
        }
        wishlist.on_files_wanted_changed();

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get [0, 34), [100, 134)
        EXPECT_EQ(std::size(spans), 2);

        // If we don't handle overlapping spans correctly, we might get
        // incorrectly shrunken spans and the download will never complete
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_EQ(68, requested.count());
        EXPECT_EQ(34, requested.count(0, 34));
        EXPECT_EQ(34, requested.count(100, 134));
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentSelectedPiece)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each, all missing
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially wanted all pieces except piece 1
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(2);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we want piece 1 now
        tr_file_index_t constexpr Selected = 1;
        mediator.client_wants_piece_.insert(Selected);
        wishlist.on_files_wanted_changed();

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get 1 span
        EXPECT_EQ(std::size(spans), 1);

        // If we don't handle overlapping spans correctly, we might get
        // incorrectly shrunken spans and the download will never complete
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_TRUE(requested.has_all());
    }
}

TEST_F(PeerMgrWishlistTest, unalignedTorrentSelected2ConsecutivePieces)
{
    auto const get_spans = [](size_t n_wanted) {
        auto mediator = MockMediator{};

        // setup: 4 pieces, (100 / 3 * 16) KiB each, all missing
        // N.B. only the boundary of piece 2 and 3 is aligned
        mediator.block_span_[0] = { .begin = 0, .end = 34 };
        mediator.block_span_[1] = { .begin = 33, .end = 67 };
        mediator.block_span_[2] = { .begin = 66, .end = 100 };
        mediator.block_span_[3] = { .begin = 100, .end = 134 };

        // peer has all pieces
        mediator.piece_replication_[0] = 1;
        mediator.piece_replication_[1] = 1;
        mediator.piece_replication_[2] = 1;
        mediator.piece_replication_[3] = 1;

        // we initially wanted pieces 0, 3
        mediator.client_wants_piece_.insert(0);
        mediator.client_wants_piece_.insert(3);

        // allow the wishlist to build its cache
        auto wishlist = Wishlist{ mediator };

        // we don't want pieces 1, 2 anymore
        auto constexpr Selected = std::to_array<tr_file_index_t>({ 1, 2 });
        for (auto const idx : Selected) {
            mediator.client_wants_piece_.insert(idx);
        }
        wishlist.on_files_wanted_changed();

        return wishlist.next(n_wanted, PeerHasAllPieces);
    };

    // NB: when all other things are equal in the wishlist, pieces are
    // picked at random so this test -could- pass even if there's a bug.
    // So test several times to shake out any randomness
    static auto constexpr NumRuns = 1000;
    for (int run = 0; run < NumRuns; ++run) {
        auto requested = tr_bitfield{ 134 };
        auto const spans = get_spans(134);

        // We should get 1 span
        EXPECT_EQ(std::size(spans), 1);

        // If we don't handle overlapping spans correctly, we might get
        // incorrectly shrunken spans and the download will never complete
        for (auto const& [begin, end] : spans) {
            requested.set_span(begin, end);
        }
        EXPECT_TRUE(requested.has_all());
    }
}
