// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "libtransmission/block-data.h"
#include "libtransmission/block-info.h"
#include "libtransmission/types.h"

namespace tr
{

/**
 * Block buffers kept after their writes finish, so that a piece can be
 * hashed from memory instead of being read back from disk.
 *
 * Entries are per piece. Once the entries exceed the cap, incomplete
 * pieces are dropped least-recently-used first, then complete pieces
 * least-recently-used first, so a finished piece waiting to be hashed
 * is not evicted ahead of an unfinished one. A hash takes its piece's
 * entry and can use it only if every block is still here; a block that
 * was dropped means the hash reads the piece from disk instead.
 *
 * Thread-safe.
 */
class RetainedBlocks
{
public:
    using Block = std::shared_ptr<BlockData const>;

    explicit RetainedBlocks(size_t const max_bytes)
        : max_bytes_{ max_bytes }
    {
    }

    void stash(tr_torrent_id_t const id, tr_block_info const& block_info, tr_block_index_t const block, Block const& data)
    {
        auto const first_piece = block_info.block_loc(block).piece;
        auto const last_piece = block_info.block_last_loc(block).piece;
        auto const n_bytes = std::size(*data);

        auto const lock = std::scoped_lock{ mutex_ };
        if (max_bytes_ == 0U) {
            return;
        }

        // A block that straddles two pieces belongs to both entries.
        for (auto piece = first_piece; piece <= last_piece; ++piece) {
            auto const [begin_block, end_block] = block_info.block_span_for_piece(piece);
            // An entry pays off only once every block of the piece is here.
            // One whose stored blocks can never fit would only evict entries that can.
            if (required_bytes(block_info, begin_block, end_block) > max_bytes_) {
                continue;
            }

            auto const key = Key{ .tor_id = id, .piece = piece };
            auto& entry = entries_[key];
            if (std::empty(entry.blocks)) {
                entry.first_block = begin_block;
                entry.blocks.resize(end_block - begin_block);
                entry.n_missing = end_block - begin_block;
                entry.lru = incomplete_lru_.insert(std::end(incomplete_lru_), key);
            } else {
                auto& list = entry.is_complete() ? complete_lru_ : incomplete_lru_;
                list.splice(std::end(list), list, entry.lru);
            }

            auto& slot = entry.blocks[block - entry.first_block];
            if (!slot) {
                entry.bytes += n_bytes;
                bytes_ += n_bytes;
                if (--entry.n_missing == 0U) {
                    complete_lru_.splice(std::end(complete_lru_), incomplete_lru_, entry.lru);
                }
            } else {
                auto const old_bytes = std::size(*slot);
                entry.bytes = entry.bytes - old_bytes + n_bytes;
                bytes_ = bytes_ - old_bytes + n_bytes;
            }
            slot = data;
        }

        trim();
    }

    void set_capacity(size_t const max_bytes)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        max_bytes_ = max_bytes;
        trim();
    }

    // Takes the piece's blocks. Empty unless every one of them is here.
    [[nodiscard]] std::vector<Block> take(tr_torrent_id_t const id, tr_piece_index_t const piece)
    {
        auto const lock = std::scoped_lock{ mutex_ };

        auto const it = entries_.find(Key{ .tor_id = id, .piece = piece });
        if (it == std::end(entries_)) {
            return {};
        }

        auto blocks = std::vector<Block>{};
        if (auto& entry = it->second; entry.is_complete()) {
            blocks = std::move(entry.blocks);
        }

        erase(it);
        return blocks;
    }

    void forget(tr_torrent_id_t const id)
    {
        auto const lock = std::scoped_lock{ mutex_ };

        auto it = entries_.lower_bound(Key{ .tor_id = id, .piece = 0U });
        while (it != std::end(entries_) && it->first.tor_id == id) {
            it = erase(it);
        }
    }

private:
    struct Key {
        tr_torrent_id_t tor_id;
        tr_piece_index_t piece;

        [[nodiscard]] auto operator<=>(Key const&) const noexcept = default;
    };

    struct Entry {
        std::vector<Block> blocks;
        tr_block_index_t first_block = 0U;
        size_t n_missing = 0U;
        size_t bytes = 0U;
        std::list<Key>::iterator lru;

        [[nodiscard]] bool is_complete() const noexcept
        {
            return n_missing == 0U;
        }
    };

    using Entries = std::map<Key, Entry>;

    // Bytes a piece's entry holds once every block in [begin_block, end_block)
    // is retained. Straddling pieces store boundary blocks whole, so this can
    // exceed piece_size().
    [[nodiscard]] static size_t required_bytes(
        tr_block_info const& block_info,
        tr_block_index_t const begin_block,
        tr_block_index_t const end_block) noexcept
    {
        if (begin_block >= end_block) {
            return 0U;
        }

        auto const begin_byte = block_info.byte_span_for_block(begin_block).begin;
        auto const end_byte = block_info.byte_span_for_block(end_block - 1U).end;
        return static_cast<size_t>(end_byte - begin_byte);
    }

    void trim()
    {
        while (bytes_ > max_bytes_ && !std::empty(incomplete_lru_)) {
            erase(entries_.find(incomplete_lru_.front()));
        }

        while (bytes_ > max_bytes_ && !std::empty(complete_lru_)) {
            erase(entries_.find(complete_lru_.front()));
        }
    }

    Entries::iterator erase(Entries::iterator const& it)
    {
        bytes_ -= it->second.bytes;
        auto& list = it->second.is_complete() ? complete_lru_ : incomplete_lru_;
        list.erase(it->second.lru);
        return entries_.erase(it);
    }

    std::mutex mutex_;
    Entries entries_;
    std::list<Key> incomplete_lru_;
    std::list<Key> complete_lru_;
    size_t bytes_ = 0U;
    size_t max_bytes_;
};

} // namespace tr
