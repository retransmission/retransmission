// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "libtransmission/block-info.h"
#include "libtransmission/bitfield.h"
#include "libtransmission/types.h"

struct tr_torrent;

/**
 * @brief knows which blocks and pieces we have
 */
struct tr_completion {
    using PieceIsWantedFunc = std::function<bool(tr_piece_index_t piece)>;

    tr_completion(PieceIsWantedFunc&& piece_is_wanted, tr_block_info const* block_info)
        : piece_is_wanted_{ std::move(piece_is_wanted) }
        , block_info_{ block_info }
        , blocks_{ block_info_->block_count() }
    {
        blocks_.set_has_none();
    }

    tr_completion(tr_torrent const* tor, tr_block_info const* block_info);

    [[nodiscard]] constexpr tr_bitfield const& blocks() const noexcept
    {
        return blocks_;
    }

    [[nodiscard]] constexpr bool has_all() const noexcept
    {
        return has_metainfo() && blocks_.has_all();
    }

    [[nodiscard]] constexpr bool has_block(tr_block_index_t block) const
    {
        return blocks_.test(block);
    }

    [[nodiscard]] bool has_blocks(tr_block_span_t const span) const noexcept
    {
        return blocks_.has_all(span.begin, span.end);
    }

    [[nodiscard]] constexpr bool has_none() const noexcept
    {
        return !has_metainfo() || blocks_.has_none();
    }

    [[nodiscard]] bool has_piece(tr_piece_index_t piece) const
    {
        return block_info_->piece_size() != 0 && count_missing_blocks_in_piece(piece) == 0;
    }

    [[nodiscard]] constexpr uint64_t has_total() const noexcept
    {
        return size_now_;
    }

    [[nodiscard]] uint64_t has_valid() const;

    [[nodiscard]] auto left_until_done() const
    {
        return size_when_done() - has_total();
    }

    // Blocks we lack that are in a wanted piece; a block two pieces share
    // is wanted if either is. Zero exactly when left_until_done() is. The
    // first call after the wanted pieces or the blocks were replaced counts
    // them in one pass over the pieces. Then adding or removing a block
    // adjusts the count, so asking after every block costs O(1), which
    // left_until_done() does not: each block drops its cached size.
    [[nodiscard]] size_t count_missing_wanted_blocks() const;

    [[nodiscard]] bool is_block_wanted(tr_block_index_t const block) const
    {
        return piece_is_wanted_(block_info_->block_loc(block).piece) ||
            piece_is_wanted_(block_info_->block_last_loc(block).piece);
    }

    // incomplete until the metainfo arrives, since the totals are unknown before then
    [[nodiscard]] constexpr tr::Values::Percent percent_complete() const noexcept
    {
        return has_metainfo() ? tr::Values::Percent{ size_now_, block_info_->total_size() } : tr::Values::Percent{};
    }

    [[nodiscard]] tr::Values::Percent percent_done() const
    {
        return has_metainfo() ? tr::Values::Percent{ size_now_, size_when_done() } : tr::Values::Percent{};
    }

    [[nodiscard]] uint64_t size_when_done() const;

    [[nodiscard]] tr_completeness status() const
    {
        if (!has_metainfo()) {
            return TR_LEECH;
        }

        if (has_all()) {
            return TR_SEED;
        }

        if (size_now_ == size_when_done()) {
            return TR_PARTIAL_SEED;
        }

        return TR_LEECH;
    }

    [[nodiscard]] std::vector<std::byte> create_piece_bitfield() const;

    [[nodiscard]] size_t count_missing_blocks_in_piece(tr_piece_index_t piece) const
    {
        auto const [begin, end] = block_info_->block_span_for_piece(piece);
        return (end - begin) - blocks_.count(begin, end);
    }

    [[nodiscard]] size_t count_missing_bytes_in_piece(tr_piece_index_t piece) const
    {
        return block_info_->piece_size(piece) - count_has_bytes_in_piece(piece);
    }

    void amount_done(std::span<float> tab) const;

    void add_block(tr_block_index_t block);
    void add_piece(tr_piece_index_t piece);
    void remove_piece(tr_piece_index_t piece);

    void set_has_piece(tr_piece_index_t i, bool has)
    {
        if (has) {
            add_piece(i);
        } else {
            remove_piece(i);
        }
    }

    void set_has_all() noexcept;

    void set_blocks(tr_bitfield blocks);

    // the wanted pieces changed
    void invalidate_size_when_done()
    {
        size_when_done_.reset();
        missing_wanted_blocks_.reset();
    }

    [[nodiscard]] uint64_t count_has_bytes_in_span(tr_byte_span_t span) const;

    [[nodiscard]] constexpr bool has_metainfo() const noexcept
    {
        return blocks_.is_size_known();
    }

private:
    [[nodiscard]] uint64_t compute_has_valid() const;
    [[nodiscard]] uint64_t compute_size_when_done() const;
    [[nodiscard]] size_t compute_missing_wanted_blocks() const;

    [[nodiscard]] uint64_t count_has_bytes_in_piece(tr_piece_index_t piece) const
    {
        return count_has_bytes_in_span(block_info_->byte_span_for_piece(piece));
    }

    void remove_block(tr_block_index_t block);

    PieceIsWantedFunc piece_is_wanted_;
    tr_block_info const* block_info_;

    tr_bitfield blocks_{ 0 };

    // Number of bytes we'll have when done downloading. [0..totalSize]
    // Mutable because lazy-calculated
    mutable std::optional<uint64_t> size_when_done_;

    // Number of verified bytes we have right now. [0..totalSize]
    // Mutable because lazy-calculated
    mutable std::optional<uint64_t> has_valid_;

    // count_missing_wanted_blocks(), once counted. [0..blockCount]
    // Mutable because lazy-calculated
    mutable std::optional<size_t> missing_wanted_blocks_;

    // Number of bytes we have now. [0..sizeWhenDone]
    uint64_t size_now_ = 0;
};
