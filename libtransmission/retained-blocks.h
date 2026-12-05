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
 * Entries are per piece. Once the entries exceed the cap, the piece
 * written to least recently is dropped first. A hash takes its piece's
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

        // A block that straddles two pieces belongs to both entries.
        for (auto piece = first_piece; piece <= last_piece; ++piece) {
            // An entry pays off only once the whole piece is here. One
            // that can never fit would only evict entries that can.
            if (block_info.piece_size(piece) > max_bytes_) {
                continue;
            }

            auto const key = Key{ .tor_id = id, .piece = piece };
            auto& entry = entries_[key];
            if (std::empty(entry.blocks)) {
                auto const [begin_block, end_block] = block_info.block_span_for_piece(piece);
                entry.first_block = begin_block;
                entry.blocks.resize(end_block - begin_block);
                entry.lru = lru_.insert(std::end(lru_), key);
            } else {
                lru_.splice(std::end(lru_), lru_, entry.lru);
            }

            auto& slot = entry.blocks[block - entry.first_block];
            if (!slot) {
                ++entry.n_have;
                entry.bytes += n_bytes;
                bytes_ += n_bytes;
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
        if (auto& entry = it->second; entry.n_have == std::size(entry.blocks)) {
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
        size_t n_have = 0U;
        size_t bytes = 0U;
        std::list<Key>::iterator lru;
    };

    using Entries = std::map<Key, Entry>;

    void trim()
    {
        while (bytes_ > max_bytes_ && !std::empty(lru_)) {
            erase(entries_.find(lru_.front()));
        }
    }

    Entries::iterator erase(Entries::iterator const& it)
    {
        bytes_ -= it->second.bytes;
        lru_.erase(it->second.lru);
        return entries_.erase(it);
    }

    std::mutex mutex_;
    Entries entries_;
    std::list<Key> lru_;
    size_t bytes_ = 0U;
    size_t max_bytes_;
};

} // namespace tr
