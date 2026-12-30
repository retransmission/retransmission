// This file Copyright (C) 2021-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <initializer_list>
#include <limits>
#include <numeric>
#include <vector>

#include <libtransmission/bitfield.h>
#include <libtransmission/block-info.h>
#include <libtransmission/constants.h>
#include <libtransmission/file-piece-map.h>
#include <libtransmission/types.h>

#include "test-fixtures.h"

namespace
{
class FilePieceMapTest : public ::tr::test::TransmissionTest
{
protected:
    static constexpr size_t PieceSize{ TrBlockSize };
    static constexpr size_t TotalSize{ 10 * PieceSize };
    tr_block_info const block_info_{ TotalSize, PieceSize };
    tr_block_info const magnet_block_info_{ 0, 0 };

    static constexpr std::array<uint64_t, 17> FileSizes{
        5U * PieceSize, // [offset 0] begins and ends on a piece boundary
        0U, // [offset 5 P] zero-sized files
        0U,
        0U,
        0U,
        PieceSize / 2U, // [offset 5 P] begins on a piece boundary
        PieceSize, // [offset 5.5 P] neither begins nor ends on a piece boundary, spans >1 piece
        10U, // [offset 6.5 P] small files all contained in a single piece
        9U,
        8U,
        7U,
        6U,
        ((3U * PieceSize) + (PieceSize / 2U) - 10U - 9U - 8U - 7U - 6U), // [offset 5.75P +10+9+8+7+6] ends end-of-torrent
        0U, // [offset 10P+1] zero-sized files at the end-of-torrent
        0U,
        0U,
        0U,
        // sum is 10P == TotalSize
    };

    void SetUp() override
    {
        static_assert(
            FileSizes[0] + FileSizes[1] + FileSizes[2] + FileSizes[3] + FileSizes[4] + FileSizes[5] + FileSizes[6] +
                FileSizes[7] + FileSizes[8] + FileSizes[9] + FileSizes[10] + FileSizes[11] + FileSizes[12] + FileSizes[13] +
                FileSizes[14] + FileSizes[15] + FileSizes[16] ==
            TotalSize);

        EXPECT_EQ(10U, block_info_.piece_count());
        EXPECT_EQ(PieceSize, block_info_.piece_size());
        EXPECT_EQ(TotalSize, block_info_.total_size());
        EXPECT_EQ(TotalSize, std::accumulate(std::begin(FileSizes), std::end(FileSizes), uint64_t{ 0 }));
    }
};
} // namespace

TEST_F(FilePieceMapTest, fileOffset)
{
    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };

    // first byte of the first file
    auto file_offset = fpm.file_offset(0U);
    EXPECT_EQ(0U, file_offset.index);
    EXPECT_EQ(0U, file_offset.offset);

    // final byte of the first file
    file_offset = fpm.file_offset(FileSizes[0] - 1);
    EXPECT_EQ(0U, file_offset.index);
    EXPECT_EQ(FileSizes[0] - 1, file_offset.offset);

    // first byte of the second file
    // NB: this is an edge case, second file is 0 bytes.
    // The second nonzero file is file #5
    file_offset = fpm.file_offset(FileSizes[0]);
    EXPECT_EQ(5U, file_offset.index);
    EXPECT_EQ(0U, file_offset.offset);

    // the last byte of in the torrent.
    // NB: reverse of previous edge case, since
    // the final 4 files in the torrent are all 0 bytes
    file_offset = fpm.file_offset(TotalSize - 1);
    EXPECT_EQ(12U, file_offset.index);
    EXPECT_EQ(FileSizes[12] - 1, file_offset.offset);

    // leading zero-sized files before the first nonzero file
    auto constexpr LeadingEmptyFileSizes = std::to_array<uint64_t>({ 0U, 0U, 0U, PieceSize, 0U, PieceSize });
    auto const leading_empty_fpm = tr_file_piece_map{ tr_block_info{ 2U * PieceSize, PieceSize }, LeadingEmptyFileSizes };
    file_offset = leading_empty_fpm.file_offset(0U);
    EXPECT_EQ(3U, file_offset.index);
    EXPECT_EQ(0U, file_offset.offset);
    file_offset = leading_empty_fpm.file_offset(PieceSize - 1U);
    EXPECT_EQ(3U, file_offset.index);
    EXPECT_EQ(PieceSize - 1U, file_offset.offset);
    file_offset = leading_empty_fpm.file_offset(PieceSize);
    EXPECT_EQ(5U, file_offset.index);
    EXPECT_EQ(0U, file_offset.offset);
}

