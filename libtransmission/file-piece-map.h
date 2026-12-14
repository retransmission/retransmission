// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <cstddef> // for ptrdiff_t, size_t
#include <cstdint> // for uint64_t
#include <span>
#include <utility>
#include <vector>

#include "libtransmission/bitfield.h"
#include "libtransmission/types.h"

struct tr_block_info;
struct tr_torrent_metainfo;

class tr_file_piece_map
{
public:
    template<typename T>
    struct index_span_t {
        T begin;
        T end;
    };
    using file_span_t = index_span_t<tr_file_index_t>;
    using piece_span_t = index_span_t<tr_piece_index_t>;

    template<typename T>
    struct offset_t {
        T index;
        uint64_t offset;
    };

    using file_offset_t = offset_t<tr_file_index_t>;

    explicit tr_file_piece_map(tr_torrent_metainfo const& tm);
    tr_file_piece_map(tr_block_info const& block_info, std::span<uint64_t const> file_sizes);

    [[nodiscard]] constexpr piece_span_t piece_span_for_file(tr_file_index_t const file) const noexcept
    {
        return file_pieces_[file];
    }

    [[nodiscard]] constexpr file_span_t file_span_for_piece(tr_piece_index_t const piece) const noexcept
    {
        auto const begin = std::begin(file_pieces_);
        auto const end = std::end(file_pieces_);
        auto const equal_begin = std::ranges::upper_bound(begin, end, piece, {}, &piece_span_t::end);
        if (equal_begin == end) {
            auto const n = static_cast<tr_file_index_t>(end - begin);
            return { .begin = n, .end = n };
        }

        // Most pieces touch one file; gallop past `equal_begin` to bound multi-file search to O(log k).
        auto lo = equal_begin + 1;
        if (lo != end && lo->begin <= piece) {
            auto step = std::ptrdiff_t{ 1 };
            while (end - lo > step && lo[step].begin <= piece) {
                lo += step;
                step *= 2;
            }
            auto const hi = end - lo > step ? lo + step : end;
            lo = std::ranges::upper_bound(lo + 1, hi, piece, {}, &piece_span_t::begin);
        }

        return {
            .begin = static_cast<tr_file_index_t>(equal_begin - begin),
            .end = static_cast<tr_file_index_t>(lo - begin),
        };
    }

    [[nodiscard]] constexpr file_offset_t file_offset(uint64_t const offset) const noexcept
    {
        auto const begin = std::begin(file_bytes_);
        // First span with `offset < end`; skips 0-byte files `[offset, offset)`.
        auto const it = std::ranges::upper_bound(file_bytes_, offset, {}, &tr_byte_span_t::end);
        auto const file_index = static_cast<tr_file_index_t>(it - begin);
        auto const file_offset = offset - it->begin;
        return file_offset_t{ .index = file_index, .offset = file_offset };
    }

    [[nodiscard]] constexpr size_t file_count() const noexcept
    {
        return std::size(file_pieces_);
    }

    [[nodiscard]] constexpr tr_byte_span_t byte_span_for_file(tr_file_index_t const file) const noexcept
    {
        return file_bytes_[file];
    }

    [[nodiscard]] constexpr bool is_edge_piece(tr_piece_index_t const piece) const
    {
        return std::ranges::binary_search(edge_pieces_, piece);
    }

private:
    void reset(tr_torrent_metainfo const& tm);
    void reset(tr_block_info const& block_info, std::span<uint64_t const> file_sizes);

    std::vector<tr_byte_span_t> file_bytes_;
    std::vector<piece_span_t> file_pieces_;
    std::vector<tr_piece_index_t> edge_pieces_;
};

class tr_file_priorities
{
public:
    constexpr explicit tr_file_priorities(tr_file_piece_map const* fpm) noexcept
        : fpm_{ fpm }
    {
    }

    // returns true if any file's priority changed.
    [[nodiscard]] constexpr bool set(tr_file_index_t const file, tr_priority_t const priority) noexcept
    {
        if (file >= fpm_->file_count()) {
            return false;
        }

        if (std::empty(priorities_)) {
            if (priority == TR_PRI_NORMAL) {
                return false;
            }

            priorities_.assign(fpm_->file_count(), TR_PRI_NORMAL);
            priorities_.shrink_to_fit();
        }

        return std::exchange(priorities_[file], priority) != priority;
    }

    [[nodiscard]] constexpr bool set(std::span<tr_file_index_t const> const files, tr_priority_t const priority)
    {
        if (std::ranges::any_of(files, [n_files = fpm_->file_count()](tr_file_index_t file) { return file >= n_files; })) {
            return false;
        }

        auto ret = false;
        for (auto const file : files) {
            ret |= set(file, priority);
        }
        return ret;
    }

    [[nodiscard]] constexpr tr_priority_t file_priority(tr_file_index_t const file) const noexcept
    {
        if (file >= priorities_.size()) {
            return TR_PRI_NORMAL;
        }

        return priorities_[file];
    }

    [[nodiscard]] constexpr tr_priority_t piece_priority(tr_piece_index_t const piece) const
    {
        // increase priority if a file begins or ends in this piece
        // because that makes life easier for code/users using at incomplete files.
        // Xrefs: f2daeb242
        if (fpm_->is_edge_piece(piece)) {
            return TR_PRI_HIGH;
        }

        // check the priorities of the files that touch this piece
        if (auto const [begin_file, end_file] = fpm_->file_span_for_piece(piece); end_file <= std::size(priorities_)) {
            using diff_type = decltype(priorities_)::difference_type;
            auto const begin = std::begin(priorities_) + static_cast<diff_type>(begin_file);
            auto const end = std::begin(priorities_) + static_cast<diff_type>(end_file);
            if (auto const it = std::max_element(begin, end); it != end) {
                return *it;
            }
        }

        return TR_PRI_NORMAL;
    }

private:
    tr_file_piece_map const* fpm_;
    std::vector<tr_priority_t> priorities_;
};

class tr_files_wanted
{
public:
    explicit tr_files_wanted(tr_file_piece_map const* fpm);

    bool set(tr_file_index_t file, bool wanted);
    bool set(std::span<tr_file_index_t const> files, bool wanted);

    [[nodiscard]] constexpr bool file_wanted(tr_file_index_t file) const
    {
        return wanted_.test(file);
    }

    [[nodiscard]] constexpr auto const& wanted_files() const noexcept
    {
        return wanted_;
    }

    [[nodiscard]] bool piece_wanted(tr_piece_index_t piece) const;

private:
    tr_file_piece_map const* fpm_;
    tr_bitfield wanted_;
};
