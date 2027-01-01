// This file Copyright (C) 2021-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstdint>
#include <limits>

#include <libtransmission/bitfield.h>
#include <libtransmission/block-info.h>
#include <libtransmission/constants.h>
#include <libtransmission/types.h>

#include "test-fixtures.h"

using BlockInfoTest = ::tr::test::TransmissionTest;

TEST_F(BlockInfoTest, fieldsAreSet)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024 } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 4U };
    static auto constexpr TotalSize = PieceSize * PieceCount;

    auto info = tr_block_info{ TotalSize, PieceSize };

    EXPECT_EQ(ExpectedBlockSize, info.block_size(info.block_count() - 1));
    EXPECT_EQ(PieceCount, info.piece_count());
    EXPECT_EQ(PieceSize, info.piece_size(info.piece_count() - 1));
    EXPECT_EQ(PieceSize, info.piece_size());
    EXPECT_EQ(TotalSize, info.total_size());

    info = tr_block_info{ 0U, 0U };
    EXPECT_EQ(0U, info.block_size(info.block_count() - 1));
    EXPECT_EQ(0U, info.piece_count());
    EXPECT_EQ(0U, info.piece_size(info.piece_count() - 1));
    EXPECT_EQ(0U, info.piece_size());
    EXPECT_EQ(0U, info.total_size());
}

TEST_F(BlockInfoTest, smallV1PiecesUseOneBlockPerPiece)
{
    for (auto const piece_size : { 8192U, 10000U, 1U }) {
        SCOPED_TRACE(piece_size);
        auto const final_piece_size = std::max(1U, piece_size / 2U);
        auto const total_size = (uint64_t{ piece_size } * 4U) + final_piece_size;
        auto const info = tr_block_info{ total_size, piece_size };

        EXPECT_EQ(piece_size, info.block_size());
        EXPECT_EQ(5U, info.piece_count());
        EXPECT_EQ(5U, info.block_count());
        EXPECT_EQ(final_piece_size, info.piece_size(4U));
        EXPECT_EQ(final_piece_size, info.block_size(4U));
        EXPECT_EQ(total_size, info.total_size());

        for (auto piece = tr_piece_index_t{}; piece < info.piece_count(); ++piece) {
            auto const block = static_cast<tr_block_index_t>(piece);
            auto const span = info.block_span_for_piece(piece);
            EXPECT_EQ(block, span.begin);
            EXPECT_EQ(block + 1U, span.end);

            auto const begin = info.block_loc(block);
            EXPECT_EQ(uint64_t{ piece } * piece_size, begin.byte);
            EXPECT_EQ(piece, begin.piece);
            EXPECT_EQ(block, begin.block);
            EXPECT_EQ(0U, begin.piece_offset);
            EXPECT_EQ(0U, begin.block_offset);

            auto const last = info.block_last_loc(block);
            EXPECT_EQ(begin.byte + info.piece_size(piece) - 1U, last.byte);
            EXPECT_EQ(piece, last.piece);
            EXPECT_EQ(block, last.block);
        }
    }
}

TEST_F(BlockInfoTest, handlesOddSize)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    EXPECT_EQ(1U, info.block_size(info.block_count() - 1));
    EXPECT_EQ(1U, info.piece_size(info.piece_count() - 1));
    EXPECT_EQ(PieceCount, info.piece_count());
    EXPECT_EQ(PieceSize, info.piece_size());
    EXPECT_EQ(TotalSize, info.total_size());
}

TEST_F(BlockInfoTest, pieceSize)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    EXPECT_EQ(PieceSize, info.piece_size(info.piece_count() - 2));
    EXPECT_EQ(1U, info.piece_size(info.piece_count() - 1));
}

TEST_F(BlockInfoTest, blockSize)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1)) + 1;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    EXPECT_EQ(ExpectedBlockSize, info.block_size(info.block_count() - 2));
    EXPECT_EQ(1U, info.block_size(info.block_count() - 1));
}

TEST_F(BlockInfoTest, blockSpanForPiece)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto info = tr_block_info{ TotalSize, PieceSize };

    EXPECT_EQ(0U, info.block_span_for_piece(0).begin);
    EXPECT_EQ(4U, info.block_span_for_piece(0).end);
    EXPECT_EQ(12U, info.block_span_for_piece(3).begin);
    EXPECT_EQ(16U, info.block_span_for_piece(3).end);
    EXPECT_EQ(16U, info.block_span_for_piece(4).begin);
    EXPECT_EQ(17U, info.block_span_for_piece(4).end);

    // test that uninitialized block_info returns an invalid span
    info = tr_block_info{};
    EXPECT_EQ(0U, info.block_span_for_piece(0).begin);
    EXPECT_EQ(0U, info.block_span_for_piece(0).end);
}