TEST_F(FilePieceMapTest, fileSpanForPiece)
{
    auto constexpr MaxPiece = std::numeric_limits<tr_piece_index_t>::max();

    // Empty magnet map returns an empty [0, 0) span for any piece.
    auto const empty_fpm = tr_file_piece_map{ magnet_block_info_, {} };
    for (auto const piece : { tr_piece_index_t{ 0U }, tr_piece_index_t{ 1U }, MaxPiece }) {
        auto const span = empty_fpm.file_span_for_piece(piece);
        EXPECT_EQ(0U, span.begin);
        EXPECT_EQ(0U, span.end);
    }

    // Fixture map: single-file interior & boundary pieces, consecutive 0-byte files,
    // multi-file shared pieces, trailing 0-byte files, and out-of-range pieces.
    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };
    auto const n_files = fpm.file_count();
    auto constexpr ExpectedFileSpans = std::to_array<tr_file_piece_map::file_span_t>({
        { .begin = 0U, .end = 1U }, // piece 0: single-file boundary start
        { .begin = 0U, .end = 1U }, // piece 1: single-file interior
        { .begin = 0U, .end = 1U }, // piece 2
        { .begin = 0U, .end = 1U }, // piece 3
        { .begin = 0U, .end = 1U }, // piece 4: single-file boundary end
        { .begin = 1U, .end = 7U }, // piece 5: 4 zero-byte files + files 5..6
        { .begin = 6U, .end = 13U }, // piece 6: file 6 + 5 small files + file 12
        { .begin = 12U, .end = 13U }, // piece 7: single-file interior
        { .begin = 12U, .end = 13U }, // piece 8: single-file interior
        { .begin = 12U, .end = 17U }, // piece 9: file 12 + 4 trailing zero-byte files
    });
    for (tr_piece_index_t piece = 0U; piece < std::size(ExpectedFileSpans); ++piece) {
        auto const span = fpm.file_span_for_piece(piece);
        EXPECT_EQ(ExpectedFileSpans[piece].begin, span.begin) << "piece=" << piece;
        EXPECT_EQ(ExpectedFileSpans[piece].end, span.end) << "piece=" << piece;
    }
    for (auto const piece : { block_info_.piece_count(), MaxPiece }) {
        auto const span = fpm.file_span_for_piece(piece);
        EXPECT_EQ(n_files, span.begin);
        EXPECT_EQ(n_files, span.end);
    }

    // Many-file-per-piece spans covering single-file, two-file, and multi-step galloping widths,
    // both mid-array (piece 1) and reaching the end of `file_pieces_` (piece 2).
    auto constexpr Widths = std::to_array<size_t>({ 1U, 2U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 32U, 33U, 64U, 65U, 100U });
    auto const three_piece_info = tr_block_info{ 3U * PieceSize, PieceSize };
    for (auto const width : Widths) {
        auto file_sizes = std::vector<uint64_t>{ PieceSize };
        for (size_t piece = 1U; piece < 3U; ++piece) {
            file_sizes.insert(std::end(file_sizes), width - 1U, 1U);
            file_sizes.push_back(PieceSize - (width - 1U));
        }

        auto const wide_fpm = tr_file_piece_map{ three_piece_info, file_sizes };
        auto const span0 = wide_fpm.file_span_for_piece(0U);
        EXPECT_EQ(0U, span0.begin) << "width=" << width;
        EXPECT_EQ(1U, span0.end) << "width=" << width;

        auto const span1 = wide_fpm.file_span_for_piece(1U);
        EXPECT_EQ(1U, span1.begin) << "width=" << width;
        EXPECT_EQ(1U + width, span1.end) << "width=" << width;

        auto const span2 = wide_fpm.file_span_for_piece(2U);
        EXPECT_EQ(1U + width, span2.begin) << "width=" << width;
        EXPECT_EQ(1U + (2U * width), span2.end) << "width=" << width;

        auto const span_oob = wide_fpm.file_span_for_piece(3U);
        EXPECT_EQ(1U + (2U * width), span_oob.begin) << "width=" << width;
        EXPECT_EQ(1U + (2U * width), span_oob.end) << "width=" << width;
    }
}

