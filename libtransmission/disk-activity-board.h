// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <algorithm>
#include <atomic>
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "libtransmission/storage-descriptor.h"
#include "libtransmission/transmission.h"
#include "libtransmission/types.h"

namespace tr
{

// The disk ops in progress, for tr_disk_activity. Any thread may post
// an op or read them all.
class DiskActivityBoard
{
public:
    using Op = tr_disk_activity::Op;

    // Shows an op on the board while it's in scope.
    class Posting
    {
    public:
        Posting(DiskActivityBoard& board, Op op)
            : board_{ board }
            , op_{ std::move(op) }
        {
            auto const lock = std::scoped_lock{ board_.mutex_ };
            board_.postings_.emplace_back(this);
        }

        Posting(Posting const&) = delete;
        Posting(Posting&&) = delete;
        Posting& operator=(Posting const&) = delete;
        Posting& operator=(Posting&&) = delete;

        ~Posting()
        {
            auto const lock = std::scoped_lock{ board_.mutex_ };
            std::erase(board_.postings_, this);
        }

        template<typename Fn>
        void update(Fn const& fn)
        {
            auto const lock = std::scoped_lock{ board_.mutex_ };
            fn(op_);
        }

    private:
        friend class DiskActivityBoard;

        DiskActivityBoard& board_;
        Op op_;
    };

    // The write one disk worker is doing. Writes run all session long,
    // so each worker shows its own here: a write locks no mutex that
    // another worker takes, and is named after its torrent only when the
    // board is read.
    class WriteSlot
    {
    public:
        // Shows the write while it's in scope. `desc` must outlive it.
        class Showing
        {
        public:
            Showing(WriteSlot& slot, StorageDescriptor const& desc, uint64_t const n_bytes)
                : slot_{ slot }
            {
                auto const lock = std::scoped_lock{ slot_.mutex_ };
                slot_.desc_ = &desc;
                slot_.n_bytes_ = n_bytes;
            }

            Showing(Showing const&) = delete;
            Showing(Showing&&) = delete;
            Showing& operator=(Showing const&) = delete;
            Showing& operator=(Showing&&) = delete;

            ~Showing()
            {
                auto const lock = std::scoped_lock{ slot_.mutex_ };
                slot_.desc_ = nullptr;
            }

        private:
            WriteSlot& slot_;
        };

    private:
        friend class DiskActivityBoard;

        mutable std::mutex mutex_;
        StorageDescriptor const* desc_ = nullptr;
        uint64_t n_bytes_ = 0U;
    };

    // A slot for one disk worker. It lasts as long as the board.
    [[nodiscard]] WriteSlot& add_write_slot()
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return *write_slots_.emplace_back(std::make_unique<WriteSlot>());
    }

    [[nodiscard]] std::vector<Op> snapshot() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        auto ops = std::vector<Op>{};
        ops.reserve(std::size(postings_) + std::size(write_slots_));
        for (auto const* const posting : postings_) {
            ops.emplace_back(posting->op_);
        }
        auto write_index = std::vector<std::pair<tr_torrent_id_t, size_t>>{};
        write_index.reserve(std::size(write_slots_));
        for (auto const& slot : write_slots_) {
            auto const slot_lock = std::scoped_lock{ slot->mutex_ };
            if (slot->desc_ != nullptr) {
                // Several workers may write runs of the same torrent at once;
                // combine them so callers see one write entry per torrent.
                auto const id = slot->desc_->id;
                auto const it = std::ranges::find(write_index, id, &std::pair<tr_torrent_id_t, size_t>::first);
                if (it != std::end(write_index)) {
                    ops[it->second].total += slot->n_bytes_;
                } else {
                    write_index.emplace_back(id, std::size(ops));
                    auto& op = ops.emplace_back();
                    op.kind = Op::Kind::Write;
                    op.torrent_name = slot->desc_->name;
                    op.total = slot->n_bytes_;
                }
            }
        }
        return ops;
    }

    std::atomic<uint64_t> queued_write_bytes = 0U;
    std::atomic<size_t> queued_admin_count = 0U;

private:
    mutable std::mutex mutex_;
    std::vector<Posting const*> postings_;
    std::vector<std::unique_ptr<WriteSlot>> write_slots_;
};

namespace detail
{
[[nodiscard]] inline tr_disk_activity::Op make_disk_op(
    tr_disk_activity::Op::Kind const kind,
    std::string_view const torrent_name = {},
    std::string_view const destination = {})
{
    auto op = tr_disk_activity::Op{};
    op.kind = kind;
    op.torrent_name = torrent_name;
    op.destination = destination;
    return op;
}
} // namespace detail

} // namespace tr
