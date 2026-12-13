// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint> // int64_t, uint64_t
#include <ctime> // time_t
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <small/vector.hpp>

// defined by BEP #9
inline constexpr auto MetadataPieceSize = 1024 * 16;

using tr_metadata_piece = small::max_size_vector<std::byte, MetadataPieceSize>;

// Downloads the info dict at one of the sizes that peers announced.
class tr_metadata_download
{
public:
    // the largest info dict to download, and the most that all of a torrent's downloads hold
    static constexpr auto MaxMetadataSize = 8 * 1024 * 1024; // 8 MiB

    tr_metadata_download(std::string_view log_name, int64_t size);

    [[nodiscard]] static constexpr auto is_valid_metadata_size(int64_t const size) noexcept
    {
        return 0 < size && size <= MaxMetadataSize;
    }

    [[nodiscard]] bool set_metadata_piece(int64_t piece, void const* data, size_t len);

    [[nodiscard]] std::optional<int64_t> get_next_metadata_request(time_t now);

    // byte count of the metadata received so far
    [[nodiscard]] constexpr auto get_metadata_have() const noexcept
    {
        return have_;
    }

    [[nodiscard]] constexpr auto get_metadata_size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] bool is_complete() const noexcept
    {
        return std::empty(pieces_needed_);
    }

    [[nodiscard]] std::vector<char> get_metadata() const;

    // when a peer last asked for a piece to request
    [[nodiscard]] constexpr auto last_asked_at() const noexcept
    {
        return asked_at_;
    }

    [[nodiscard]] constexpr std::string_view log_name() const noexcept
    {
        return log_name_;
    }

private:
    struct metadata_node {
        time_t requested_at = {};
        int64_t piece = {};
    };

    [[nodiscard]] constexpr size_t get_piece_length(int64_t const piece) const noexcept
    {
        return piece + 1 == piece_count_ ? // last piece
            size_ - (piece * MetadataPieceSize) :
            MetadataPieceSize;
    }

    void create_all_needed(int64_t n_pieces);

    // filled as pieces arrive, so an announced size allocates no piece buffers
    std::map<int64_t, std::vector<char>> pieces_;
    std::deque<metadata_node> pieces_needed_;
    size_t size_ = {};
    uint64_t have_ = {};
    int64_t piece_count_ = {};
    time_t asked_at_ = {};

    std::string log_name_;
};