TEST_F(FilePieceMapTest, pieceSpan)
{
    // Note to reviewers: it's easy to see a nonexistent fencepost error here.
    // Remember everything is zero-indexed, so the 9 valid pieces are [0..10).
    // Piece #10 is the 'end' iterator position.
    auto constexpr ExpectedPieceSpans = std::to_array<tr_file_piece_map::piece_span_t>({
        { .begin = 0U, .end = 5U },
        { .begin = 5U, .end = 6U },
        { .begin = 5U, .end = 6U },
        { .begin = 5U, .end = 6U },
        { .begin = 5U, .end = 6U },
        { .begin = 5U, .end = 6U },
        { .begin = 5U, .end = 7U },
        { .begin = 6U, .end = 7U },
        { .begin = 6U, .end = 7U },
        { .begin = 6U, .end = 7U },
        { .begin = 6U, .end = 7U },
        { .begin = 6U, .end = 7U },
        { .begin = 6U, .end = 10U },
        { .begin = 9U, .end = 10U },
        { .begin = 9U, .end = 10U },
        { .begin = 9U, .end = 10U },
        { .begin = 9U, .end = 10U },
    });
    EXPECT_EQ(std::size(FileSizes), std::size(ExpectedPieceSpans));

    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };
    auto const n_files = fpm.file_count();
    EXPECT_EQ(std::size(FileSizes), n_files);
    uint64_t offset = 0U;
    for (tr_file_index_t file = 0U; file < n_files; ++file) {
        EXPECT_EQ(ExpectedPieceSpans[file].begin, fpm.piece_span_for_file(file).begin);
        EXPECT_EQ(ExpectedPieceSpans[file].end, fpm.piece_span_for_file(file).end);
        offset += FileSizes[file];
    }
    EXPECT_EQ(TotalSize, offset);
    EXPECT_EQ(block_info_.piece_count(), fpm.piece_span_for_file(std::size(FileSizes) - 1U).end);
}

TEST_F(FilePieceMapTest, byteSpan)
{
    auto const cases = std::to_array<std::vector<uint64_t>>({
        { 7U }, // single file
        { 3U, PieceSize, 5U }, // multiple files, none empty
        { 0U, 0U, 3U, 0U, 0U, 5U, 0U, 0U }, // 0-byte files at the start, middle, and end
    });

    for (auto const& file_sizes : cases) {
        auto const total_size = std::accumulate(std::begin(file_sizes), std::end(file_sizes), uint64_t{ 0 });
        auto const fpm = tr_file_piece_map{ tr_block_info{ total_size, PieceSize }, file_sizes };
        ASSERT_EQ(std::size(file_sizes), fpm.file_count());

        uint64_t offset = 0U;
        for (tr_file_index_t file = 0U; file < fpm.file_count(); ++file) {
            auto const span = fpm.byte_span_for_file(file);
            EXPECT_EQ(offset, span.begin) << "file=" << file;
            offset += file_sizes[file];
            EXPECT_EQ(offset, span.end) << "file=" << file;

            // the first and last bytes of a nonempty file map back to it
            if (span.size() != 0U) {
                EXPECT_EQ(file, fpm.file_offset(span.begin).index);
                EXPECT_EQ(0U, fpm.file_offset(span.begin).offset);
                EXPECT_EQ(file, fpm.file_offset(span.end - 1U).index);
                EXPECT_EQ(span.size() - 1U, fpm.file_offset(span.end - 1U).offset);
            }
        }
    }
}

