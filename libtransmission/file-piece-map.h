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
#include <memory>
#include <optional>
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

    struct piece_info_t {
        tr_file_index_t first_file;
        bool is_edge;
    };

    using file_offset_t = offset_t<tr_file_index_t>;

    [[nodiscard]] static std::shared_ptr<tr_file_piece_map const> const& empty_shared();

    tr_file_piece_map() = default;
    explicit tr_file_piece_map(tr_torrent_metainfo const& tm);
    tr_file_piece_map(tr_block_info const& block_info, std::span<uint64_t const> file_sizes);

    [[nodiscard]] constexpr piece_span_t piece_span_for_file(tr_file_index_t const file) const noexcept
    {
        return file_pieces_[file];
    }

    [[nodiscard]] constexpr std::optional<piece_info_t> piece_info(tr_piece_index_t const piece) const noexcept
    {
        auto const it = std::ranges::upper_bound(file_pieces_, piece, {}, &piece_span_t::end);
        if (it == std::end(file_pieces_)) {
            return std::nullopt;
        }

        // Any piece shared by multiple files is the last piece of the first file touching it.
        return piece_info_t{
            .first_file = static_cast<tr_file_index_t>(it - std::begin(file_pieces_)),
            .is_edge = piece == it->begin || piece + 1U == it->end,
        };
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
        // First file whose end is > `offset`; skips 0-byte files.
        // If there are files, never begin(): the leading 0 is <= any offset.
        auto const it = std::ranges::upper_bound(file_byte_offsets_, offset);
        return {
            .index = static_cast<tr_file_index_t>(it - std::begin(file_byte_offsets_) - 1),
            .offset = offset - *(it - 1),
        };
    }

    [[nodiscard]] constexpr size_t file_count() const noexcept
    {
        return std::size(file_pieces_);
    }

    [[nodiscard]] constexpr tr_byte_span_t byte_span_for_file(tr_file_index_t const file) const noexcept
    {
        return { .begin = file_byte_offsets_[file], .end = file_byte_offsets_[file + 1U] };
    }

private:
    // File `i` is bytes `[file_byte_offsets_[i], file_byte_offsets_[i + 1])`.
    // Has `file_count() + 1` entries, or none if there are no files.
    std::vector<uint64_t> file_byte_offsets_;
    std::vector<piece_span_t> file_pieces_;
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

    [[nodiscard]] constexpr tr_priority_t piece_priority(tr_piece_index_t const piece) const noexcept
    {
        auto const info = fpm_->piece_info(piece);
        if (!info) {
            return TR_PRI_NORMAL;
        }

        // Prioritize edge pieces where a file begins or ends so incomplete files are more usable.
        // Xrefs: f2daeb242
        if (info->is_edge) {
            return TR_PRI_HIGH;
        }

        return file_priority(info->first_file);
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