TEST_F(BlockInfoTest, blockLoc)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    // begin
    auto loc = info.block_loc(0);
    EXPECT_EQ(tr_block_info::Location{}, loc);

    // third block is halfway through the first piece
    loc = info.block_loc(2);
    EXPECT_EQ(ExpectedBlockSize * 2U, loc.byte);
    EXPECT_EQ(2U, loc.block);
    EXPECT_EQ(0U, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(ExpectedBlockSize * 2U, loc.piece_offset);

    // second piece aligns with fifth block
    loc = info.block_loc(4);
    EXPECT_EQ(PieceSize, loc.byte);
    EXPECT_EQ(4U, loc.block);
    EXPECT_EQ(0U, loc.block_offset);
    EXPECT_EQ(1U, loc.piece);
    EXPECT_EQ(0U, loc.piece_offset);
}

TEST_F(BlockInfoTest, blockLastLoc)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    // begin
    auto loc = info.block_last_loc(0);
    EXPECT_EQ(ExpectedBlockSize - 1U, loc.byte);
    EXPECT_EQ(0U, loc.block);
    EXPECT_EQ(ExpectedBlockSize - 1U, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(ExpectedBlockSize - 1U, loc.piece_offset);

    // third block is halfway through the first piece
    loc = info.block_last_loc(2);
    EXPECT_EQ((ExpectedBlockSize * 3U) - 1U, loc.byte);
    EXPECT_EQ(2U, loc.block);
    EXPECT_EQ(ExpectedBlockSize - 1U, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ((ExpectedBlockSize * 3U) - 1U, loc.piece_offset);

    // second piece aligns with fifth block
    loc = info.block_last_loc(4);
    EXPECT_EQ(PieceSize + ExpectedBlockSize - 1U, loc.byte);
    EXPECT_EQ(4U, loc.block);
    EXPECT_EQ(ExpectedBlockSize - 1U, loc.block_offset);
    EXPECT_EQ(1U, loc.piece);
    EXPECT_EQ(ExpectedBlockSize - 1U, loc.piece_offset);
}

TEST_F(BlockInfoTest, pieceLoc)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    // begin
    auto loc = info.piece_loc(0);
    EXPECT_EQ(tr_block_info::Location{}, loc);

    for (uint64_t i = 0; i < PieceCount; ++i) {
        loc = info.piece_loc(i);
        EXPECT_EQ(info.block_loc(i * ExpectedBlocksPerPiece), loc);
        EXPECT_EQ(PieceSize * i, loc.byte);
        EXPECT_EQ(ExpectedBlocksPerPiece * i, loc.block);
        EXPECT_EQ(0U, loc.block_offset);
        EXPECT_EQ(i, loc.piece);
        EXPECT_EQ(0U, loc.piece_offset);
    }

    loc = info.piece_loc(0, PieceSize - 1);
    EXPECT_EQ(PieceSize - 1, loc.byte);
    EXPECT_EQ(ExpectedBlocksPerPiece - 1, loc.block);
    EXPECT_EQ(ExpectedBlockSize - 1, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(PieceSize - 1, loc.piece_offset);

    loc = info.piece_loc(0, PieceSize);
    EXPECT_EQ(PieceSize, loc.byte);
    EXPECT_EQ(ExpectedBlocksPerPiece, loc.block);
    EXPECT_EQ(0U, loc.block_offset);
    EXPECT_EQ(1U, loc.piece);
    EXPECT_EQ(0U, loc.piece_offset);

    loc = info.piece_loc(0, PieceSize + 1);
    EXPECT_EQ(PieceSize + 1, loc.byte);
    EXPECT_EQ(ExpectedBlocksPerPiece, loc.block);
    EXPECT_EQ(1U, loc.block_offset);
    EXPECT_EQ(1U, loc.piece);
    EXPECT_EQ(1U, loc.piece_offset);
}

TEST_F(BlockInfoTest, byteLoc)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    auto loc = info.byte_loc(0);
    EXPECT_EQ(tr_block_info::Location{}, loc);

    loc = info.byte_loc(1);
    EXPECT_EQ(1U, loc.byte);
    EXPECT_EQ(0U, loc.block);
    EXPECT_EQ(1U, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(1U, loc.piece_offset);

    auto n = ExpectedBlockSize - 1;
    loc = info.byte_loc(n);
    EXPECT_EQ(n, loc.byte);
    EXPECT_EQ(0U, loc.block);
    EXPECT_EQ(n, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(n, loc.piece_offset);

    n = ExpectedBlockSize;
    loc = info.byte_loc(n);
    EXPECT_EQ(n, loc.byte);
    EXPECT_EQ(1U, loc.block);
    EXPECT_EQ(0U, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(n, loc.piece_offset);

    n = ExpectedBlockSize + 1;
    loc = info.byte_loc(n);
    EXPECT_EQ(n, loc.byte);
    EXPECT_EQ(1U, loc.block);
    EXPECT_EQ(1U, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(n, loc.piece_offset);

    n = PieceSize - 1;
    loc = info.byte_loc(n);
    EXPECT_EQ(n, loc.byte);
    EXPECT_EQ(ExpectedBlocksPerPiece - 1, loc.block);
    EXPECT_EQ(ExpectedBlockSize - 1, loc.block_offset);
    EXPECT_EQ(0U, loc.piece);
    EXPECT_EQ(n, loc.piece_offset);

    n = PieceSize;
    loc = info.byte_loc(n);
    EXPECT_EQ(n, loc.byte);
    EXPECT_EQ(ExpectedBlocksPerPiece, loc.block);
    EXPECT_EQ(0U, loc.block_offset);
    EXPECT_EQ(1U, loc.piece);
    EXPECT_EQ(0U, loc.piece_offset);
}

TEST_F(BlockInfoTest, byteSpans)
{
    static auto constexpr ExpectedBlockSize = uint64_t{ 1024U } * 16U;
    static auto constexpr ExpectedBlocksPerPiece = uint64_t{ 4U };
    static auto constexpr PieceSize = ExpectedBlockSize * ExpectedBlocksPerPiece;
    static auto constexpr PieceCount = uint64_t{ 5U };
    static auto constexpr TotalSize = (PieceSize * (PieceCount - 1U)) + 1U;

    auto const info = tr_block_info{ TotalSize, PieceSize };

    auto span = info.byte_span_for_block(0);
    EXPECT_EQ(0U, span.begin);
    EXPECT_EQ(ExpectedBlockSize, span.end);

    span = info.byte_span_for_block(info.block_count() - 1U);
    EXPECT_EQ(TotalSize - 1U, span.begin);
    EXPECT_EQ(TotalSize, span.end);

    span = info.byte_span_for_req(0, ExpectedBlockSize, ExpectedBlockSize / 2U);
    EXPECT_EQ(ExpectedBlockSize, span.begin);
    EXPECT_EQ(ExpectedBlockSize + (ExpectedBlockSize / 2U), span.end);

    span = info.byte_span_for_req(1, PieceSize - 1U, 1U);
    EXPECT_EQ((PieceSize * 2U) - 1U, span.begin);
    EXPECT_EQ(PieceSize * 2U, span.end);
}

TEST_F(BlockInfoTest, sizeOfPieces)
{
    static auto constexpr PieceSize = uint64_t{ 1024 } * 64U;
    static auto constexpr LastPieceSize = uint64_t{ 1000U };
    static auto constexpr TotalSize = (PieceSize * 3U) + LastPieceSize;

    auto const info = tr_block_info{ TotalSize, PieceSize };
    ASSERT_EQ(4U, info.piece_count());

    auto pieces = tr_bitfield{ info.piece_count() };
    EXPECT_EQ(0U, info.size_of_pieces(pieces));

    pieces.set(0U);
    EXPECT_EQ(PieceSize, info.size_of_pieces(pieces));

    pieces.set(3U);
    EXPECT_EQ(PieceSize + LastPieceSize, info.size_of_pieces(pieces));

    pieces.set_has_all();
    EXPECT_EQ(TotalSize, info.size_of_pieces(pieces));

    // a peer's bitfield can be sized before the torrent's piece count is known
    auto const no_metadata = tr_block_info{ 0U, 0U };
    EXPECT_EQ(0U, no_metadata.size_of_pieces(tr_bitfield{ 0U }));
    auto peer_pieces = tr_bitfield{ 8U };
    peer_pieces.set(0U);
    EXPECT_EQ(0U, no_metadata.size_of_pieces(peer_pieces));
}

TEST_F(BlockInfoTest, maxTotalSize)
{
    auto constexpr MaxIndex = std::numeric_limits<tr_block_index_t>::max();

    // pieces bigger than a block: the block count is the limit
    auto constexpr PieceSize = uint32_t{ 1U } << 31; // 2 GiB
    auto constexpr MaxTotalSize = tr_block_info::max_total_size(PieceSize);
    auto const info = tr_block_info{ MaxTotalSize, PieceSize };
    EXPECT_EQ(MaxTotalSize, info.total_size());
    EXPECT_EQ(MaxIndex, info.block_count());
    EXPECT_EQ(32768U, info.piece_count());
    EXPECT_EQ(TrBlockSize, info.block_size(MaxIndex - 1U));
    EXPECT_EQ(PieceSize - TrBlockSize, info.piece_size(info.piece_count() - 1U));
    EXPECT_EQ(MaxIndex, info.block_span_for_piece(info.piece_count() - 1U).end);

    // pieces smaller than a block: the piece count is the limit
    auto constexpr SmallPieceSize = uint32_t{ 1000U };
    auto const small_info = tr_block_info{ tr_block_info::max_total_size(SmallPieceSize), SmallPieceSize };
    EXPECT_EQ(MaxIndex, small_info.piece_count());
    EXPECT_EQ(SmallPieceSize, small_info.piece_size(MaxIndex - 1U));
}