TEST_F(FilePieceMapTest, priorities)
{
    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };
    auto file_priorities = tr_file_priorities(&fpm);
    tr_file_index_t const n_files = std::size(FileSizes);

    // make a helper to compare file & piece priorities
    auto expected_file_priorities = std::vector<tr_priority_t>(n_files, TR_PRI_NORMAL);
    auto expected_piece_priorities = std::vector<tr_priority_t>(block_info_.piece_count(), TR_PRI_NORMAL);
    auto const compare_to_expected = [&, this] {
        for (tr_file_index_t i = 0U; i < n_files; ++i) {
            auto const expected = expected_file_priorities[i];
            auto const actual = file_priorities.file_priority(i);
            EXPECT_EQ(expected, actual) << "idx[" << i << "] expected [" << expected << "] actual [" << actual << ']';
        }
        for (tr_piece_index_t i = 0U; i < block_info_.piece_count(); ++i) {
            auto const expected = expected_piece_priorities[i];
            auto const actual = file_priorities.piece_priority(i);
            EXPECT_EQ(expected, actual) << "idx[" << i << "] expected [" << expected << "] actual [" << actual << ']';
        }
    };

    auto const mark_file_endpoints_as_high_priority = [&] {
        for (tr_file_index_t file = 0U; file < n_files; ++file) {
            auto const [begin_piece, end_piece] = fpm.piece_span_for_file(file);
            expected_piece_priorities[begin_piece] = TR_PRI_HIGH;
            if (end_piece > begin_piece) {
                expected_piece_priorities[end_piece - 1U] = TR_PRI_HIGH;
            }
        }
    };

    // check default priority is normal
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // set the first file as high priority.
    // since this begins and ends on a piece boundary,
    // this shouldn't affect any other files' pieces
    auto pri = TR_PRI_HIGH;
    EXPECT_TRUE(file_priorities.set(0U, pri));
    expected_file_priorities[0] = pri;
    for (size_t i = 0U; i < 5U; ++i) {
        expected_piece_priorities[i] = pri;
    }
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // This file shares a piece with another file.
    // If _either_ is set to high, the piece's priority should be high.
    // file #5: byte [5P, 5.5P) piece [5, 6)
    // file #6: byte [5.5P, 6.5P) piece [5, 7)
    //
    // first test setting file #5...
    pri = TR_PRI_HIGH;
    EXPECT_TRUE(file_priorities.set(5U, pri));
    expected_file_priorities[5] = pri;
    expected_piece_priorities[5] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();
    // ...and that shared piece should still be the same when both are high...
    EXPECT_TRUE(file_priorities.set(6U, pri));
    expected_file_priorities[6] = pri;
    expected_piece_priorities[5] = pri;
    expected_piece_priorities[6] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();
    // ...and that shared piece should still be the same when only 6 is high...
    pri = TR_PRI_NORMAL;
    EXPECT_TRUE(file_priorities.set(5U, pri));
    expected_file_priorities[5] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // setup for the next test: set all files to low priority
    pri = TR_PRI_LOW;
    for (tr_file_index_t i = 0U; i < n_files; ++i) {
        EXPECT_TRUE(file_priorities.set(i, pri));
    }
    std::ranges::fill(expected_file_priorities, pri);
    std::ranges::fill(expected_piece_priorities, pri);
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // Raise the priority of a small 1-piece file.
    // Since it's the highest priority in the piece, piecePriority() should return its value.
    // file #8: byte [6.5P+10, 6.5P+19) piece [6, 7)
    pri = TR_PRI_NORMAL;
    EXPECT_TRUE(file_priorities.set(8U, pri));
    expected_file_priorities[8] = pri;
    expected_piece_priorities[6] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();
    // Raise the priority of another small 1-piece file in the same piece.
    // Since _it_ now has the highest priority in the piece, piecePriority should return _its_ value.
    // file #9: byte [6.5P+19, 6.5P+27) piece [6, 7)
    pri = TR_PRI_HIGH;
    EXPECT_TRUE(file_priorities.set(9U, pri));
    expected_file_priorities[9] = pri;
    expected_piece_priorities[6] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // Prep for the next test: set all files to normal priority
    pri = TR_PRI_NORMAL;
    for (tr_file_index_t i = 0U; i < n_files; ++i) {
        EXPECT_EQ(expected_file_priorities[i] != pri, file_priorities.set(i, pri));
    }
    std::ranges::fill(expected_file_priorities, pri);
    std::ranges::fill(expected_piece_priorities, pri);
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // *Sigh* OK what happens to piece priorities if you set the priority
    // of a zero-byte file. Arguably nothing should happen since you can't
    // download an empty file. But that would complicate the code for a
    // pretty stupid use case, and treating 0-sized files the same as any
    // other does no real harm. Let's KISS.
    //
    // Check that even zero-sized files can change a piece's priority
    // file #1: byte [5P, 5P) piece [5, 6)
    pri = TR_PRI_HIGH;
    EXPECT_TRUE(file_priorities.set(1U, pri));
    expected_file_priorities[1] = pri;
    expected_piece_priorities[5] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();
    // Check that zero-sized files at the end of a torrent change the last piece's priority.
    // file #16 byte [10P, 10P) piece [9, 10)
    EXPECT_TRUE(file_priorities.set(16U, pri));
    expected_file_priorities[16] = pri;
    expected_piece_priorities[9] = pri;
    mark_file_endpoints_as_high_priority();
    compare_to_expected();

    // test the batch API
    auto file_indices = std::vector<tr_file_index_t>(n_files);
    // NOLINTNEXTLINE(modernize-use-ranges): TODO(c++23) P2440, gcc 13.1, clang 23
    std::iota(std::begin(file_indices), std::end(file_indices), 0U);
    pri = TR_PRI_HIGH;
    EXPECT_TRUE(file_priorities.set(file_indices, pri));
    std::ranges::fill(expected_file_priorities, pri);
    std::ranges::fill(expected_piece_priorities, pri);
    mark_file_endpoints_as_high_priority();
    compare_to_expected();
    pri = TR_PRI_LOW;
    EXPECT_TRUE(file_priorities.set(file_indices, pri));
    std::ranges::fill(expected_file_priorities, pri);
    std::ranges::fill(expected_piece_priorities, pri);
    mark_file_endpoints_as_high_priority();
    compare_to_expected();
}

