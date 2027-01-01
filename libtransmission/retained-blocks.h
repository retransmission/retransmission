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
#include <span>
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
 * pieces are dropped in least-recently-written order before complete
 * pieces are dropped in the same order. A hash takes its piece's
 * entry and can use it only if every block is still here; a block that
 * was dropped means the hash reads the piece from disk instead.
 *
 * Evicted or discarded block buffers are destroyed outside the mutex so
 * other workers never wait on deallocation.
 *
 * Thread-safe.
 */
class RetainedBlocks
{
public:
    using Block = std::unique_ptr<BlockData>;

    struct StashItem {
        tr_block_index_t block;
        Block data;
    };

    explicit RetainedBlocks(size_t const max_bytes)
        : max_bytes_{ max_bytes }
    {
    }

    void stash_batch(tr_torrent_id_t const id, tr_block_info const& block_info, std::span<StashItem> const items)
    {
        if (std::empty(items) || block_info.piece_size() == 0U) {
            return;
        }

        // Destroyed after releasing `mutex_`.
        auto dropped = std::vector<std::vector<Block>>{};
        auto replaced = std::vector<Block>{};

        auto const lock = std::scoped_lock{ mutex_ };
        if (max_bytes_ == 0U) {
            return;
        }

        // Consecutive blocks in a write run usually belong to the same piece;
        // cache the last entry so a run pays one map lookup and LRU move per piece.
        auto cached_piece = tr_piece_index_t{};
        Entry* cached_entry = nullptr;

        for (auto& item : items) {
            if (!item.data) {
                continue;
            }

            // `source` stays valid across the loop: `item.data` moves into the first
            // fitting piece in the node-based `entries_` map, `piece` strictly increases,
            // and `trim()` runs after the loop.
            auto const source = std::span<uint8_t const>{ *item.data };
            auto const n_bytes = std::size(source);
            auto const first_piece = block_info.block_loc(item.block).piece;
            auto const last_piece = block_info.block_last_loc(item.block).piece;

            // A block that straddles two pieces belongs to both entries.
            for (auto piece = first_piece; piece <= last_piece; ++piece) {
                if (cached_entry == nullptr || piece != cached_piece) {
                    auto const [begin_block, end_block] = block_info.block_span_for_piece(piece);
                    // An entry pays off only once every block of the piece is here.
                    // One whose stored blocks can never fit would only evict entries that can.
                    if (required_bytes(block_info, begin_block, end_block) > max_bytes_) {
                        continue;
                    }

                    auto const key = Key{ .tor_id = id, .piece = piece };
                    auto& found = entries_[key];
                    if (std::empty(found.blocks)) {
                        found.first_block = begin_block;
                        found.blocks.resize(end_block - begin_block);
                        found.n_missing = end_block - begin_block;
                        found.lru = incomplete_lru_.insert(std::end(incomplete_lru_), key);
                    } else {
                        auto& list = found.is_complete() ? complete_lru_ : incomplete_lru_;
                        list.splice(std::end(list), list, found.lru);
                    }
                    cached_piece = piece;
                    cached_entry = &found;
                }

                auto block_data = item.data ? std::move(item.data) : std::make_unique<BlockData>(source);
                auto& slot = cached_entry->blocks[item.block - cached_entry->first_block];
                if (!slot) {
                    cached_entry->bytes += n_bytes;
                    bytes_ += n_bytes;
                    if (--cached_entry->n_missing == 0U) {
                        complete_lru_.splice(std::end(complete_lru_), incomplete_lru_, cached_entry->lru);
                    }
                } else {
                    auto const old_bytes = std::size(*slot);
                    cached_entry->bytes = cached_entry->bytes - old_bytes + n_bytes;
                    bytes_ = bytes_ - old_bytes + n_bytes;
                    replaced.emplace_back(std::move(slot));
                }
                slot = std::move(block_data);
            }
        }

        trim(dropped);
    }

    void set_capacity(size_t const max_bytes)
    {
        auto dropped = std::vector<std::vector<Block>>{};
        {
            auto const lock = std::scoped_lock{ mutex_ };
            max_bytes_ = max_bytes;
            trim(dropped);
        }
    }

    // Takes the piece's blocks. Empty unless every one of them is here.
    [[nodiscard]] std::vector<Block> take(
        tr_torrent_id_t const id,
        tr_piece_index_t const piece,
        bool const discard_incomplete = true)
    {
        auto dropped = std::vector<Block>{};
        auto blocks = std::vector<Block>{};
        {
            auto const lock = std::scoped_lock{ mutex_ };

            auto const it = entries_.find(Key{ .tor_id = id, .piece = piece });
            if (it == std::end(entries_)) {
                return {};
            }

            if (auto& entry = it->second; entry.is_complete()) {
                blocks = std::move(entry.blocks);
            } else if (discard_incomplete) {
                dropped = std::move(entry.blocks);
            } else {
                return {};
            }

            erase(it);
        }
        return blocks;
    }

    void forget(tr_torrent_id_t const id)
    {
        auto dropped = std::vector<std::vector<Block>>{};
        {
            auto const lock = std::scoped_lock{ mutex_ };

            auto it = entries_.lower_bound(Key{ .tor_id = id, .piece = 0U });
            while (it != std::end(entries_) && it->first.tor_id == id) {
                dropped.emplace_back(std::move(it->second.blocks));
                it = erase(it);
            }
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

        [[nodiscard]] constexpr bool is_complete() const noexcept
        {
            return n_missing == 0U;
        }
    };

    using Entries = std::map<Key, Entry>;

    [[nodiscard]] static constexpr uint64_t required_bytes(
        tr_block_info const& block_info,
        tr_block_index_t const begin_block,
        tr_block_index_t const end_block) noexcept
    {
        return block_info.byte_span_for_block(end_block - 1U).end - block_info.byte_span_for_block(begin_block).begin;
    }

    void trim(std::vector<std::vector<Block>>& dropped)
    {
        auto const evict_from = [this, &dropped](std::list<Key>& list) {
            while (bytes_ > max_bytes_ && !std::empty(list)) {
                auto const it = entries_.find(list.front());
                dropped.emplace_back(std::move(it->second.blocks));
                erase(it);
            }
        };
        evict_from(incomplete_lru_);
        evict_from(complete_lru_);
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