TEST_F(FilePieceMapTest, edgePiecePriorities)
{
    // Verify interior vs edge pieces across priorities with 0-byte files at start, middle, and end:
    //   file 0: 0B          -> pieces [0, 1)  (0-byte at start)
    //   file 1: 3*PieceSize -> pieces [0, 3)  (edge 0 shared, interior 1, single-file edge 2)
    //   file 2: 3*PieceSize -> pieces [3, 6)  (single-file edge 3, interior 4, single-file edge 5)
    //   file 3: 1*PieceSize -> pieces [6, 7)  (single-piece file edge 6)
    //   file 4: 0B          -> pieces [7, 8)  (0-byte mid-torrent)
    //   file 5: 3*PieceSize -> pieces [7, 10) (edge 7 shared, interior 8, edge 9 shared)
    //   file 6: 0B          -> pieces [9, 10) (0-byte at end)
    constexpr auto Sizes = std::to_array<uint64_t>({
        0U,
        3U * PieceSize,
        3U * PieceSize,
        PieceSize,
        0U,
        3U * PieceSize,
        0U,
    });
    auto const fpm = tr_file_piece_map{ block_info_, Sizes };
    auto file_priorities = tr_file_priorities(&fpm);

    auto const check_priorities =
        [&](tr_priority_t const file1_pri, tr_priority_t const file2_pri, tr_priority_t const file5_pri) {
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(0U));
            EXPECT_EQ(file1_pri, file_priorities.piece_priority(1U));
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(2U));
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(3U));
            EXPECT_EQ(file2_pri, file_priorities.piece_priority(4U));
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(5U));
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(6U));
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(7U));
            EXPECT_EQ(file5_pri, file_priorities.piece_priority(8U));
            EXPECT_EQ(TR_PRI_HIGH, file_priorities.piece_priority(9U));
        };

    // Default state (priorities_ empty)
    check_priorities(TR_PRI_NORMAL, TR_PRI_NORMAL, TR_PRI_NORMAL);

    // Distinct priorities per multi-piece file, with 0-byte and single-piece files set low
    EXPECT_TRUE(file_priorities.set(0U, TR_PRI_LOW));
    EXPECT_TRUE(file_priorities.set(1U, TR_PRI_LOW));
    EXPECT_FALSE(file_priorities.set(2U, TR_PRI_NORMAL));
    EXPECT_TRUE(file_priorities.set(3U, TR_PRI_LOW));
    EXPECT_TRUE(file_priorities.set(4U, TR_PRI_LOW));
    EXPECT_TRUE(file_priorities.set(5U, TR_PRI_HIGH));
    EXPECT_TRUE(file_priorities.set(6U, TR_PRI_LOW));
    check_priorities(TR_PRI_LOW, TR_PRI_NORMAL, TR_PRI_HIGH);

    constexpr auto AllFiles = std::to_array<tr_file_index_t>({ 0U, 1U, 2U, 3U, 4U, 5U, 6U });
    for (auto const uniform_pri : { TR_PRI_LOW, TR_PRI_NORMAL, TR_PRI_HIGH }) {
        EXPECT_TRUE(file_priorities.set(AllFiles, uniform_pri));
        check_priorities(uniform_pri, uniform_pri, uniform_pri);
    }
}

TEST_F(FilePieceMapTest, priorityBounds)
{
    // A torrent with no files yet -- a magnet before its metadata arrives --
    // must reject every index rather than index an empty vector.
    auto const empty_fpm = tr_file_piece_map{ magnet_block_info_, {} };
    auto empty_priorities = tr_file_priorities(&empty_fpm);
    EXPECT_FALSE(empty_priorities.set(0U, TR_PRI_HIGH));
    EXPECT_EQ(TR_PRI_NORMAL, empty_priorities.file_priority(0U));
    EXPECT_EQ(TR_PRI_NORMAL, empty_priorities.piece_priority(0U));
    EXPECT_EQ(TR_PRI_NORMAL, empty_priorities.piece_priority(std::numeric_limits<tr_piece_index_t>::max()));

    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };
    auto file_priorities = tr_file_priorities(&fpm);
    tr_file_index_t const n_files = fpm.file_count();
    auto const n_pieces = block_info_.piece_count();

    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.file_priority(n_files));
    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.piece_priority(n_pieces));
    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.piece_priority(std::numeric_limits<tr_piece_index_t>::max()));

    EXPECT_TRUE(file_priorities.set(0U, TR_PRI_HIGH));
    EXPECT_FALSE(file_priorities.set(0U, TR_PRI_HIGH));
    EXPECT_FALSE(file_priorities.set(n_files, TR_PRI_LOW));
    EXPECT_EQ(TR_PRI_HIGH, file_priorities.file_priority(0U));
    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.file_priority(n_files));
    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.piece_priority(n_pieces));
    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.piece_priority(std::numeric_limits<tr_piece_index_t>::max()));

    auto const invalid_files = std::to_array<tr_file_index_t>({ 1U, n_files });
    EXPECT_FALSE(file_priorities.set(invalid_files, TR_PRI_LOW));
    EXPECT_EQ(TR_PRI_NORMAL, file_priorities.file_priority(1U));

    constexpr auto Files = std::to_array<tr_file_index_t>({ 1U, 2U });
    EXPECT_TRUE(file_priorities.set(Files, TR_PRI_LOW));
    EXPECT_FALSE(file_priorities.set(Files, TR_PRI_LOW));
    EXPECT_EQ(TR_PRI_LOW, file_priorities.file_priority(1U));
    EXPECT_EQ(TR_PRI_LOW, file_priorities.file_priority(2U));
}

TEST_F(FilePieceMapTest, wanted)
{
    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };
    auto files_wanted = tr_files_wanted(&fpm);
    tr_file_index_t const n_files = std::size(FileSizes);

    // make a helper to compare file & piece wanted bitfields
    auto expected_files_wanted = tr_bitfield(n_files);
    auto expected_pieces_wanted = tr_bitfield(block_info_.piece_count());
    auto const compare_to_expected = [&, this] {
        for (tr_file_index_t i = 0U; i < n_files; ++i) {
            auto const expected = expected_files_wanted.test(i);
            auto const actual = files_wanted.file_wanted(i);
            EXPECT_EQ(expected, actual) << "idx[" << i << "] expected [" << expected << "] actual [" << actual << ']';
        }
        for (tr_piece_index_t i = 0U; i < block_info_.piece_count(); ++i) {
            auto const expected = expected_pieces_wanted.test(i);
            auto const actual = files_wanted.piece_wanted(i);
            EXPECT_EQ(expected, actual) << "idx[" << i << "] expected [" << expected << "] actual [" << actual << ']';
        }
    };

    // check everything is wanted by default
    expected_files_wanted.set_has_all();
    expected_pieces_wanted.set_has_all();
    compare_to_expected();

    // set the first file as not wanted.
    // since this begins and ends on a piece boundary,
    // this shouldn't affect any other files' pieces
    bool const wanted = false;
    EXPECT_TRUE(files_wanted.set(0U, wanted));
    expected_files_wanted.set(0U, wanted);
    expected_pieces_wanted.set_span(0U, 5U, wanted);
    compare_to_expected();

    // now test when a piece has >1 file.
    // if *any* file in that piece is wanted, then we want the piece too.
    // file #1: byte [5P, 5P) piece [5, 6) (zero-byte file)
    // file #2: byte [5P, 5P) piece [5, 6) (zero-byte file)
    // file #3: byte [5P, 5P) piece [5, 6) (zero-byte file)
    // file #4: byte [5P, 5P) piece [5, 6) (zero-byte file)
    // file #5: byte [5P, 5.5P) piece [5, 6)
    // file #6: byte [5.5P, 6.5P) piece [5, 7)
    //
    // first test setting file #5...
    EXPECT_TRUE(files_wanted.set(5U, false));
    expected_files_wanted.unset(5U);
    compare_to_expected();
    // marking all the files in the piece as unwanted
    // should cause the piece to become unwanted
    EXPECT_TRUE(files_wanted.set(1U, false));
    EXPECT_TRUE(files_wanted.set(2U, false));
    EXPECT_TRUE(files_wanted.set(3U, false));
    EXPECT_TRUE(files_wanted.set(4U, false));
    EXPECT_FALSE(files_wanted.set(5U, false));
    EXPECT_TRUE(files_wanted.set(6U, false));
    expected_files_wanted.set_span(1U, 7U, false);
    expected_pieces_wanted.unset(5U);
    compare_to_expected();
    // but as soon as any of them is turned back to wanted,
    // the piece should pop back.
    EXPECT_TRUE(files_wanted.set(6U, true));
    expected_files_wanted.set(6U, true);
    expected_pieces_wanted.set(5U);
    compare_to_expected();
    EXPECT_TRUE(files_wanted.set(5U, true));
    EXPECT_TRUE(files_wanted.set(6U, false));
    expected_files_wanted.set(5U);
    expected_files_wanted.unset(6U);
    compare_to_expected();
    EXPECT_TRUE(files_wanted.set(4U, true));
    EXPECT_TRUE(files_wanted.set(5U, false));
    expected_files_wanted.set(4U);
    expected_files_wanted.unset(5U);
    compare_to_expected();

    // Prep for the next test: set all files to unwanted
    for (tr_file_index_t i = 0U; i < n_files; ++i) {
        files_wanted.set(i, false);
    }
    expected_files_wanted.set_has_none();
    expected_pieces_wanted.set_has_none();
    compare_to_expected();

    // *Sigh* OK what happens to files_wanted if you say the only
    // file you want is a zero-byte file? Arguably nothing should happen
    // since you can't download a zero-byte file. But that would complicate
    // the code for a stupid use case, so let's KISS.
    //
    // Check that even zero-sized files can change a file's 'wanted' state
    // file #1: byte [5P, 5P) piece [5, 6)
    EXPECT_TRUE(files_wanted.set(1U, true));
    expected_files_wanted.set(1U);
    expected_pieces_wanted.set(5U);
    compare_to_expected();
    // Check that zero-sized files at the end of a torrent change the last piece's state.
    // file #16 byte [10P, 10P) piece [9, 10)
    EXPECT_TRUE(files_wanted.set(16U, true));
    expected_files_wanted.set(16U);
    expected_pieces_wanted.set(9U);
    compare_to_expected();

    // test the batch API
    auto file_indices = std::vector<tr_file_index_t>(n_files);
    // NOLINTNEXTLINE(modernize-use-ranges): TODO(c++23) P2440, gcc 13.1, clang 23
    std::iota(std::begin(file_indices), std::end(file_indices), 0);
    EXPECT_TRUE(files_wanted.set(file_indices, true));
    expected_files_wanted.set_has_all();
    expected_pieces_wanted.set_has_all();
    compare_to_expected();
    EXPECT_TRUE(files_wanted.set(file_indices, false));
    expected_files_wanted.set_has_none();
    expected_pieces_wanted.set_has_none();
    compare_to_expected();
}

TEST_F(FilePieceMapTest, wantedBounds)
{
    auto const fpm = tr_file_piece_map{ block_info_, FileSizes };
    auto files_wanted = tr_files_wanted(&fpm);
    tr_file_index_t const n_files = fpm.file_count();

    EXPECT_TRUE(files_wanted.set(0U, false));
    EXPECT_FALSE(files_wanted.set(0U, false));
    EXPECT_FALSE(files_wanted.set(n_files, false));
    EXPECT_FALSE(files_wanted.set(std::numeric_limits<tr_file_index_t>::max(), false));
    EXPECT_FALSE(files_wanted.file_wanted(0U));
    EXPECT_FALSE(files_wanted.file_wanted(n_files));

    auto const invalid_files = std::to_array<tr_file_index_t>({ 1U, std::numeric_limits<tr_file_index_t>::max() });
    EXPECT_FALSE(files_wanted.set(invalid_files, false));
    EXPECT_TRUE(files_wanted.file_wanted(1U));

    constexpr auto Files = std::to_array<tr_file_index_t>({ 1U, 2U });
    EXPECT_TRUE(files_wanted.set(Files, false));
    EXPECT_FALSE(files_wanted.set(Files, false));
    EXPECT_FALSE(files_wanted.file_wanted(1U));
    EXPECT_FALSE(files_wanted.file_wanted(2U));
}
