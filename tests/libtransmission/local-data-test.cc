// This file Copyright (C) 2026 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno> // ECANCELED, EINVAL
#include <chrono>
#include <condition_variable>
#include <cstddef> // size_t
#include <cstdint> // uintX_t
#include <ctime> // time_t
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/bitfield.h>
#include <libtransmission/block-data.h>
#include <libtransmission/block-info.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/error.h>
#include <libtransmission/file-piece-map.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/inout.h>
#include <libtransmission/local-data.h>
#include <libtransmission/open-files.h>
#include <libtransmission/retained-blocks.h>
#include <libtransmission/shared-string.h>
#include <libtransmission/storage-descriptor.h>
#include <libtransmission/timer-ev.h>
#include <libtransmission/torrent-files.h>
#include <libtransmission/types.h>
#include <libtransmission/utils-ev.h>

#include "local-data-test-utils.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace
{

// Exercises LocalData against real files in a sandbox.
// The test thread doubles as the session thread: marshaled functions
// queue up and run from pumpUntil().
class LocalDataWorkersTest : public tr::test::SandboxedTest
{
protected:
    static auto constexpr TorId = tr_torrent_id_t{ 7 };
    static auto constexpr BlockSize = size_t{ TrBlockSize };

    [[nodiscard]] tr::LocalData::Marshal marshal()
    {
        return [this](std::function<void()> fn) {
            {
                auto const lock = std::scoped_lock{ marshal_mutex_ };
                marshaled_.emplace_back(std::move(fn));
            }
            marshal_cv_.notify_all();
        };
    }

    // Run the marshaled functions, and the ones those marshal, until none is left.
    void runMarshaled()
    {
        for (;;) {
            auto fn = std::function<void()>{};
            {
                auto const lock = std::scoped_lock{ marshal_mutex_ };
                if (std::empty(marshaled_)) {
                    return;
                }
                fn = std::move(marshaled_.front());
                marshaled_.pop_front();
            }
            fn();
        }
    }

    // Run marshaled functions until `pred()` holds. False on timeout.
    template<typename Pred>
    [[nodiscard]] bool pumpUntil(Pred const& pred)
    {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 5 };

        for (;;) {
            runMarshaled();

            if (pred()) {
                return true;
            }

            auto lock = std::unique_lock{ marshal_mutex_ };
            if (!marshal_cv_.wait_until(lock, deadline, [this] { return !std::empty(marshaled_); })) {
                return pred();
            }
        }
    }

    // Lets the workers go, delivers every outstanding completion, and stops
    // the workers. Later ops run synchronously. Unlike a closing session,
    // it skips begin_shutdown(), so queued reads run instead of failing.
    void shutdown(tr::LocalData& local_data)
    {
        tr::detail::set_workers_paused(local_data, false);

        // An admin lane finishes a close without marshaling anything, so poll.
        auto const finished = [&] {
            runMarshaled();
            return local_data.try_finish_shutdown();
        };
        EXPECT_TRUE(tr::test::waitFor(finished, 5s)) << "Lost a disk IO op: LocalData still busy";
    }

    // Include every byte of the block index so misplaced blocks change the contents.
    [[nodiscard]] static uint8_t patternByte(size_t const byte) noexcept
    {
        auto const block = uint64_t{ byte / BlockSize };
        auto const shift = (byte % sizeof(block)) * 8U;
        return static_cast<uint8_t>(((byte * 31U) + 7U) ^ (block >> shift));
    }

    [[nodiscard]] static std::string patternString(size_t const begin, size_t const len)
    {
        auto str = std::string{};
        str.reserve(len);
        for (auto i = size_t{}; i < len; ++i) {
            str.push_back(static_cast<char>(patternByte(begin + i)));
        }
        return str;
    }

    // The block of pattern bytes that belongs at torrent byte `begin`.
    [[nodiscard]] static std::unique_ptr<tr::LocalData::BlockData> patternBlock(
        size_t const begin,
        size_t const len = BlockSize)
    {
        auto data = std::make_unique<tr::LocalData::BlockData>();
        data->resize(len);
        for (auto i = size_t{}; i < len; ++i) {
            data->data()[i] = patternByte(begin + i);
        }
        return data;
    }

    [[nodiscard]] std::string pathOf(std::string_view const subpath) const
    {
        return std::string{ sandboxDir() } + '/' + std::string{ subpath };
    }

    [[nodiscard]] std::string readFile(std::string_view const subpath) const
    {
        auto contents = std::vector<char>{};
        EXPECT_TRUE(tr_file_read(pathOf(subpath), contents));
        return { std::data(contents), std::size(contents) };
    }

    // Opens a torrent file into the pool, as a read through a worker would.
    void openInPool(tr_file_index_t const file_index, std::string_view const subpath)
    {
        auto error = tr_error{};
        auto const size = tr_sys_path_get_info(pathOf(subpath))->size;
        EXPECT_TRUE(open_files_.get(TorId, file_index, false, pathOf(subpath), tr_file_preallocation::None, size, error))
            << error;
    }

    // A descriptor whose files live in the sandbox. The files
    // themselves are created by whoever writes to them.
    [[nodiscard]] std::shared_ptr<tr::StorageDescriptor const> makeDescriptor(
        std::vector<std::pair<std::string_view, uint64_t>> const& files,
        uint32_t const piece_size) const
    {
        auto tf = tr_torrent_files{};
        auto sizes = std::vector<uint64_t>{};
        auto total = uint64_t{};
        for (auto const& [subpath, size] : files) {
            tf.add(subpath, size);
            sizes.push_back(size);
            total += size;
        }

        auto const block_info = tr_block_info{ total, piece_size };
        auto fpm = tr_file_piece_map{ block_info, sizes };
        auto wanted = tr_bitfield{ std::size(files) };
        wanted.set_has_all();

        return std::make_shared<tr::StorageDescriptor const>(
            tr::StorageDescriptor{ .id = TorId,
                                   .block_info = block_info,
                                   .files = std::make_shared<tr_torrent_files const>(std::move(tf)),
                                   .fpm = std::make_shared<tr_file_piece_map const>(std::move(fpm)),
                                   .files_wanted = std::move(wanted),
                                   .name = "test",
                                   .download_dir = tr::shared_string{ sandboxDir() },
                                   .incomplete_dir = {},
                                   .current_dir = tr::shared_string{ sandboxDir() },
                                   .preallocation = tr_file_preallocation::None,
                                   .partial_file_naming = false });
    }

    [[nodiscard]] auto makeLocalData(
        std::shared_ptr<tr::StorageDescriptor const> desc,
        size_t const n_workers = 2U,
        std::optional<size_t> const retained_bytes = {})
    {
        // Analyzer false positive: the descriptor moved into the lambda is still owned.
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
        auto local_data = std::make_unique<tr::LocalData>(open_files_, [desc = std::move(desc)](tr_torrent_id_t const id) {
            return id == TorId ? desc : nullptr;
        });
        if (retained_bytes) {
            local_data->set_retained_bytes(*retained_bytes);
        }
        local_data->start_workers(n_workers, marshal());
        return local_data;
    }

    struct ReadResult {
        bool done = false;
        tr_error error;
        std::string data;
    };

    static void fillReadResult(ReadResult& result, tr_error const& error, std::span<uint8_t const> const data)
    {
        result.done = true;
        result.error = error;
        if (!std::empty(data)) {
            result.data.assign(reinterpret_cast<char const*>(std::data(data)), std::size(data));
        }
    }

    // Read torrent bytes [begin, begin + len) into `result`.
    static void readInto(tr::LocalData& local_data, size_t const begin, size_t const len, ReadResult& result)
    {
        local_data.read(
            TorId,
            { .begin = begin, .end = begin + len },
            [&result](tr_torrent_id_t, tr_byte_span_t, tr_error const& error, std::span<uint8_t const> const data) {
                fillReadResult(result, error, data);
            });
    }

    // Write the blocks covering torrent bytes [begin, end).
    // Returns how many writes were issued.
    static size_t writeBlocks(
        tr::LocalData& local_data,
        size_t const begin,
        size_t const end,
        std::function<void()> const& on_done)
    {
        auto n_writes = size_t{};
        for (auto byte = begin; byte < end; byte += BlockSize) {
            auto const len = std::min(BlockSize, end - byte);
            local_data.write(
                TorId,
                { .begin = byte, .end = byte + len },
                patternBlock(byte, len),
                [on_done](tr_torrent_id_t, tr_byte_span_t, tr_error const& error) {
                    EXPECT_FALSE(error) << error;
                    on_done();
                });
            ++n_writes;
        }
        return n_writes;
    }

    tr_open_files open_files_;

private:
    std::mutex marshal_mutex_;
    std::condition_variable marshal_cv_;
    std::deque<std::function<void()>> marshaled_;
};

} // namespace

TEST_F(LocalDataWorkersTest, synchronousOperationsRunInline)
{
    auto const desc = makeDescriptor({ { "data.bin", BlockSize } }, BlockSize);
    auto current = desc;
    auto local_data = tr::LocalData{ open_files_,
                                     [&current](tr_torrent_id_t const id) { return id == TorId ? current : nullptr; } };

    auto wrote = false;
    writeBlocks(local_data, 0U, BlockSize, [&wrote] { wrote = true; });
    EXPECT_TRUE(wrote);
    EXPECT_EQ(0U, local_data.enqueued_write_bytes());

    auto read = ReadResult{};
    readInto(local_data, 0U, BlockSize, read);
    EXPECT_TRUE(read.done);
    EXPECT_FALSE(read.error) << read.error;
    EXPECT_EQ(patternString(0U, BlockSize), read.data);

    auto hashed = false;
    local_data.test_piece(
        TorId,
        0U,
        [&hashed](tr_torrent_id_t const tor_id, tr_piece_index_t const piece, tr_error const& error, auto const& hash) {
            EXPECT_EQ(TorId, tor_id);
            EXPECT_EQ(0U, piece);
            EXPECT_FALSE(error) << error;
            EXPECT_EQ(tr_sha1::digest(patternString(0U, BlockSize)), hash);
            hashed = true;
        });
    EXPECT_TRUE(hashed);

    // Move runs on_placed before on_move; empty parent skips the move.
    auto events = std::vector<std::string>{};
    auto moved_desc = std::make_shared<tr::StorageDescriptor>(*desc);
    moved_desc->download_dir = pathOf("moved");
    moved_desc->current_dir = pathOf("moved");
    local_data.move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("moved") }; },
          .on_placed =
              [&events, &current, &moved_desc](tr_torrent_id_t, std::string_view) {
                  current = moved_desc;
                  events.emplace_back("placed");
              },
          .on_done =
              [&events](tr_torrent_id_t, std::string_view, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  events.emplace_back("moved");
              } });
    EXPECT_EQ((std::vector<std::string>{ "placed", "moved" }), events);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("moved/data.bin")));

    auto skipped = false;
    local_data.move(
        TorId,
        { .parent = [] { return tr::LocalData::MoveTarget{}; },
          .on_placed = [](tr_torrent_id_t, std::string_view) { FAIL() << "a skipped move places nothing"; },
          .on_done =
              [&skipped](tr_torrent_id_t, std::string_view const parent, tr_error const& error) {
                  EXPECT_TRUE(parent.empty());
                  EXPECT_FALSE(error) << error;
                  skipped = true;
              } });
    EXPECT_TRUE(skipped);

    // A rejected rename leaves the disk alone; an accepted one renames inline.
    auto rejected = false;
    local_data.rename(
        TorId,
        { .oldpath = "data.bin"sv,
          .newname = "renamed.bin"sv,
          .check = [] { return tr_error::from_errno(EINVAL); },
          .on_done =
              [&rejected](tr_torrent_id_t, tr_error const& error) {
                  EXPECT_TRUE(error);
                  rejected = true;
              } });
    EXPECT_TRUE(rejected);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("moved/data.bin")));

    auto renamed = false;
    local_data.rename(
        TorId,
        { .oldpath = "data.bin"sv,
          .newname = "renamed.bin"sv,
          .check = [] { return tr_error{}; },
          .on_done =
              [&renamed](tr_torrent_id_t, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  renamed = true;
              } });
    EXPECT_TRUE(renamed);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("moved/renamed.bin")));

    auto removed_desc = std::make_shared<tr::StorageDescriptor>(*moved_desc);
    auto renamed_files = std::make_shared<tr_torrent_files>(*moved_desc->files);
    renamed_files->set_path(0U, "renamed.bin"sv);
    removed_desc->files = std::move(renamed_files);
    current = removed_desc;
    auto removed = false;
    local_data.remove(TorId, {}, [&removed](tr_torrent_id_t, tr_error const& error) {
        EXPECT_FALSE(error) << error;
        removed = true;
    });
    EXPECT_TRUE(removed);
    EXPECT_FALSE(tr_sys_path_exists(pathOf("moved/renamed.bin")));
}

TEST_F(LocalDataWorkersTest, failedPreallocationFailsTheWrite)
{
    auto const desc = std::make_shared<tr::StorageDescriptor>(*makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    desc->preallocation = tr_file_preallocation::Full;
    auto files = tr_open_files{ [](tr_sys_file_t, uint64_t, int, tr_error* const error) {
        return tr::test::failPreallocation(error, true);
    } };
    auto local_data = tr::LocalData{ files,
                                     [desc](tr_torrent_id_t) { return std::shared_ptr<tr::StorageDescriptor const>{ desc }; } };
    local_data.start_workers(2U, marshal());

    auto done = false;
    local_data.write(
        TorId,
        { .begin = 0U, .end = BlockSize },
        patternBlock(0U, BlockSize),
        [&done](tr_torrent_id_t, tr_byte_span_t, tr_error const& error) {
            EXPECT_TRUE(error.is_out_of_space()) << error;
            EXPECT_TRUE(error.message().contains("injected preallocation error")) << error;
            EXPECT_TRUE(error.message().contains("data.bin")) << error;
            done = true;
        });

    EXPECT_TRUE(pumpUntil([&done]() { return done; }));
    EXPECT_EQ(0U, local_data.enqueued_write_bytes());
    shutdown(local_data);
}

// Multiple workers writing different runs of the same torrent show up as one
// write entry in activity(), so shutdown status and logs don't overcount torrents.
TEST_F(LocalDataWorkersTest, activityCombinesConcurrentWritesOfTheSameTorrent)
{
    auto const desc = std::make_shared<tr::StorageDescriptor>(
        *makeDescriptor({ { "a.bin", 2U * BlockSize }, { "b.bin", BlockSize } }, BlockSize));
    desc->preallocation = tr_file_preallocation::Fast;

    auto mu = std::mutex{};
    auto cv = std::condition_variable{};
    auto arrived = size_t{};
    auto release = false;

    auto files = tr_open_files{ [&](tr_sys_file_t const fd, uint64_t const size, int const flags, tr_error* const error) {
        {
            auto lock = std::unique_lock{ mu };
            ++arrived;
            cv.notify_all();
            cv.wait(lock, [&release] { return release; });
        }
        return tr_sys_file_preallocate(fd, size, flags, error);
    } };
    auto local_data = tr::LocalData{ files,
                                     [desc](tr_torrent_id_t) { return std::shared_ptr<tr::StorageDescriptor const>{ desc }; } };
    local_data.start_workers(2U, marshal());

    auto n_done = size_t{};
    // Non-adjacent spans so each worker takes one run at the same time.
    writeBlocks(local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    writeBlocks(local_data, 2U * BlockSize, 3U * BlockSize, [&n_done] { ++n_done; });
    runMarshaled();

    {
        auto lock = std::unique_lock{ mu };
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&arrived] { return arrived == 2U; }));
    }

    auto const activity = local_data.activity();
    ASSERT_EQ(1U, std::size(activity.in_flight));
    EXPECT_EQ(tr_disk_activity::Op::Kind::Write, activity.in_flight.front().kind);
    EXPECT_EQ("test", activity.in_flight.front().torrent_name);
    EXPECT_EQ(2U * BlockSize, activity.in_flight.front().total);

    {
        auto const lock = std::scoped_lock{ mu };
        release = true;
    }
    cv.notify_all();

    EXPECT_TRUE(pumpUntil([&n_done]() { return n_done == 2U; }));
    shutdown(local_data);
}

TEST_F(LocalDataWorkersTest, failedReadsKeepTheSystemsMessage)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));
    ASSERT_TRUE(tr_sys_dir_create(pathOf("data.bin"), 0, 0700));

    // a directory fails the open on Windows and the read elsewhere
    auto const expected = [this] {
        auto error = tr_error{};
        if (auto const fd = tr_sys_file_open(pathOf("data.bin"), TR_SYS_FILE_READ, 0, &error); fd != TR_BAD_SYS_FILE) {
            auto byte = uint8_t{};
            std::ignore = tr_sys_file_read_at(fd, &byte, 1U, 0U, nullptr, &error);
            tr_sys_file_close(fd);
        }
        return error;
    }();
    if (!expected) {
        GTEST_SKIP() << "this filesystem can read a directory";
    }

    auto errors = std::vector<tr_error>{};
    local_data->read(TorId, { .begin = 0U, .end = BlockSize }, [&errors](auto, auto, tr_error const& error, auto) {
        errors.push_back(error);
    });
    local_data->test_piece(TorId, 0U, [&errors](auto, auto, tr_error const& error, auto) { errors.push_back(error); });

    EXPECT_TRUE(pumpUntil([&errors]() { return std::size(errors) == 2U; }));
    for (auto const& error : errors) {
        EXPECT_EQ(expected.code(), error.code()) << error;
        EXPECT_TRUE(error.message().contains(expected.message())) << error;
    }

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, blockPatternsAreDistinct)
{
    EXPECT_NE(patternString(0U, BlockSize), patternString(BlockSize, BlockSize));
    EXPECT_NE(patternString(0U, BlockSize), patternString(256U * BlockSize, BlockSize));
}

TEST_F(LocalDataWorkersTest, outOfOrderWritesPreserveBlockContents)
{
    static auto constexpr FileSize = (5U * BlockSize) + 127U;
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));
    auto const order = std::vector<size_t>{ 4U, 1U, 5U, 0U, 3U, 2U };
    auto n_done = size_t{};

    tr::detail::set_workers_paused(*local_data, true);
    for (auto const block : order) {
        auto const begin = block * BlockSize;
        writeBlocks(*local_data, begin, std::min(begin + BlockSize, FileSize), [&n_done] { ++n_done; });
    }
    tr::detail::set_workers_paused(*local_data, false);

    EXPECT_TRUE(pumpUntil([&n_done, &order]() { return n_done == std::size(order); }));
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));
    EXPECT_EQ(0U, local_data->enqueued_write_bytes());
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, writesLandOnDisk)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));

    auto n_done = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, FileSize, [&n_done] { ++n_done; });

    EXPECT_TRUE(pumpUntil([&n_done, n_writes]() { return n_done == n_writes; }));
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));
    EXPECT_EQ(0U, local_data->enqueued_write_bytes());
    EXPECT_EQ(n_writes, local_data->stats().blocks_written);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, adjacentWritesAreCombined)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));

    // Hold the workers so that every block is queued before any is taken.
    tr::detail::set_workers_paused(*local_data, true);
    auto n_done = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, FileSize, [&n_done] { ++n_done; });
    EXPECT_EQ(FileSize, local_data->enqueued_write_bytes());

    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&n_done, n_writes]() { return n_done == n_writes; }));

    // one write covered them all
    auto const stats = local_data->stats();
    EXPECT_EQ(1U, stats.write_runs);
    EXPECT_EQ(n_writes, stats.blocks_written);
    EXPECT_EQ(0U, local_data->enqueued_write_bytes());
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, gatheredWriteOfMoreBuffersThanOneCallTakesLands)
{
    // More buffers than one gathered write call takes, so the write needs several calls.
    static auto constexpr NBlocks = size_t{ 1100U };
    auto const desc = makeDescriptor({ { "data.bin", BlockSize * NBlocks } }, 4194304U);
    auto const data = patternString(0U, BlockSize * NBlocks);
    auto const bytes = std::span{ reinterpret_cast<uint8_t const*>(std::data(data)), std::size(data) };
    auto bufs = std::vector<std::span<uint8_t const>>{};
    for (auto offset = size_t{}; offset < std::size(bytes); offset += BlockSize) {
        bufs.push_back(bytes.subspan(offset, BlockSize));
    }

    EXPECT_FALSE(tr_ioWrite(*desc, open_files_, 0U, bufs));
    EXPECT_EQ(data, readFile("data.bin"));
}

TEST_F(LocalDataWorkersTest, gatheredWriteLandsBufferByBufferAcrossFiles)
{
    // Three buffers back to back. The middle one straddles the two files.
    static auto constexpr FileASize = size_t{ 5000U };
    static auto constexpr FileBSize = size_t{ 7000U };
    auto const desc = makeDescriptor({ { "a.bin", FileASize }, { "b.bin", FileBSize } }, 32768U);
    auto const data = patternString(0U, FileASize + FileBSize);
    auto const bytes = std::span{ reinterpret_cast<uint8_t const*>(std::data(data)), std::size(data) };
    auto const bufs = std::array{ bytes.first(3000U), bytes.subspan(3000U, 4000U), bytes.subspan(7000U) };

    EXPECT_FALSE(tr_ioWrite(*desc, open_files_, 0U, bufs));
    EXPECT_EQ(patternString(0U, FileASize), readFile("a.bin"));
    EXPECT_EQ(patternString(FileASize, FileBSize), readFile("b.bin"));
}

TEST_F(LocalDataWorkersTest, writesCrossFileBoundaries)
{
    static auto constexpr FileASize = size_t{ 10000U };
    static auto constexpr FileBSize = size_t{ 55536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "a.bin", FileASize }, { "b.bin", FileBSize } }, 32768U));

    // the first block straddles the two files
    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });

    EXPECT_TRUE(pumpUntil([&n_done]() { return n_done == 1U; }));
    EXPECT_EQ(patternString(0U, FileASize), readFile("a.bin"));
    EXPECT_EQ(patternString(FileASize, BlockSize - FileASize), readFile("b.bin"));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, writeCreatesTheFileAndItsDirs)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "sub/dir/data.bin", FileSize } }, 32768U));

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });

    EXPECT_TRUE(pumpUntil([&n_done]() { return n_done == 1U; }));
    EXPECT_EQ(1U, open_files_.take_files_created());
    EXPECT_EQ(patternString(0U, BlockSize), readFile("sub/dir/data.bin"));

    shutdown(*local_data);
}

// Each file's entry says where it is, and a partial file is found too.
TEST_F(LocalDataWorkersTest, filesAreLookedForInlineWithoutWorkers)
{
    ASSERT_TRUE(tr_file_save(pathOf("b.bin.part"), "x"));
    ASSERT_TRUE(tr_file_save(pathOf("c.bin"), "x"));
    auto const local_data = makeLocalData(
        makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize }, { "c.bin", BlockSize } }, BlockSize),
        0U);

    auto n_found = std::optional<size_t>{};
    local_data->find_files(TorId, false, [&n_found](tr_torrent_id_t, auto const found) {
        ASSERT_EQ(3U, std::size(found));
        EXPECT_FALSE(found[0]);
        ASSERT_TRUE(found[1]);
        EXPECT_TRUE(found[1]->is_partial);
        ASSERT_TRUE(found[2]);
        EXPECT_FALSE(found[2]->is_partial);
        n_found = std::size(found);
    });
    EXPECT_EQ(3U, n_found);

    // a torrent that's gone has no files
    n_found.reset();
    local_data->find_files(TorId + 1, false, [&n_found](tr_torrent_id_t, auto const found) { n_found = std::size(found); });
    EXPECT_EQ(0U, n_found);
}

// No write creates a zero-length file, so this does, with its dirs.
TEST_F(LocalDataWorkersTest, emptyFilesAreCreatedInlineWithoutWorkers)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize }, { "sub/empty", 0U } }, BlockSize), 0U);

    local_data->create_empty_files(TorId);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("sub/empty")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));
}

TEST_F(LocalDataWorkersTest, pieceIsHashedFromBufferedBlocks)
{
    static auto constexpr FileSize = size_t{ 65536U };
    static auto constexpr PieceSize = uint32_t{ 32768U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, PieceSize));

    auto n_done = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, PieceSize, [&n_done] { ++n_done; });
    EXPECT_TRUE(pumpUntil([&n_done, n_writes]() { return n_done == n_writes; }));

    // Corrupt the piece on disk. A hash that read it back would notice.
    auto const zeroes = std::string(PieceSize, '\0');
    createFileWithContents(pathOf("data.bin"), zeroes);

    auto hash = std::optional<tr_sha1_digest_t>{};
    local_data->test_piece(TorId, 0U, [&hash](tr_torrent_id_t, tr_piece_index_t, tr_error const&, auto found) {
        hash = found;
    });

    EXPECT_TRUE(pumpUntil([&hash]() { return hash.has_value(); }));
    ASSERT_TRUE(hash.has_value());
    EXPECT_EQ(tr_sha1::digest(patternString(0U, PieceSize)), *hash);

    auto const stats = local_data->stats();
    EXPECT_EQ(1U, stats.hashes_from_buffers);
    EXPECT_EQ(0U, stats.hashes_from_disk);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, pieceLargerThanTheRetainedCacheIsReadBack)
{
    static auto constexpr PieceSize = uint32_t{ 32768U };
    // a cache of one block can't hold a whole piece, so it keeps none of it
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", PieceSize } }, PieceSize), 1U, BlockSize);
    auto n_done = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, PieceSize, [&n_done] { ++n_done; });
    ASSERT_TRUE(pumpUntil([&n_done, n_writes]() { return n_done == n_writes; }));

    auto hash = std::optional<tr_sha1_digest_t>{};
    local_data->test_piece(TorId, 0U, [&hash](tr_torrent_id_t, tr_piece_index_t, tr_error const& error, auto found) {
        EXPECT_FALSE(error);
        hash = found;
    });
    ASSERT_TRUE(pumpUntil([&hash]() { return hash.has_value(); }));
    EXPECT_EQ(tr_sha1::digest(patternString(0U, PieceSize)), *hash);
    EXPECT_EQ(0U, local_data->stats().hashes_from_buffers);
    EXPECT_EQ(1U, local_data->stats().hashes_from_disk);
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, resizingRetainedCapacityEvictsOldestPiecesAndAllowsGrowth)
{
    static auto constexpr PieceSize = size_t{ 32768U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", 2U * PieceSize } }, PieceSize), 1U);
    auto const write_pieces = [&] {
        auto n_done = size_t{};
        auto const n_writes = writeBlocks(*local_data, 0U, 2U * PieceSize, [&n_done] { ++n_done; });
        EXPECT_TRUE(pumpUntil([&n_done, n_writes] { return n_done == n_writes; }));
    };
    auto const hash_pieces = [&] {
        for (auto piece = tr_piece_index_t{}; piece < 2U; ++piece) {
            auto hash = std::optional<tr_sha1_digest_t>{};
            local_data->test_piece(TorId, piece, [&hash](tr_torrent_id_t, tr_piece_index_t, tr_error const& error, auto found) {
                EXPECT_FALSE(error);
                hash = found;
            });
            ASSERT_TRUE(pumpUntil([&hash]() { return hash.has_value(); }));
            EXPECT_EQ(tr_sha1::digest(patternString(piece * PieceSize, PieceSize)), *hash);
            EXPECT_EQ(1U, local_data->stats().hashes_from_disk);
        }
    };

    write_pieces();
    local_data->set_retained_bytes(PieceSize);
    hash_pieces();
    EXPECT_EQ(1U, local_data->stats().hashes_from_buffers);

    local_data->set_retained_bytes(2U * PieceSize);
    write_pieces();
    hash_pieces();
    EXPECT_EQ(3U, local_data->stats().hashes_from_buffers);
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, pieceIsReadBackWhenItsBuffersAreGone)
{
    static auto constexpr FileSize = size_t{ 65536U };
    static auto constexpr PieceSize = uint32_t{ 32768U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, PieceSize));

    auto n_done = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, PieceSize, [&n_done] { ++n_done; });
    EXPECT_TRUE(pumpUntil([&n_done, n_writes]() { return n_done == n_writes; }));

    // closing the torrent drops its buffered blocks
    auto closed = false;
    local_data->close_torrent(TorId, [&closed](tr_torrent_id_t) { closed = true; });
    EXPECT_TRUE(pumpUntil([&closed]() { return closed; }));

    auto hash = std::optional<tr_sha1_digest_t>{};
    local_data->test_piece(TorId, 0U, [&hash](tr_torrent_id_t, tr_piece_index_t, tr_error const&, auto found) {
        hash = found;
    });

    EXPECT_TRUE(pumpUntil([&hash]() { return hash.has_value(); }));
    ASSERT_TRUE(hash.has_value());
    EXPECT_EQ(tr_sha1::digest(patternString(0U, PieceSize)), *hash);

    auto const stats = local_data->stats();
    EXPECT_EQ(0U, stats.hashes_from_buffers);
    EXPECT_EQ(1U, stats.hashes_from_disk);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, barriersWaitForWritesAndBlockLaterOps)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));

    // rule 3: the barrier waits for these...
    tr::detail::set_workers_paused(*local_data, true);
    auto order = std::vector<std::string>{};
    writeBlocks(*local_data, 0U, 2U * BlockSize, [&order] { order.emplace_back("write"); });

    // The move picks its dir when it starts.
    local_data->move(
        TorId,
        { .parent =
              [this, &order] {
                  order.emplace_back("parent");
                  return tr::LocalData::MoveTarget{ .parent = pathOf("new") };
              },
          .on_done = [&order](auto, auto, auto const&) { order.emplace_back("move"); } });

    // ...and this read waits for the barrier
    local_data->read(TorId, { .begin = 0U, .end = BlockSize }, [&order](auto, auto, auto const&, auto) {
        order.emplace_back("read");
    });

    // nothing has finished while the workers are held
    EXPECT_TRUE(std::empty(order));
    EXPECT_EQ(2U * BlockSize, local_data->enqueued_write_bytes());

    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&order]() { return std::size(order) == 5U; }));
    auto const expected = std::vector<std::string>{ "write", "write", "parent", "move", "read" };
    EXPECT_EQ(expected, order);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, moveLeavesTheDiskWorkToAWorker)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    auto const session_thread = std::this_thread::get_id();

    tr::detail::set_workers_paused(*local_data, true);
    auto events = std::vector<std::string>{};
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_placed =
              [this, &events, session_thread](auto, auto) {
                  EXPECT_TRUE(tr_sys_path_exists(pathOf("new/data.bin")));
                  EXPECT_EQ(session_thread, std::this_thread::get_id());
                  events.emplace_back("placed");
              },
          .on_done =
              [&events, session_thread](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  EXPECT_EQ(session_thread, std::this_thread::get_id());
                  events.emplace_back("moved");
              } });

    // the call returned without touching the disk
    EXPECT_TRUE(std::empty(events));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("data.bin")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("new/data.bin")));

    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&events]() { return std::size(events) == 2U; }));
    EXPECT_EQ((std::vector<std::string>{ "placed", "moved" }), events);
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, aFailedMoveReportsItAndReleasesTheOpsBehindIt)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("blocker"), "not a directory"sv));
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));

    auto order = std::vector<std::string>{};
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("blocker/new") }; },
          .on_placed = [](auto, auto) { FAIL() << "a failed move places nothing"; },
          .on_done =
              [&order](auto, auto, tr_error const& error) {
                  EXPECT_TRUE(error);
                  order.emplace_back("moved");
              } });
    local_data->close_torrent(TorId, [&order](tr_torrent_id_t) { order.emplace_back("closed"); });

    EXPECT_TRUE(pumpUntil([&order]() { return std::size(order) == 2U; }));
    EXPECT_EQ((std::vector<std::string>{ "moved", "closed" }), order);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("data.bin")));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, opsBehindAMoveFindTheNewLocation)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const before = makeDescriptor({ { "data.bin", BlockSize } }, BlockSize);
    auto after = std::make_shared<tr::StorageDescriptor>(*before);
    after->download_dir = pathOf("new");
    after->current_dir = pathOf("new");

    auto current = std::shared_ptr<tr::StorageDescriptor const>{ before };
    auto local_data = tr::LocalData{ open_files_, [&current](tr_torrent_id_t) { return current; } };
    local_data.start_workers(2U, marshal());

    local_data.close_torrent(TorId);
    local_data.move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_placed = [&current, &after](auto, auto) { current = after; } });

    auto result = ReadResult{};
    readInto(local_data, 0U, BlockSize, result);

    EXPECT_TRUE(pumpUntil([&result]() { return result.done; }));
    EXPECT_FALSE(result.error) << result.error;
    EXPECT_EQ(patternString(0U, BlockSize), result.data);

    shutdown(local_data);
}

TEST_F(LocalDataWorkersTest, renameChecksFirstAndLeavesTheDiskWorkToAWorker)
{
    ASSERT_TRUE(tr_file_save(pathOf("old.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeLocalData(makeDescriptor({ { "old.bin", BlockSize } }, BlockSize));

    tr::detail::set_workers_paused(*local_data, true);
    auto checked = false;
    auto renamed = false;
    local_data->rename(
        TorId,
        { .oldpath = "old.bin",
          .newname = "new.bin",
          .check =
              [&checked] {
                  checked = true;
                  return tr_error{};
              },
          .on_done =
              [&renamed](tr_torrent_id_t, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  renamed = true;
              } });

    EXPECT_TRUE(checked);
    EXPECT_FALSE(renamed);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("old.bin")));

    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&renamed]() { return renamed; }));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("old.bin")));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("new.bin")));

    // a failed check never reaches the disk
    auto rejected = false;
    local_data->rename(
        TorId,
        { .oldpath = "new.bin",
          .newname = "newer.bin",
          .check = [] { return tr_error::from_errno(EINVAL); },
          .on_done =
              [&rejected](tr_torrent_id_t, tr_error const& error) {
                  EXPECT_TRUE(error);
                  rejected = true;
              } });
    EXPECT_TRUE(rejected);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("new.bin")));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, closingATorrentLeavesTheClosesToALane)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    openInPool(0U, "data.bin");
    auto const file = std::weak_ptr{ open_files_.get(TorId, 0U, false) };
    ASSERT_FALSE(file.expired());

    // The barrier is done at once: the pool has let go of the file...
    tr::detail::set_workers_paused(*local_data, true);
    auto closed = false;
    local_data->close_torrent(TorId, [&closed](tr_torrent_id_t) { closed = true; });
    EXPECT_TRUE(closed);
    EXPECT_FALSE(open_files_.get(TorId, 0U, false));

    // ...which stays open until a lane gets to it
    EXPECT_FALSE(file.expired());

    // a removal enqueued later finds it closed
    auto was_closed = std::optional<bool>{};
    auto removed = false;
    local_data->remove(
        TorId,
        [&file, &was_closed](std::string_view const filename, tr_error* const error) {
            was_closed = file.expired();
            return tr_sys_path_remove(filename, error);
        },
        [&removed](tr_torrent_id_t, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            removed = true;
        });
    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&removed]() { return removed; }));
    EXPECT_EQ(std::optional{ true }, was_closed);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, shutdownClosesTheFilesLeftToALane)
{
    ASSERT_TRUE(tr_file_save(pathOf("a.bin"), patternString(0U, BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("b.bin"), patternString(BlockSize, BlockSize)));
    auto const local_data = makeLocalData(makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize } }, BlockSize));
    openInPool(0U, "a.bin");
    openInPool(1U, "b.bin");
    auto const a = std::weak_ptr{ open_files_.get(TorId, 0U, false) };
    auto const b = std::weak_ptr{ open_files_.get(TorId, 1U, false) };

    // closing one file leaves the other in the pool
    tr::detail::set_workers_paused(*local_data, true);
    auto closed = false;
    local_data->close_file(TorId, 0U, [&closed](tr_torrent_id_t) { closed = true; });
    EXPECT_TRUE(closed);
    EXPECT_FALSE(open_files_.get(TorId, 0U, false));
    EXPECT_TRUE(open_files_.get(TorId, 1U, false));
    EXPECT_FALSE(a.expired());

    local_data->begin_shutdown();
    shutdown(*local_data);
    EXPECT_TRUE(a.expired());
    EXPECT_FALSE(b.expired());
}

TEST_F(LocalDataWorkersTest, adminOpPendingCoversWholeTorrentBarriers)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    EXPECT_FALSE(local_data->admin_op_pending(TorId));

    // a write in flight makes the close of its file wait in the queue...
    tr::detail::set_workers_paused(*local_data, true);
    writeBlocks(*local_data, 0U, BlockSize, [] {});
    auto closed = false;
    local_data->close_file(TorId, 0U, [&closed](tr_torrent_id_t) { closed = true; });
    EXPECT_FALSE(closed);

    // ...and a queued close of one file doesn't count
    EXPECT_FALSE(local_data->admin_op_pending(TorId));

    auto moved = false;
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_done = [&moved](auto, auto, tr_error const&) { moved = true; } });
    EXPECT_TRUE(local_data->admin_op_pending(TorId));

    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&moved]() { return moved; }));
    EXPECT_FALSE(local_data->admin_op_pending(TorId));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, shutdownFinishesAMoveInFlight)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));

    auto events = std::vector<std::string>{};
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_placed = [&events](auto, auto) { events.emplace_back("placed"); },
          .on_done = [&events](auto, auto, tr_error const&) { events.emplace_back("moved"); } });

    local_data->begin_shutdown();
    shutdown(*local_data);
    EXPECT_EQ((std::vector<std::string>{ "placed", "moved" }), events);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("new/data.bin")));
}

TEST_F(LocalDataWorkersTest, closingAFileWaitsOnlyForOpsThatTouchIt)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize } }, BlockSize), 1U);

    // a write to a.bin is in flight...
    tr::detail::set_workers_paused(*local_data, true);
    auto events = std::vector<std::string>{};
    writeBlocks(*local_data, 0U, BlockSize, [&events] { events.emplace_back("wrote a.bin"); });

    // ...so closing b.bin runs at once, while closing a.bin waits
    auto b_closed = false;
    local_data->close_file(TorId, 1U, [&b_closed](tr_torrent_id_t) { b_closed = true; });
    EXPECT_TRUE(b_closed);
    auto a_closed = false;
    local_data->close_file(TorId, 0U, [&a_closed, &events](tr_torrent_id_t) {
        a_closed = true;
        events.emplace_back("closed a.bin");
    });
    EXPECT_FALSE(a_closed);

    // ...and the queued close of a.bin does not hold back a read of b.bin.
    // With one worker, reads take their turn before writes, so the read of
    // b.bin finishes ahead of a.bin's write and close.
    ASSERT_TRUE(tr_file_save(pathOf("b.bin"), patternString(BlockSize, BlockSize)));
    local_data->read(TorId, { .begin = BlockSize, .end = 2U * BlockSize }, [&events](auto, auto, auto const& error, auto) {
        EXPECT_FALSE(error) << error;
        events.emplace_back("read b.bin");
    });
    runMarshaled();

    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&events]() { return std::size(events) == 3U; }));
    EXPECT_EQ((std::vector<std::string>{ "read b.bin", "wrote a.bin", "closed a.bin" }), events);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, secondWriteOfABlockInFlightFails)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", 2U * BlockSize } }, 32768U));

    tr::detail::set_workers_paused(*local_data, true);
    auto n_written = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_written] { ++n_written; });

    // the copy fails at once and does not join the queue
    auto code = std::optional<tr_error::code_t>{};
    local_data->write(
        TorId,
        { .begin = 0U, .end = BlockSize },
        patternBlock(0U),
        [&code](tr_torrent_id_t, tr_byte_span_t, tr_error const& error) { code = error.code(); });
    EXPECT_EQ(EINVAL, code);
    EXPECT_EQ(BlockSize, local_data->enqueued_write_bytes());

    // the first write still lands, and the gate still drains
    tr::detail::set_workers_paused(*local_data, false);
    EXPECT_TRUE(pumpUntil([&n_written]() { return n_written == 1U; }));
    EXPECT_EQ(0U, local_data->enqueued_write_bytes());
    auto closed = false;
    local_data->close_torrent(TorId, [&closed](tr_torrent_id_t) { closed = true; });
    EXPECT_TRUE(pumpUntil([&closed]() { return closed; }));
    EXPECT_EQ(patternString(0U, BlockSize), readFile("data.bin").substr(0U, BlockSize));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, combinedWritesDeliverEveryCallbackBeforeAQueuedBarrier)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", 2U * BlockSize } }, 32768U), 1U);
    auto n_done = size_t{};
    auto closed = false;

    tr::detail::set_workers_paused(*local_data, true);
    writeBlocks(*local_data, 0U, 2U * BlockSize, [&] {
        EXPECT_FALSE(closed);
        if (++n_done == 1U) {
            local_data->close_torrent(TorId, [&](tr_torrent_id_t) {
                EXPECT_EQ(2U, n_done);
                closed = true;
            });
        }
    });
    tr::detail::set_workers_paused(*local_data, false);

    EXPECT_TRUE(pumpUntil([&closed]() { return closed; }));
    EXPECT_EQ(2U, n_done);
    EXPECT_EQ(1U, local_data->stats().write_runs);
    EXPECT_EQ(2U, local_data->stats().blocks_written);
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, combinedWritesDeliverEveryCallbackBeforeAQueuedFileClose)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", 2U * BlockSize } }, 32768U), 1U);
    auto n_done = size_t{};
    auto closed = false;

    tr::detail::set_workers_paused(*local_data, true);
    writeBlocks(*local_data, 0U, 2U * BlockSize, [&] {
        EXPECT_FALSE(closed);
        if (++n_done == 1U) {
            local_data->close_file(TorId, 0U, [&](tr_torrent_id_t) {
                EXPECT_EQ(2U, n_done);
                closed = true;
            });
        }
    });
    tr::detail::set_workers_paused(*local_data, false);

    EXPECT_TRUE(pumpUntil([&closed]() { return closed; }));
    EXPECT_EQ(2U, n_done);
    EXPECT_EQ(1U, local_data->stats().write_runs);
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, emptyWriteSucceedsBesideAWriteInFlight)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, 32768U), 1U);
    auto n_done = size_t{};

    tr::detail::set_workers_paused(*local_data, true);
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });

    // an empty span at the same offset has nothing to write
    auto empty_done = false;
    local_data->write(
        TorId,
        { .begin = 0U, .end = 0U },
        std::make_unique<tr::LocalData::BlockData>(),
        [&empty_done](tr_torrent_id_t, tr_byte_span_t, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            empty_done = true;
        });
    EXPECT_TRUE(empty_done);
    tr::detail::set_workers_paused(*local_data, false);

    EXPECT_TRUE(pumpUntil([&n_done]() { return n_done == 1U; }));
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, shutdownDeliversEveryCallback)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));

    auto n_done = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, FileSize, [&n_done] { ++n_done; });

    // LocalData can't finish shutting down until every callback is delivered
    local_data->begin_shutdown();
    shutdown(*local_data);
    EXPECT_EQ(n_writes, n_done);
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));
}

TEST_F(LocalDataWorkersTest, missingTorrentWriteFailsCleanly)
{
    auto const local_data = makeLocalData(nullptr);

    auto done = false;
    auto failed = false;
    local_data
        ->write(3, { .begin = 0U, .end = BlockSize }, patternBlock(0U), [&done, &failed](auto, auto, tr_error const& error) {
            done = true;
            failed = !!error;
        });

    EXPECT_TRUE(pumpUntil([&done]() { return done; }));
    EXPECT_TRUE(failed);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, writePastTheTorrentFailsCleanly)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));

    auto done = false;
    auto failed = false;
    local_data->write(
        TorId,
        { .begin = FileSize - 100U, .end = FileSize - 100U + BlockSize },
        patternBlock(FileSize - 100U),
        [&done, &failed](auto, auto, tr_error const& error) {
            done = true;
            failed = !!error;
        });

    EXPECT_TRUE(pumpUntil([&done]() { return done; }));
    EXPECT_TRUE(failed);
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, unwritableFileFailsTheWrite)
{
    static auto constexpr FileSize = size_t{ 65536U };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 32768U));

    // Nobody can open a directory for writing, on any platform or as root.
    ASSERT_TRUE(tr_sys_dir_create(pathOf("data.bin"), 0, 0700));

    auto done = false;
    auto failed = false;
    local_data->write(
        TorId,
        { .begin = 0U, .end = BlockSize },
        patternBlock(0U),
        [&done, &failed](auto, auto, tr_error const& error) {
            done = true;
            failed = !!error;
        });

    EXPECT_TRUE(pumpUntil([&done]() { return done; }));
    EXPECT_TRUE(failed);

    // a failed write counts for nothing
    auto const stats = local_data->stats();
    EXPECT_EQ(0U, stats.write_runs);
    EXPECT_EQ(0U, stats.blocks_written);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, readCompletesLaterFromAWorker)
{
    static auto constexpr FileSize = size_t{ 4U * BlockSize };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 2U * BlockSize));
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, FileSize)));

    auto result = ReadResult{};
    readInto(*local_data, BlockSize, BlockSize, result);
    EXPECT_FALSE(result.done);

    EXPECT_TRUE(pumpUntil([&result]() { return result.done; }));
    EXPECT_FALSE(result.error) << result.error;
    EXPECT_EQ(patternString(BlockSize, BlockSize), result.data);

    auto const stats = local_data->stats();
    EXPECT_EQ(1U, stats.read_runs);
    EXPECT_EQ(1U, stats.blocks_read);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, adjacentReadsAreCombined)
{
    static auto constexpr NBlocks = size_t{ 8U };
    static auto constexpr FileSize = NBlocks * BlockSize;
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, 4U * BlockSize));
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, FileSize)));

    // reads issued in one pass, out of order...
    auto results = std::vector<ReadResult>(NBlocks);
    for (auto const block : { 5U, 0U, 7U, 2U, 1U, 6U, 3U, 4U }) {
        readInto(*local_data, block * BlockSize, BlockSize, results[block]);
    }

    EXPECT_TRUE(pumpUntil([&results]() { return std::ranges::all_of(results, &ReadResult::done); }));
    for (auto block = size_t{}; block < NBlocks; ++block) {
        EXPECT_FALSE(results[block].error) << results[block].error;
        EXPECT_EQ(patternString(block * BlockSize, BlockSize), results[block].data) << block;
    }

    // ...come off the disk as one
    auto const stats = local_data->stats();
    EXPECT_EQ(1U, stats.read_runs);
    EXPECT_EQ(NBlocks, stats.blocks_read);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, duplicateReadsShareOneDiskRead)
{
    static auto constexpr FileSize = size_t{ 2U * BlockSize };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, BlockSize));
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, FileSize)));

    // two peers asking for the same block
    auto results = std::vector<ReadResult>(2U);
    for (auto& result : results) {
        readInto(*local_data, BlockSize, BlockSize, result);
    }

    EXPECT_TRUE(pumpUntil([&results]() { return std::ranges::all_of(results, &ReadResult::done); }));
    for (auto const& result : results) {
        EXPECT_FALSE(result.error) << result.error;
        EXPECT_EQ(patternString(BlockSize, BlockSize), result.data);
    }

    auto const stats = local_data->stats();
    EXPECT_EQ(1U, stats.read_runs);
    EXPECT_EQ(2U, stats.blocks_read);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, failedReadDoesNotFailItsNeighbor)
{
    // a.bin is on disk, b.bin isn't
    auto const local_data = makeLocalData(makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize } }, BlockSize));
    ASSERT_TRUE(tr_file_save(pathOf("a.bin"), patternString(0U, BlockSize)));

    // adjacent, so they're tried as one read first
    auto a = ReadResult{};
    auto b = ReadResult{};
    readInto(*local_data, 0U, BlockSize, a);
    readInto(*local_data, BlockSize, BlockSize, b);

    EXPECT_TRUE(pumpUntil([&a, &b]() { return a.done && b.done; }));
    EXPECT_FALSE(a.error) << a.error;
    EXPECT_EQ(patternString(0U, BlockSize), a.data);
    EXPECT_TRUE(b.error);
    EXPECT_TRUE(std::empty(b.data));

    auto const stats = local_data->stats();
    EXPECT_EQ(1U, stats.read_runs);
    EXPECT_EQ(1U, stats.blocks_read);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, barriersWaitForReadsAndHoldBackLaterOnes)
{
    static auto constexpr FileSize = size_t{ 2U * BlockSize };
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", FileSize } }, BlockSize));
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, FileSize)));

    auto events = std::vector<std::string>{};
    local_data->read(TorId, { .begin = 0U, .end = BlockSize }, [&events](auto, auto, tr_error const& error, auto) {
        EXPECT_FALSE(error) << error;
        events.emplace_back("read before");
    });
    local_data->close_torrent(TorId, [&events](tr_torrent_id_t) { events.emplace_back("closed"); });
    local_data->read(TorId, { .begin = BlockSize, .end = FileSize }, [&events](auto, auto, tr_error const& error, auto) {
        EXPECT_FALSE(error) << error;
        events.emplace_back("read after");
    });
    EXPECT_TRUE(std::empty(events));

    EXPECT_TRUE(pumpUntil([&events]() { return std::size(events) == 3U; }));
    EXPECT_EQ((std::vector<std::string>{ "read before", "closed", "read after" }), events);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, shutdownCancelsReadsThatCompletionsStart)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize } }, BlockSize));
    ASSERT_TRUE(tr_file_save(pathOf("a.bin"), patternString(0U, BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("b.bin"), patternString(BlockSize, BlockSize)));

    // a.bin's completion starts a read of b.bin, as a peer refilling its
    // output buffer does
    auto a = ReadResult{};
    auto b = ReadResult{};
    local_data->read(
        TorId,
        { .begin = 0U, .end = BlockSize },
        [&local_data, &a, &b](tr_torrent_id_t, tr_byte_span_t, tr_error const&, auto) {
            a.done = true;
            readInto(*local_data, BlockSize, BlockSize, b);
        });

    // ...which a closing session cancels, whether or not a.bin's read ran
    local_data->begin_shutdown();
    shutdown(*local_data);
    EXPECT_TRUE(a.done);
    EXPECT_TRUE(b.done);
    EXPECT_EQ(ECANCELED, b.error.code()) << b.error;
}

TEST_F(LocalDataWorkersTest, queuedHashWaitsForAWriteThatOverlapsIt)
{
    // Piece 0 is blocks 0-2: a.bin, then the start of b.bin. One worker, so
    // the write of block 0 is delivered before the write of block 2.
    auto const local_data = makeLocalData(
        makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", 2U * BlockSize } }, 3U * BlockSize),
        1U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::hours{ 1 } });

    auto events = std::vector<std::string>{};
    auto const on_write = [&events](std::string_view const event) {
        return [&events, event](tr_torrent_id_t, tr_byte_span_t, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            events.emplace_back(event);
        };
    };

    // Closing a.bin waits for block 0's write, and holds back the hash of
    // piece 0. The write of block 2 is in b.bin, so it goes ahead.
    tr::detail::set_workers_paused(*local_data, true);
    local_data->write(TorId, { .begin = 0U, .end = BlockSize }, patternBlock(0U), on_write("wrote block 0"));
    local_data->close_file(TorId, 0U, [&events](tr_torrent_id_t) { events.emplace_back("closed a.bin"); });
    local_data->test_piece(TorId, 0U, [&events](auto, auto, auto const&, auto) { events.emplace_back("hashed"); });
    local_data->write(
        TorId,
        { .begin = 2U * BlockSize, .end = 3U * BlockSize },
        patternBlock(2U * BlockSize),
        on_write("wrote block 2"));
    tr::detail::set_workers_paused(*local_data, false);

    // The close brings the hash up while block 2 is still being written.
    // The hash waits for that write instead of reading under it.
    EXPECT_TRUE(pumpUntil([&events]() { return std::size(events) == 4U; }));
    EXPECT_EQ((std::vector<std::string>{ "wrote block 0", "closed a.bin", "wrote block 2", "hashed" }), events);

    local_data->end_write_hold();
    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, hashesTakeTurnsWithReadsAndWrites)
{
    // Pieces 0-2 are already on disk, so they are hashed from disk.
    // Piece 3 is written. One worker, so the callbacks arrive in the order
    // the worker took the ops.
    auto const local_data = makeLocalData(
        makeDescriptor(
            { { "a.bin", BlockSize }, { "b.bin", BlockSize }, { "c.bin", BlockSize }, { "d.bin", BlockSize } },
            BlockSize),
        1U);
    ASSERT_TRUE(tr_file_save(pathOf("a.bin"), patternString(0U, BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("b.bin"), patternString(BlockSize, BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("c.bin"), patternString(2U * BlockSize, BlockSize)));

    auto events = std::vector<std::string>{};
    auto const hash_piece = [&local_data, &events](tr_piece_index_t const piece) {
        local_data->test_piece(TorId, piece, [&events](auto, tr_piece_index_t const hashed, tr_error const& error, auto) {
            EXPECT_FALSE(error) << error;
            events.emplace_back(fmt::format("hashed {}", hashed));
        });
    };

    // two hashes waiting, then a read and a write
    tr::detail::set_workers_paused(*local_data, true);
    hash_piece(0U);
    hash_piece(1U);
    local_data->read(TorId, { .begin = 2U * BlockSize, .end = 3U * BlockSize }, [&events](auto, auto, auto const& error, auto) {
        EXPECT_FALSE(error) << error;
        events.emplace_back("read");
    });
    writeBlocks(*local_data, 3U * BlockSize, 4U * BlockSize, [&events] { events.emplace_back("wrote"); });
    runMarshaled();
    tr::detail::set_workers_paused(*local_data, false);

    // the second hash waits for its next turn
    EXPECT_TRUE(pumpUntil([&events]() { return std::size(events) == 4U; }));
    EXPECT_EQ((std::vector<std::string>{ "hashed 0", "read", "wrote", "hashed 1" }), events);

    shutdown(*local_data);
}

// ---

namespace
{

// Exercises the threaded backend with its threads' work done on the test
// thread, so that a test can say which thread goes next, or let a seed say.
class LocalDataThreadlessTest : public LocalDataWorkersTest
{
protected:
    using DiskThread = tr::detail::DiskThread;

    [[nodiscard]] auto makeThreadless(
        tr::LocalData::DescriptorProvider provider,
        size_t const n_workers = 2U,
        uint32_t const seed = 1U)
    {
        auto local_data = std::make_unique<tr::LocalData>(open_files_, std::move(provider));
        tr::detail::start_threadless(*local_data, n_workers, seed, marshal());
        return local_data;
    }

    [[nodiscard]] auto makeThreadless(
        std::shared_ptr<tr::StorageDescriptor const> desc,
        size_t const n_workers = 2U,
        uint32_t const seed = 1U)
    {
        return makeThreadless(
            [desc = std::move(desc)](tr_torrent_id_t const id) { return id == TorId ? desc : nullptr; },
            n_workers,
            seed);
    }

    // A copy of `desc` for another torrent, with its files under `subdir`.
    [[nodiscard]] std::shared_ptr<tr::StorageDescriptor const> inDir(
        tr::StorageDescriptor const& desc,
        tr_torrent_id_t const id,
        std::string_view const subdir) const
    {
        auto copy = std::make_shared<tr::StorageDescriptor>(desc);
        copy->id = id;
        copy->download_dir = pathOf(subdir);
        copy->current_dir = pathOf(subdir);
        return copy;
    }

    // Like tr_file_save(), but makes the file's dir too.
    void saveFile(std::string_view const subpath, std::string_view const contents) const
    {
        auto const path = pathOf(subpath);
        ASSERT_TRUE(tr_sys_dir_create(tr_sys_path_dirname(path), TR_SYS_DIR_CREATE_PARENTS, 0700));
        ASSERT_TRUE(tr_file_save(path, contents));
    }
};

} // namespace

TEST_F(LocalDataThreadlessTest, workWaitsForTheSessionThread)
{
    static auto constexpr FileSize = 2U * BlockSize;
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, BlockSize));

    // the first write's callback enqueues the second write
    auto events = std::vector<std::string>{};
    writeBlocks(*local_data, 0U, BlockSize, [&local_data, &events] {
        events.emplace_back("first");
        writeBlocks(*local_data, BlockSize, FileSize, [&events] { events.emplace_back("second"); });

        // which doesn't run inside this callback...
        EXPECT_EQ(1U, std::size(events));
        EXPECT_EQ(BlockSize, local_data->enqueued_write_bytes());
    });

    // ...as the first didn't run inside the call that enqueued it
    EXPECT_TRUE(std::empty(events));
    EXPECT_EQ(BlockSize, local_data->enqueued_write_bytes());
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));

    runMarshaled();
    EXPECT_EQ((std::vector<std::string>{ "first", "second" }), events);
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));
    EXPECT_EQ(0U, local_data->enqueued_write_bytes());

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aSeedReplaysItsSchedule)
{
    static auto constexpr OtherId = tr_torrent_id_t{ TorId + 1 };
    static auto constexpr NWritten = size_t{ 8U };
    static auto constexpr NRead = size_t{ 3U };

    // Eight blocks to write in two files, then three files to read.
    auto const layout = makeDescriptor(
        { { "w0.bin", 4U * BlockSize },
          { "w1.bin", 4U * BlockSize },
          { "r0.bin", BlockSize },
          { "r1.bin", BlockSize },
          { "r2.bin", BlockSize } },
        BlockSize);

    // Writes, hashes, reads, a file close, and a move on one torrent, with
    // another torrent's move and removal on the lanes. Returns the
    // callbacks in the order they arrived.
    auto n_runs = size_t{};
    auto const run = [this, &layout, &n_runs](uint32_t const seed) {
        auto const dir = fmt::format("run-{}", n_runs++);
        auto const mine = inDir(*layout, TorId, dir + "/mine");
        auto const theirs = inDir(*layout, OtherId, dir + "/theirs");
        for (auto file = size_t{}; file < NRead; ++file) {
            auto const begin = (NWritten + file) * BlockSize;
            saveFile(fmt::format("{}/mine/r{}.bin", dir, file), patternString(begin, BlockSize));
            saveFile(fmt::format("{}/theirs/r{}.bin", dir, file), patternString(begin, BlockSize));
        }

        auto files = tr_open_files{};
        auto local_data = tr::LocalData{ files,
                                         [mine, theirs](tr_torrent_id_t const id) { return id == TorId ? mine : theirs; } };
        tr::detail::start_threadless(local_data, 3U, seed, marshal());

        auto events = std::vector<std::string>{};

        // each block is hashed once it is written, as a torrent's pieces are
        for (auto const block : { 5U, 0U, 7U, 2U, 1U, 6U, 3U, 4U }) {
            local_data.write(
                TorId,
                { .begin = block * BlockSize, .end = (block + 1U) * BlockSize },
                patternBlock(block * BlockSize),
                [&local_data, &events, block](tr_torrent_id_t, tr_byte_span_t, tr_error const& error) {
                    EXPECT_FALSE(error) << error;
                    events.emplace_back(fmt::format("wrote {}", block));
                    local_data.test_piece(TorId, block, [&events, block](auto, auto, tr_error const& hash_error, auto hash) {
                        EXPECT_FALSE(hash_error) << hash_error;
                        EXPECT_EQ(tr_sha1::digest(patternString(block * BlockSize, BlockSize)), hash);
                        events.emplace_back(fmt::format("hashed {}", block));
                    });
                });
        }

        for (auto file = size_t{}; file < NRead; ++file) {
            auto const begin = (NWritten + file) * BlockSize;
            local_data.read(
                TorId,
                { .begin = begin, .end = begin + BlockSize },
                [&events, file](tr_torrent_id_t, tr_byte_span_t, tr_error const& error, auto) {
                    EXPECT_FALSE(error) << error;
                    events.emplace_back(fmt::format("read {}", file));
                });
        }

        local_data.close_file(TorId, 1U, [&events](tr_torrent_id_t) { events.emplace_back("closed w1.bin"); });

        local_data.move(
            OtherId,
            { .parent = [this, &dir] { return tr::LocalData::MoveTarget{ .parent = pathOf(dir + "/theirs-moved") }; },
              .on_done =
                  [&local_data, &events](tr_torrent_id_t, std::string_view, tr_error const& error) {
                      EXPECT_FALSE(error) << error;
                      events.emplace_back("moved theirs");
                      local_data.remove(OtherId, {}, [&events](tr_torrent_id_t, tr_error const&) {
                          events.emplace_back("removed theirs");
                      });
                  } });

        runMarshaled();

        // the move waits for everything before it on its torrent
        local_data.move(
            TorId,
            { .parent = [this, &dir] { return tr::LocalData::MoveTarget{ .parent = pathOf(dir + "/mine-moved") }; },
              .on_done =
                  [&events](tr_torrent_id_t, std::string_view, tr_error const& error) {
                      EXPECT_FALSE(error) << error;
                      events.emplace_back("moved mine");
                  } });
        runMarshaled();

        EXPECT_EQ((2U * NWritten) + NRead + 4U, std::size(events));
        EXPECT_EQ(patternString(0U, 4U * BlockSize), readFile(dir + "/mine-moved/w0.bin"));
        EXPECT_EQ(patternString(4U * BlockSize, 4U * BlockSize), readFile(dir + "/mine-moved/w1.bin"));
        shutdown(local_data);
        return events;
    };

    // one seed, one schedule
    auto const first = run(7U);
    EXPECT_EQ(first, run(7U));

    // other seeds, other schedules
    auto differs = false;
    for (auto seed = uint32_t{ 8U }; !differs && seed < 16U; ++seed) {
        differs = run(seed) != first;
    }
    EXPECT_TRUE(differs);
}

TEST_F(LocalDataThreadlessTest, writesFinishOutOfOrder)
{
    // one block per file
    static auto constexpr NWrites = size_t{ 8U };
    auto files = std::vector<std::pair<std::string, uint64_t>>{};
    for (auto i = size_t{}; i < NWrites; ++i) {
        files.emplace_back(fmt::format("{}.bin", i), BlockSize);
    }
    auto const desc = makeDescriptor(
        std::vector<std::pair<std::string_view, uint64_t>>(std::begin(files), std::end(files)),
        BlockSize);

    // Workers take the writes in disk order, and whichever finishes first
    // is delivered first. One seed can leave them in order by chance. It
    // can't do that for every seed.
    auto reordered = false;
    for (auto seed = uint32_t{ 1U }; !reordered && seed <= 16U; ++seed) {
        auto const local_data = makeThreadless(desc, 4U, seed);

        auto order = std::vector<size_t>{};
        for (auto block = size_t{}; block < NWrites; ++block) {
            writeBlocks(*local_data, block * BlockSize, (block + 1U) * BlockSize, [&order, block] { order.push_back(block); });
        }

        runMarshaled();
        ASSERT_EQ(NWrites, std::size(order));
        reordered = !std::ranges::is_sorted(order);
        shutdown(*local_data);
    }

    EXPECT_TRUE(reordered);
}

TEST_F(LocalDataThreadlessTest, writesIntoOneFileGoOneAtATimeInDiskOrder)
{
    static auto constexpr NWrites = size_t{ 8U };
    auto const desc = makeDescriptor({ { "data.bin", 2U * NWrites * BlockSize } }, BlockSize);

    for (auto seed = uint32_t{ 1U }; seed <= 16U; ++seed) {
        auto const local_data = makeThreadless(desc, 4U, seed);

        // every other block, so that no two writes are combined
        auto order = std::vector<size_t>{};
        for (auto block = size_t{}; block < 2U * NWrites; block += 2U) {
            writeBlocks(*local_data, block * BlockSize, (block + 1U) * BlockSize, [&order, block] { order.push_back(block); });
        }

        runMarshaled();
        ASSERT_EQ(NWrites, std::size(order));
        EXPECT_TRUE(std::ranges::is_sorted(order)) << "seed " << seed;
        EXPECT_EQ(NWrites, local_data->stats().write_runs);
        shutdown(*local_data);
    }
}

TEST_F(LocalDataThreadlessTest, aLaneRunsItsJobsInOrder)
{
    static auto constexpr NRemoved = size_t{ 4U };
    auto const layout = makeDescriptor({ { "data.bin", 4U * BlockSize } }, BlockSize);

    // Whatever the seed, and whatever the workers are doing meanwhile...
    for (auto seed = uint32_t{ 1U }; seed <= 16U; ++seed) {
        auto descs = std::vector<std::shared_ptr<tr::StorageDescriptor const>>{};
        for (auto i = size_t{}; i <= NRemoved; ++i) {
            descs.emplace_back(inDir(*layout, static_cast<tr_torrent_id_t>(TorId + i), fmt::format("{}-{}", seed, i)));
            saveFile(fmt::format("{}-{}/data.bin", seed, i), patternString(0U, BlockSize));
        }
        auto const local_data = makeThreadless(
            [&descs](tr_torrent_id_t const id) { return descs[static_cast<size_t>(id - TorId)]; },
            3U,
            seed);

        auto n_written = size_t{};
        writeBlocks(*local_data, 0U, 4U * BlockSize, [&n_written] { ++n_written; });

        // ...the short lane removes the torrents in the order they were enqueued
        auto removing = std::vector<tr_torrent_id_t>{};
        auto removed = std::vector<tr_torrent_id_t>{};
        auto expected = std::vector<tr_torrent_id_t>{};
        for (auto i = size_t{ 1U }; i <= NRemoved; ++i) {
            auto const id = static_cast<tr_torrent_id_t>(TorId + i);
            expected.emplace_back(id);
            local_data->remove(
                id,
                [&removing, id](std::string_view const filename, tr_error* const error) {
                    if (filename.ends_with("data.bin")) {
                        removing.emplace_back(id);
                    }
                    return tr_sys_path_remove(filename, error);
                },
                [&removed](tr_torrent_id_t const removed_id, tr_error const& error) {
                    EXPECT_FALSE(error) << error;
                    removed.emplace_back(removed_id);
                });
        }

        runMarshaled();
        EXPECT_EQ(4U, n_written) << seed;
        EXPECT_EQ(expected, removing) << seed;
        EXPECT_EQ(expected, removed) << seed;
        shutdown(*local_data);
    }
}

TEST_F(LocalDataThreadlessTest, aPausedSessionThreadTakesNoStepsOfItsOwn)
{
    static auto constexpr FileSize = 2U * BlockSize;
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, BlockSize));

    tr::detail::set_workers_paused(*local_data, true);
    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    runMarshaled();
    EXPECT_EQ(0U, n_done);
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));

    // a test can still take them: a worker takes the write, then does it
    EXPECT_TRUE(tr::detail::step(*local_data));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));
    EXPECT_TRUE(tr::detail::step(*local_data));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("data.bin")));
    EXPECT_FALSE(tr::detail::step(*local_data));

    // the write is done, and its callback waits to be delivered
    EXPECT_EQ(0U, n_done);
    tr::detail::deliver(*local_data);
    EXPECT_EQ(1U, n_done);

    // once it is no longer paused, the session thread does the rest
    writeBlocks(*local_data, BlockSize, FileSize, [&n_done] { ++n_done; });
    runMarshaled();
    EXPECT_EQ(1U, n_done);
    tr::detail::set_workers_paused(*local_data, false);
    runMarshaled();
    EXPECT_EQ(2U, n_done);
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aCloseReachesTheShortLaneAheadOfALaterRemoval)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    tr::detail::set_workers_paused(*local_data, true);
    openInPool(0U, "data.bin");
    auto const file = std::weak_ptr{ open_files_.get(TorId, 0U, false) };
    ASSERT_FALSE(file.expired());

    // The close is done at once: the pool has let go of the file, which
    // stays open until the lane gets to it.
    auto closed = false;
    local_data->close_torrent(TorId, [&closed](tr_torrent_id_t) { closed = true; });
    EXPECT_TRUE(closed);
    EXPECT_FALSE(open_files_.get(TorId, 0U, false));
    EXPECT_FALSE(file.expired());

    auto removed = false;
    local_data->remove(TorId, {}, [&removed](tr_torrent_id_t, tr_error const& error) {
        EXPECT_FALSE(error) << error;
        removed = true;
    });

    // the lane's first job closes the file...
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_TRUE(file.expired());
    EXPECT_TRUE(tr_sys_path_exists(pathOf("data.bin")));

    // ...and its second removes it
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));
    EXPECT_FALSE(tr::detail::step(*local_data));

    EXPECT_FALSE(removed);
    tr::detail::deliver(*local_data);
    EXPECT_TRUE(removed);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, shutdownDoesTheWorkThatIsWaiting)
{
    ASSERT_TRUE(tr_file_save(pathOf("a.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeThreadless(makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", 2U * BlockSize } }, BlockSize));
    tr::detail::set_workers_paused(*local_data, true);
    openInPool(0U, "a.bin");
    auto const a = std::weak_ptr{ open_files_.get(TorId, 0U, false) };

    // a file for a lane to close, writes for the workers, and a move behind them
    auto events = std::vector<std::string>{};
    local_data->close_file(TorId, 0U);
    writeBlocks(*local_data, BlockSize, 3U * BlockSize, [&events] { events.emplace_back("wrote"); });
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_done =
              [&events](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  events.emplace_back("moved");
              } });
    EXPECT_TRUE(std::empty(events));
    EXPECT_FALSE(a.expired());

    // no thread will do any of it, so shutdown() does
    local_data->begin_shutdown();
    shutdown(*local_data);
    EXPECT_EQ((std::vector<std::string>{ "wrote", "wrote", "moved" }), events);
    EXPECT_TRUE(a.expired());
    EXPECT_EQ(patternString(BlockSize, 2U * BlockSize), readFile("new/b.bin"));
}

TEST_F(LocalDataThreadlessTest, writesThatArriveDuringASweepWaitForTheNext)
{
    // One worker, so the callbacks arrive in the order the writes reached the disk.
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", 7U * BlockSize } }, BlockSize), 1U);
    tr::detail::set_workers_paused(*local_data, true);

    auto order = std::vector<size_t>{};
    auto const write_block = [&local_data, &order](size_t const block) {
        writeBlocks(*local_data, block * BlockSize, (block + 1U) * BlockSize, [&order, block] { order.push_back(block); });
    };

    // the sweep is blocks 0, 2 and 6, and the worker takes its first
    write_block(0U);
    write_block(2U);
    write_block(6U);
    tr::detail::deliver(*local_data);
    ASSERT_TRUE(tr::detail::step(*local_data));

    // block 4 arrives ahead of where the sweep has got to...
    write_block(4U);
    tr::detail::deliver(*local_data);

    // ...and is still written after the rest of the sweep
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ((std::vector<size_t>{ 0U, 2U, 6U, 4U }), order);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, writesIssuedInOnePassCoalesceBeforeWorkersTakeThem)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", 4U * BlockSize } }, 4U * BlockSize), 2U);
    tr::detail::set_workers_paused(*local_data, true);

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, 4U * BlockSize, [&n_done] { ++n_done; });

    // Staged writes wait for the pass's flush before any worker sees them.
    EXPECT_FALSE(tr::detail::step(*local_data, DiskThread::Worker));

    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(4U, n_done);
    EXPECT_EQ(4U, local_data->stats().blocks_written);
    EXPECT_EQ(1U, local_data->stats().write_runs);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, heldWritesGoOnceTheHoldFills)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", 4U * BlockSize } }, 4U * BlockSize), 1U);
    local_data->set_write_hold({ .bytes = 4U * BlockSize, .time = std::chrono::hours{ 1 } });

    auto n_done = size_t{};
    for (auto block = size_t{}; block < 3U; ++block) {
        writeBlocks(*local_data, block * BlockSize, (block + 1U) * BlockSize, [&n_done] { ++n_done; });
        tr::test::runThreadlessDiskIo(*local_data);
    }
    EXPECT_EQ(0U, n_done);

    // the fourth block fills the hold, and all four share one write
    writeBlocks(*local_data, 3U * BlockSize, 4U * BlockSize, [&n_done] { ++n_done; });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(4U, n_done);
    EXPECT_EQ(1U, local_data->stats().write_runs);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, writeRunLargerThanTheRetainedCacheKeepsItsNewestPieces)
{
    static auto constexpr PieceSize = 2U * BlockSize;
    static auto constexpr FileSize = 4U * PieceSize;
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, PieceSize), 1U);
    local_data->set_retained_bytes(FileSize / 2U);

    auto n_written = size_t{};
    auto const n_writes = writeBlocks(*local_data, 0U, FileSize, [&n_written] { ++n_written; });
    tr::test::runThreadlessDiskIo(*local_data);
    ASSERT_EQ(n_writes, n_written);
    ASSERT_EQ(1U, local_data->stats().write_runs);

    auto const expect_hash = [&](tr_piece_index_t const piece) {
        auto hash = std::optional<tr_sha1_digest_t>{};
        local_data->test_piece(TorId, piece, [&hash](auto, auto, tr_error const& error, auto found) {
            EXPECT_FALSE(error) << error;
            hash = found;
        });
        tr::test::runThreadlessDiskIo(*local_data);
        ASSERT_TRUE(hash.has_value());
        EXPECT_EQ(tr_sha1::digest(patternString(piece * PieceSize, PieceSize)), *hash);
    };

    expect_hash(2U);
    expect_hash(3U);
    EXPECT_EQ(2U, local_data->stats().hashes_from_buffers);
    EXPECT_EQ(0U, local_data->stats().hashes_from_disk);

    expect_hash(0U);
    expect_hash(1U);
    EXPECT_EQ(2U, local_data->stats().hashes_from_buffers);
    EXPECT_EQ(2U, local_data->stats().hashes_from_disk);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, completeBufferBackedPiecesShareAHashTurn)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", 3U * BlockSize } }, BlockSize), 1U);
    auto n_written = size_t{};
    writeBlocks(*local_data, 0U, 3U * BlockSize, [&n_written] { ++n_written; });
    tr::test::runThreadlessDiskIo(*local_data);
    ASSERT_EQ(3U, n_written);

    tr::detail::set_workers_paused(*local_data, true);
    auto n_hashed = size_t{};
    for (auto const piece : { 0U, 1U, 2U }) {
        local_data->test_piece(TorId, piece, [&n_hashed](auto, auto, tr_error const& error, auto) {
            EXPECT_FALSE(error) << error;
            ++n_hashed;
        });
    }

    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::Worker)); // Take the turn.
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::Worker)); // Run the turn.
    tr::detail::deliver(*local_data);
    EXPECT_EQ(3U, n_hashed);
    EXPECT_EQ(3U, local_data->stats().hashes_from_buffers);

    tr::test::runThreadlessDiskIo(*local_data);
    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, endWriteHoldWritesTheHeldBlocks)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", 2U * BlockSize } }, 2U * BlockSize), 1U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::hours{ 1 } });

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, 2U * BlockSize, [&n_done] { ++n_done; });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(0U, n_done);

    local_data->end_write_hold();
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(2U, n_done);
    EXPECT_EQ(1U, local_data->stats().write_runs);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, heldWritesGoAtTheDeadline)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize), 1U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::milliseconds{ 1 } });

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    tr::detail::deliver(*local_data);
    std::this_thread::sleep_for(std::chrono::milliseconds{ 10 });

    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(1U, n_done);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, holdDeadlineWakesAnIdleThreadlessWorker)
{
    auto const base = tr::evhelpers::evbase_unique_ptr{ event_base_new() };
    ASSERT_NE(nullptr, base);
    auto timers = tr::EvTimerMaker{ base.get() };
    auto const desc = makeDescriptor({ { "data.bin", 2U * BlockSize } }, BlockSize);
    auto local_data = tr::LocalData{ open_files_, [desc](auto const id) { return id == TorId ? desc : nullptr; } };
    tr::detail::start_threadless(local_data, 1U, 1U, marshal(), &timers);
    local_data.set_write_hold({ .bytes = 2U * BlockSize, .time = 100ms });

    auto n_done = size_t{};
    writeBlocks(local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    runMarshaled();
    EXPECT_EQ(0U, n_done);
    local_data.end_write_hold();
    runMarshaled();
    EXPECT_EQ(1U, n_done);

    // The first timer is still armed when the second hold begins.
    std::this_thread::sleep_for(40ms);
    writeBlocks(local_data, BlockSize, 2U * BlockSize, [&n_done] { ++n_done; });
    runMarshaled();
    EXPECT_EQ(1U, n_done);
    EXPECT_TRUE(
        tr::test::waitFor(
            [&] {
                EXPECT_GE(event_base_loop(base.get(), EVLOOP_NONBLOCK), 0);
                runMarshaled();
                return n_done == 2U;
            },
            2s));

    local_data.end_write_hold();
    shutdown(local_data);
}

TEST_F(LocalDataThreadlessTest, aBarrierEndsTheHold)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", 2U * BlockSize } }, 2U * BlockSize), 1U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::hours{ 1 } });

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(0U, n_done);

    // The close would wait out the hold for the held block, and for the
    // block staged in the same pass.
    auto closed = false;
    writeBlocks(*local_data, BlockSize, 2U * BlockSize, [&n_done] { ++n_done; });
    local_data->close_torrent(TorId, [&closed](tr_torrent_id_t) { closed = true; });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(2U, n_done);
    EXPECT_EQ(1U, local_data->stats().write_runs);
    EXPECT_TRUE(closed);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aReadOfAHeldWriteEndsTheHold)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize), 1U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::hours{ 1 } });

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    tr::test::runThreadlessDiskIo(*local_data);

    auto result = ReadResult{};
    readInto(*local_data, 0U, BlockSize, result);
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(1U, n_done);

    // the write's completion let the read go
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_TRUE(result.done);
    EXPECT_EQ(patternString(0U, BlockSize), result.data);

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, heldWritesGoAtTheDeadline)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize), 2U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::milliseconds{ 50 } });

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    EXPECT_TRUE(pumpUntil([&n_done]() { return n_done == 1U; }));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, beginShutdownEndsTheHold)
{
    auto const local_data = makeLocalData(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize), 1U);
    local_data->set_write_hold({ .bytes = 64U * BlockSize, .time = std::chrono::hours{ 1 } });

    auto n_done = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_done] { ++n_done; });
    runMarshaled();
    EXPECT_EQ(0U, n_done);

    local_data->begin_shutdown();
    EXPECT_TRUE(pumpUntil([&n_done]() { return n_done == 1U; }));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, readsThatArriveDuringASweepWaitForTheNext)
{
    // One worker, so the callbacks arrive in the order the disk was used.
    auto const local_data = makeThreadless(
        makeDescriptor({ { "a.bin", 2U * BlockSize }, { "b.bin", 2U * BlockSize }, { "c.bin", 2U * BlockSize } }, BlockSize),
        1U);
    ASSERT_TRUE(tr_file_save(pathOf("a.bin"), patternString(0U, 2U * BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("b.bin"), patternString(2U * BlockSize, 2U * BlockSize)));
    ASSERT_TRUE(tr_file_save(pathOf("c.bin"), patternString(4U * BlockSize, 2U * BlockSize)));
    tr::detail::set_workers_paused(*local_data, true);

    auto order = std::vector<size_t>{};
    auto const read_block = [&local_data, &order](size_t const block) {
        local_data->read(
            TorId,
            { .begin = block * BlockSize, .end = (block + 1U) * BlockSize },
            [&order, block](tr_torrent_id_t, tr_byte_span_t, tr_error const& error, std::span<uint8_t const> const data) {
                EXPECT_FALSE(error) << error;
                ASSERT_FALSE(std::empty(data));
                EXPECT_EQ(
                    patternString(block * BlockSize, BlockSize),
                    (std::string{ reinterpret_cast<char const*>(std::data(data)), std::size(data) }));
                order.push_back(block);
            });
    };

    // the sweep is blocks 0 and 4, and the worker takes its first
    read_block(0U);
    read_block(4U);
    tr::detail::deliver(*local_data);
    ASSERT_TRUE(tr::detail::step(*local_data));

    // block 2 arrives ahead of where the sweep has got to...
    read_block(2U);
    tr::detail::deliver(*local_data);

    // ...and is still read after the rest of the sweep
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ((std::vector<size_t>{ 0U, 4U, 2U }), order);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aMoveThatOnlyRenamesStaysOffTheLongLane)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    tr::detail::set_workers_paused(*local_data, true);

    auto moved = false;
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_done =
              [&moved](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  moved = true;
              } });

    // a move within one filesystem places its files on the short lane...
    EXPECT_FALSE(tr::detail::step(*local_data, DiskThread::LongLane));
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("new/data.bin")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));

    // ...and clears its old location there
    tr::detail::deliver(*local_data);
    EXPECT_FALSE(moved);
    EXPECT_FALSE(tr::detail::step(*local_data, DiskThread::LongLane));
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    tr::detail::deliver(*local_data);
    EXPECT_TRUE(moved);
    EXPECT_FALSE(tr::detail::step(*local_data));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aMoveThatCopiesDoesntHoldUpOneThatOnlyRenames)
{
    if (!tr_sys_path_exists("/dev/shm"sv)) {
        GTEST_SKIP() << "no /dev/shm";
    }
    auto const other_filesystem = tr::test::Sandbox{ "/dev/shm" };
    if (tr_sys_path_is_same_filesystem(sandboxDir(), other_filesystem.path())) {
        GTEST_SKIP() << "the sandbox is on /dev/shm's filesystem";
    }

    static auto constexpr OtherId = tr_torrent_id_t{ TorId + 1 };
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    createFileWithContents(pathOf("other/data.bin"), patternString(0U, BlockSize));

    auto const mine = makeDescriptor({ { "data.bin", BlockSize } }, BlockSize);
    auto const theirs = inDir(*mine, OtherId, "other");
    auto const local_data = makeThreadless([&mine, &theirs](tr_torrent_id_t const id) { return id == TorId ? mine : theirs; });
    tr::detail::set_workers_paused(*local_data, true);

    // my move has to copy to another filesystem, so it goes to the long lane
    auto const copy_target = tr_pathbuf{ other_filesystem.path(), "/target"sv };
    auto events = std::vector<std::string>{};
    local_data->move(
        TorId,
        { .parent = [&copy_target] { return tr::LocalData::MoveTarget{ .parent = std::string{ copy_target.sv() } }; },
          .on_placed = [&events](auto, auto) { events.emplace_back("copy placed"); },
          .on_done =
              [&events](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  events.emplace_back("copied");
              } });
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_FALSE(tr::detail::step(*local_data, DiskThread::ShortLane));

    // their move, queued later, only renames, and doesn't wait for mine
    local_data->move(
        OtherId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("renamed") }; },
          .on_done =
              [&events](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  events.emplace_back("renamed");
              } });
    while (tr::detail::step(*local_data, DiskThread::ShortLane)) {
        tr::detail::deliver(*local_data);
    }
    EXPECT_EQ((std::vector<std::string>{ "renamed" }), events);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("renamed/data.bin")));

    // mine has moved nothing yet, and its barrier is still up
    EXPECT_TRUE(tr_sys_path_exists(pathOf("data.bin")));
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ copy_target, "/data.bin"sv }));
    EXPECT_TRUE(local_data->admin_op_pending(TorId));

    // the long lane copies, and the short lane clears the old location
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::LongLane));
    EXPECT_FALSE(tr::detail::step(*local_data));
    tr::detail::deliver(*local_data);
    EXPECT_FALSE(tr::detail::step(*local_data, DiskThread::LongLane));
    EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    tr::detail::deliver(*local_data);
    EXPECT_EQ((std::vector<std::string>{ "renamed", "copy placed", "copied" }), events);
    EXPECT_TRUE(tr_sys_path_exists(tr_pathbuf{ copy_target, "/data.bin"sv }));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("data.bin")));

    shutdown(*local_data);
}

// A closing session cancels the reads that no worker has started,
// and waits for everything else.
TEST_F(LocalDataThreadlessTest, shutdownCancelsWaitingReadsAndFinishesTheRest)
{
    static auto constexpr FileSize = 4U * BlockSize;
    saveFile("data.bin", patternString(0U, FileSize));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, BlockSize));
    tr::detail::set_workers_paused(*local_data, true);

    // one read handed to the workers, another not yet
    auto handed = ReadResult{};
    readInto(*local_data, 2U * BlockSize, BlockSize, handed);
    runMarshaled();
    auto events = std::vector<std::string>{};
    writeBlocks(*local_data, 0U, BlockSize, [&events] { events.emplace_back("wrote"); });
    auto staged = ReadResult{};
    readInto(*local_data, 3U * BlockSize, BlockSize, staged);
    local_data->close_file(TorId, 0U, [&events](tr_torrent_id_t) { events.emplace_back("closed"); });

    local_data->begin_shutdown();
    for (auto const* const read : { &handed, &staged }) {
        EXPECT_TRUE(read->done);
        EXPECT_EQ(ECANCELED, read->error.code()) << read->error;
    }
    EXPECT_TRUE(std::empty(events));
    EXPECT_FALSE(local_data->try_finish_shutdown());

    // a read enqueued now fails at once
    auto late = ReadResult{};
    readInto(*local_data, 0U, BlockSize, late);
    EXPECT_TRUE(late.done);
    EXPECT_EQ(ECANCELED, late.error.code()) << late.error;

    // the workers resumed
    EXPECT_TRUE(pumpUntil([&events]() { return std::size(events) == 2U; }));
    EXPECT_EQ((std::vector<std::string>{ "wrote", "closed" }), events);
    EXPECT_EQ(patternString(0U, FileSize), readFile("data.bin"));

    // the file close went to an admin lane, which may not have run yet
    EXPECT_TRUE(pumpUntil([&local_data]() { return local_data->try_finish_shutdown(); }));

    // later ops are synchronous
    auto after = ReadResult{};
    readInto(*local_data, 0U, BlockSize, after);
    EXPECT_TRUE(after.done);
}

TEST_F(LocalDataThreadlessTest, activityShowsQueuedWorkAndWhatTheThreadsAreDoing)
{
    static auto constexpr FileSize = 2U * BlockSize;
    saveFile("a.bin", patternString(0U, FileSize));
    saveFile("b.bin", patternString(FileSize, FileSize));
    auto const local_data = makeThreadless(makeDescriptor({ { "a.bin", FileSize }, { "b.bin", FileSize } }, BlockSize));

    // a removal waits behind a write
    auto n_written = size_t{};
    writeBlocks(*local_data, 0U, BlockSize, [&n_written] { ++n_written; });
    auto during = std::vector<tr_disk_activity>{};
    auto removed = false;
    local_data->remove(
        TorId,
        [&local_data, &during](std::string_view const path, tr_error* const error) {
            during.emplace_back(local_data->activity());
            return tr_sys_path_remove(path, error);
        },
        [&removed](tr_torrent_id_t, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            removed = true;
        });

    auto const before = local_data->activity();
    EXPECT_EQ(BlockSize, before.queued_write_bytes);
    EXPECT_EQ(1U, before.queued_admin_count);
    EXPECT_TRUE(std::empty(before.in_flight));

    EXPECT_TRUE(pumpUntil([&removed]() { return removed; }));
    EXPECT_EQ(1U, n_written);

    // the removal showed each file it removed
    ASSERT_EQ(2U, std::size(during));
    for (auto i = size_t{}; i < std::size(during); ++i) {
        auto const& activity = during[i];
        EXPECT_EQ(0U, activity.queued_admin_count);
        ASSERT_EQ(1U, std::size(activity.in_flight));
        auto const& op = activity.in_flight.front();
        EXPECT_EQ(tr_disk_activity::Op::Kind::Remove, op.kind);
        EXPECT_EQ("test", op.torrent_name);
        EXPECT_EQ(i, op.done);
        EXPECT_EQ(2U, op.total);
    }

    auto const after = local_data->activity();
    EXPECT_EQ(0U, after.queued_write_bytes);
    EXPECT_TRUE(std::empty(after.in_flight));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aVerifyWaitsUntilNothingElseDoes)
{
    static auto constexpr FileSize = 2U * BlockSize;
    saveFile("data.bin", patternString(0U, FileSize));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, BlockSize), 1U);

    auto events = std::vector<std::string>{};
    local_data->hash_span(
        TorId,
        { .begin = 0U, .end = BlockSize },
        std::make_unique<tr_sha1>(),
        [&events](auto, auto, tr_error const& error, auto const& hashes, auto) {
            EXPECT_FALSE(error) << error;
            EXPECT_EQ(std::vector{ tr_sha1::digest(patternString(0U, BlockSize)) }, hashes);
            events.emplace_back("verified");
        });
    local_data->test_piece(TorId, 1U, [&events](auto, auto, tr_error const&, auto const&) { events.emplace_back("hashed"); });

    // the hash, enqueued second, goes first
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ((std::vector<std::string>{ "hashed", "verified" }), events);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aVerifyCarriesItsHashAcrossSpans)
{
    static auto constexpr FileSize = 3U * BlockSize;
    saveFile("data.bin", patternString(0U, FileSize));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, FileSize));

    // two spans of the one piece, the second started from the first's result
    auto digest = std::optional<tr_sha1_digest_t>{};
    local_data->hash_span(
        TorId,
        { .begin = 0U, .end = BlockSize },
        std::make_unique<tr_sha1>(),
        [&local_data, &digest](auto, auto, tr_error const& error, auto const& hashes, auto sha) {
            EXPECT_FALSE(error) << error;
            EXPECT_TRUE(std::empty(hashes));
            local_data->hash_span(
                TorId,
                { .begin = BlockSize, .end = FileSize },
                std::move(sha),
                [&digest](auto, auto, tr_error const& second_error, auto const& second_hashes, auto) {
                    EXPECT_FALSE(second_error) << second_error;
                    ASSERT_EQ(1U, std::size(second_hashes));
                    digest = second_hashes.front();
                });
        });
    EXPECT_TRUE(pumpUntil([&digest] { return digest.has_value(); }));
    EXPECT_EQ(tr_sha1::digest(patternString(0U, FileSize)), digest);

    shutdown(*local_data);
}

// A span of several pieces hashes each one that ends in it. The span can
// start or end partway through a piece, whose other bytes it carries.
TEST_F(LocalDataThreadlessTest, aSpanHashesEachPieceThatEndsInIt)
{
    static auto constexpr PieceSize = BlockSize;
    static auto constexpr NPieces = 4U;
    static auto constexpr Middle = PieceSize / 2U;
    static auto constexpr FileSize = NPieces * PieceSize;
    saveFile("data.bin", patternString(0U, FileSize));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, PieceSize));

    auto expected = std::vector<tr_sha1_digest_t>{};
    for (auto piece = 0U; piece < NPieces; ++piece) {
        expected.emplace_back(tr_sha1::digest(patternString(piece * PieceSize, PieceSize)));
    }

    // the first half of piece 0, as an earlier span would have left it
    auto sha = std::make_unique<tr_sha1>();
    sha->add(patternString(0U, Middle));

    // the rest of piece 0, pieces 1 and 2, and the first half of piece 3
    auto hashes = std::vector<tr_sha1_digest_t>{};
    auto done = false;
    local_data->hash_span(
        TorId,
        { .begin = Middle, .end = FileSize - Middle },
        std::move(sha),
        [&local_data, &hashes, &done](auto, auto, tr_error const& error, auto const& first_hashes, auto carried) {
            EXPECT_FALSE(error) << error;
            hashes = first_hashes;

            // the rest of piece 3
            local_data->hash_span(
                TorId,
                { .begin = FileSize - Middle, .end = FileSize },
                std::move(carried),
                [&hashes, &done](auto, auto, tr_error const& second_error, auto const& second_hashes, auto) {
                    EXPECT_FALSE(second_error) << second_error;
                    hashes.insert(std::end(hashes), std::begin(second_hashes), std::end(second_hashes));
                    done = true;
                });
        });
    EXPECT_TRUE(pumpUntil([&done] { return done; }));
    EXPECT_EQ(expected, hashes);

    shutdown(*local_data);
}

// Or a busy disk would hold the verify, and the barriers behind it, forever.
TEST_F(LocalDataThreadlessTest, aVerifyGetsATurnUnderSteadyLoad)
{
    static auto constexpr NBlocks = 32U;
    saveFile("verify.bin", patternString(0U, BlockSize));
    auto const local_data = makeThreadless(
        makeDescriptor({ { "verify.bin", BlockSize }, { "data.bin", NBlocks * BlockSize } }, BlockSize),
        1U);

    auto hashed = false;
    local_data->hash_span(
        TorId,
        { .begin = 0U, .end = BlockSize },
        std::make_unique<tr_sha1>(),
        [&hashed](auto, auto, tr_error const&, auto const&, auto) { hashed = true; });

    // a write is waiting every time the worker comes back for more
    auto n_turns = size_t{};
    for (auto block = 1U; block <= NBlocks && !hashed; ++block) {
        writeBlocks(*local_data, block * BlockSize, (block + 1U) * BlockSize, [] {});
        tr::detail::deliver(*local_data);
        EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::Worker)); // takes a turn
        EXPECT_TRUE(tr::detail::step(*local_data, DiskThread::Worker)); // and does it
        tr::detail::deliver(*local_data);
        ++n_turns;
    }

    EXPECT_TRUE(hashed);
    EXPECT_EQ(9U, n_turns);

    tr::test::runThreadlessDiskIo(*local_data);
    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, aVerifyPassesOverWrittenBlocks)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", BlockSize } }, BlockSize));
    writeBlocks(*local_data, 0U, BlockSize, [] {});
    tr::test::runThreadlessDiskIo(*local_data);

    auto verified = std::vector<tr_sha1_digest_t>{};
    local_data->hash_span(
        TorId,
        { .begin = 0U, .end = BlockSize },
        std::make_unique<tr_sha1>(),
        [&verified](auto, auto, tr_error const&, auto const& hashes, auto) { verified = hashes; });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(std::vector{ tr_sha1::digest(patternString(0U, BlockSize)) }, verified);
    EXPECT_EQ(0U, local_data->stats().hashes_from_buffers);

    // they're still there for a download's hash
    local_data->test_piece(TorId, 0U, [](auto, auto, tr_error const&, auto const&) {});
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_EQ(1U, local_data->stats().hashes_from_buffers);

    shutdown(*local_data);
}

// The verify reads the span again a piece at a time, carrying the same hash.
TEST_F(LocalDataThreadlessTest, anUnreadableSpanHandsItsHashBackAsItWas)
{
    auto const local_data = makeThreadless(makeDescriptor({ { "missing.bin", 2U * BlockSize } }, BlockSize));

    // the first half of piece 0, as an earlier span would have left it
    auto sha = std::make_unique<tr_sha1>();
    sha->add(patternString(0U, BlockSize / 2U));

    auto called = false;
    local_data->hash_span(
        TorId,
        { .begin = BlockSize / 2U, .end = 2U * BlockSize },
        std::move(sha),
        [&called](auto, auto, tr_error const& error, auto const& hashes, auto handed_back) {
            EXPECT_TRUE(error);
            EXPECT_TRUE(std::empty(hashes));
            ASSERT_NE(nullptr, handed_back);
            EXPECT_EQ(tr_sha1::digest(patternString(0U, BlockSize / 2U)), handed_back->finish());
            called = true;
        });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_TRUE(called);

    shutdown(*local_data);
}

// A move, removal, or rename is queued until a lane starts its disk work.
TEST_F(LocalDataThreadlessTest, activityCountsAdminWorkWaitingOnALane)
{
    static auto constexpr OtherId = tr_torrent_id_t{ TorId + 1 };
    saveFile("data.bin", patternString(0U, BlockSize));
    saveFile("other/data.bin", patternString(0U, BlockSize));
    auto const mine = makeDescriptor({ { "data.bin", BlockSize } }, BlockSize);
    auto const theirs = inDir(*mine, OtherId, "other");
    auto const local_data = makeThreadless([&mine, &theirs](tr_torrent_id_t const id) { return id == TorId ? mine : theirs; });

    // nothing is in flight, so both barriers are granted, and both jobs wait on the short lane
    auto during_removal = std::optional<tr_disk_activity>{};
    auto removed = false;
    local_data->remove(
        OtherId,
        [&local_data, &during_removal](std::string_view const path, tr_error* const error) {
            if (!during_removal) {
                during_removal = local_data->activity();
            }
            return tr_sys_path_remove(path, error);
        },
        [&removed](tr_torrent_id_t, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            removed = true;
        });
    auto moved = false;
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("moved") }; },
          .on_done =
              [&moved](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  moved = true;
              } });
    EXPECT_EQ(2U, local_data->activity().queued_admin_count);
    EXPECT_TRUE(std::empty(local_data->activity().in_flight));

    // the removal runs, and the move still waits
    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    ASSERT_TRUE(during_removal);
    EXPECT_EQ(1U, during_removal->queued_admin_count);
    ASSERT_EQ(1U, std::size(during_removal->in_flight));
    EXPECT_EQ(tr_disk_activity::Op::Kind::Remove, during_removal->in_flight.front().kind);
    tr::detail::deliver(*local_data);
    EXPECT_TRUE(removed);

    // the move places the files, then waits again to clear the old location
    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_EQ(0U, local_data->activity().queued_admin_count);
    tr::detail::deliver(*local_data);
    EXPECT_EQ(1U, local_data->activity().queued_admin_count);
    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_EQ(0U, local_data->activity().queued_admin_count);
    tr::detail::deliver(*local_data);
    EXPECT_TRUE(moved);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("moved/data.bin")));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, syncFileSuffixClosesAndRenamesOnShortLaneWithoutBlockingOtherFiles)
{
    auto desc_copy = *makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize } }, BlockSize);
    desc_copy.partial_file_naming = true;
    auto const desc = std::make_shared<tr::StorageDescriptor const>(std::move(desc_copy));
    auto const local_data = makeThreadless(desc, 1U);

    // Write file 0 so a.bin.part exists and has an open descriptor in the pool.
    writeBlocks(*local_data, 0U, BlockSize, [] {});
    tr::test::runThreadlessDiskIo(*local_data);
    ASSERT_TRUE(tr_sys_path_exists(pathOf("a.bin.part")));

    auto synced_mtime = std::optional<time_t>{};
    local_data->close_completed_file(TorId, 0U, [&synced_mtime](tr_torrent_id_t, time_t const mtime) { synced_mtime = mtime; });

    // The rename waits for the short lane; the session thread did not rename it,
    // and the per-file barrier does not look like a whole-torrent admin op.
    EXPECT_FALSE(synced_mtime);
    EXPECT_FALSE(local_data->admin_op_pending(TorId));
    EXPECT_EQ(0U, local_data->activity().queued_admin_count);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("a.bin.part")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("a.bin")));

    // File 1's writes still run on workers while file 0 waits on the short lane.
    auto wrote_b = false;
    writeBlocks(*local_data, BlockSize, 2U * BlockSize, [&wrote_b] { wrote_b = true; });
    auto read_a = ReadResult{};
    readInto(*local_data, 0U, BlockSize, read_a);

    tr::detail::deliver(*local_data);
    while (tr::detail::step(*local_data, DiskThread::Worker)) {
    }
    tr::detail::deliver(*local_data);
    EXPECT_TRUE(wrote_b);
    EXPECT_FALSE(read_a.done);

    // Once the short lane closes and renames file 0, the callback fires and the read runs.
    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    tr::detail::deliver(*local_data);
    EXPECT_FALSE(tr_sys_path_exists(pathOf("a.bin.part")));
    auto const info = tr_sys_path_get_info(pathOf("a.bin"));
    ASSERT_TRUE(info);
    EXPECT_EQ(info->last_modified_at, synced_mtime);

    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_TRUE(read_a.done);
    EXPECT_FALSE(read_a.error) << read_a.error;
    EXPECT_EQ(patternString(0U, BlockSize), read_a.data);

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, syncPartialSuffixesUpdatesEveryFileOnShortLane)
{
    auto desc_copy = *makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize } }, BlockSize);
    desc_copy.partial_file_naming = true;
    auto const desc = std::make_shared<tr::StorageDescriptor const>(std::move(desc_copy));
    saveFile("a.bin.part", patternString(0U, BlockSize));
    saveFile("b.bin", patternString(BlockSize, BlockSize));
    auto const local_data = makeThreadless(desc, 1U);

    auto complete = tr_bitfield{ 2U };
    complete.set(0U);

    auto synced = false;
    local_data->close_torrent(TorId, [&synced](tr_torrent_id_t) { synced = true; }, std::move(complete));

    EXPECT_FALSE(synced);
    EXPECT_EQ(0U, local_data->activity().queued_admin_count);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("a.bin.part")));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("b.bin")));

    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    tr::detail::deliver(*local_data);
    EXPECT_TRUE(synced);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("a.bin")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("a.bin.part")));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("b.bin.part")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("b.bin")));

    shutdown(*local_data);
}

// Only the wanted zero-length files that are missing get created, on the
// short lane, and data ops don't wait for them.
TEST_F(LocalDataThreadlessTest, emptyFilesAreCreatedOnTheShortLane)
{
    auto desc_copy = *makeDescriptor(
        { { "data.bin", BlockSize }, { "sub/empty", 0U }, { "unwanted", 0U }, { "kept", 0U } },
        BlockSize);
    desc_copy.files_wanted.unset(2U);
    saveFile("kept", "x");
    auto const local_data = makeThreadless(std::make_shared<tr::StorageDescriptor const>(std::move(desc_copy)), 1U);
    tr::detail::set_workers_paused(*local_data, true);

    local_data->create_empty_files(TorId);
    EXPECT_FALSE(local_data->admin_op_pending(TorId));

    auto wrote = false;
    writeBlocks(*local_data, 0U, BlockSize, [&wrote] { wrote = true; });
    tr::test::runThreadlessDiskIo(*local_data, DiskThread::Worker);
    EXPECT_TRUE(wrote);
    EXPECT_FALSE(tr_sys_path_exists(pathOf("sub/empty")));

    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("sub/empty")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("unwanted")));
    EXPECT_EQ("x", readFile("kept"));
    EXPECT_FALSE(tr::detail::step(*local_data));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, unusedMemoryIsReleasedOnceAfterEachBurstOfWrites)
{
    static auto constexpr FileSize = size_t{ 8U } * 1024U * 1024U;
    static auto constexpr PieceSize = uint32_t{ 1024U * 1024U };
    static auto constexpr Interval = 10;
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", FileSize } }, PieceSize));

    auto const write = [&local_data](size_t const n_bytes) {
        writeBlocks(*local_data, 0U, n_bytes, [] {});
        tr::test::runThreadlessDiskIo(*local_data, DiskThread::Worker);
    };
    // a release is the only job this test gives the short lane
    auto const released_within = [&](int const n_seconds, bool const slow_download = false) {
        for (auto i = 0; i < n_seconds; ++i) {
            if (slow_download) {
                write(BlockSize);
            }
            local_data->release_memory_sometimes();
        }
        return tr::detail::step(*local_data, DiskThread::ShortLane);
    };

    // nothing written, or only a little
    EXPECT_FALSE(released_within(Interval));
    write(PieceSize);
    EXPECT_FALSE(released_within(Interval));

    for (auto burst = 0; burst < 2; ++burst) {
        write(FileSize);
        EXPECT_FALSE(released_within(Interval - 1));
        EXPECT_TRUE(released_within(1));
        EXPECT_FALSE(released_within(6 * Interval));
    }

    // a download that never pauses doesn't put it off
    write(FileSize);
    EXPECT_TRUE(released_within(Interval, true));

    shutdown(*local_data);
}

// The short lane looks for the files. Like any admin op, the lookup holds
// back the ops queued after it until its callback has run.
TEST_F(LocalDataThreadlessTest, filesAreLookedForOnTheShortLane)
{
    saveFile("b.bin", patternString(BlockSize, BlockSize));
    auto const local_data = makeThreadless(
        makeDescriptor({ { "a.bin", BlockSize }, { "b.bin", BlockSize }, { "c.bin", BlockSize } }, BlockSize),
        1U);
    tr::detail::set_workers_paused(*local_data, true);

    auto found = std::optional<std::vector<bool>>{};
    local_data->find_files(TorId, true, [&found](tr_torrent_id_t, auto const files) {
        found.emplace();
        for (auto const& file : files) {
            found->push_back(file.has_value());
        }
    });
    EXPECT_TRUE(local_data->admin_op_pending(TorId));
    auto read = ReadResult{};
    readInto(*local_data, BlockSize, BlockSize, read);

    tr::test::runThreadlessDiskIo(*local_data, DiskThread::Worker);
    EXPECT_FALSE(read.done);
    EXPECT_FALSE(found);

    ASSERT_TRUE(tr::detail::step(*local_data, DiskThread::ShortLane));
    tr::detail::deliver(*local_data);
    // stopped at b.bin, the first one there
    EXPECT_EQ((std::vector<bool>{ false, true }), found);
    EXPECT_FALSE(local_data->admin_op_pending(TorId));

    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_TRUE(read.done);
    EXPECT_FALSE(read.error) << read.error;

    shutdown(*local_data);
}

// The short lane runs its jobs in order, so a move queued after the empty
// files are asked for takes them along.
TEST_F(LocalDataThreadlessTest, aMoveQueuedAfterEmptyFilesTakesThemAlong)
{
    ASSERT_TRUE(tr_file_save(pathOf("data.bin"), patternString(0U, BlockSize)));
    auto const local_data = makeThreadless(makeDescriptor({ { "data.bin", BlockSize }, { "empty", 0U } }, BlockSize));
    tr::detail::set_workers_paused(*local_data, true);

    local_data->create_empty_files(TorId);
    auto moved = false;
    local_data->move(
        TorId,
        { .parent = [this] { return tr::LocalData::MoveTarget{ .parent = pathOf("new") }; },
          .on_done =
              [&moved](auto, auto, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  moved = true;
              } });

    // the move delivers once to save the new location, and once more when done
    while (tr::detail::step(*local_data)) {
        tr::detail::deliver(*local_data);
    }
    EXPECT_TRUE(moved);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("new/empty")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("empty")));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, renameRenamesAcrossSplitSearchPaths)
{
    auto desc_copy = *makeDescriptor({ { "top/a.bin", BlockSize }, { "top/b.bin", BlockSize } }, BlockSize);
    desc_copy.download_dir = pathOf("dl");
    desc_copy.incomplete_dir = pathOf("inc");
    desc_copy.current_dir = desc_copy.download_dir;
    auto const desc = std::make_shared<tr::StorageDescriptor const>(std::move(desc_copy));

    saveFile("dl/top/a.bin", patternString(0U, BlockSize));
    saveFile("inc/top/b.bin", patternString(BlockSize, BlockSize));
    auto const local_data = makeThreadless(desc, 1U);

    auto renamed = false;
    local_data->rename(
        TorId,
        { .oldpath = "top"sv,
          .newname = "renamed"sv,
          .check = [] { return tr_error{}; },
          .on_done =
              [&renamed](tr_torrent_id_t, tr_error const& error) {
                  EXPECT_FALSE(error) << error;
                  renamed = true;
              } });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_TRUE(renamed);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("dl/renamed/a.bin")));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("inc/renamed/b.bin")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("dl/top")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("inc/top")));

    shutdown(*local_data);
}

TEST_F(LocalDataThreadlessTest, renameThatFailsUnderOneSearchPathUndoesTheOthers)
{
    auto desc_copy = *makeDescriptor({ { "top/a.bin", BlockSize }, { "top/b.bin", BlockSize } }, BlockSize);
    desc_copy.download_dir = pathOf("dl");
    desc_copy.incomplete_dir = pathOf("inc");
    desc_copy.current_dir = desc_copy.download_dir;
    auto const desc = std::make_shared<tr::StorageDescriptor const>(std::move(desc_copy));

    // "sub/renamed" can go under dl, which has a `sub` folder, but not under inc
    saveFile("dl/top/a.bin", patternString(0U, BlockSize));
    saveFile("dl/sub/other.bin", "");
    saveFile("inc/top/b.bin", patternString(BlockSize, BlockSize));
    auto const local_data = makeThreadless(desc, 1U);

    auto renamed = false;
    local_data->rename(
        TorId,
        { .oldpath = "top"sv,
          .newname = "sub/renamed"sv,
          .check = [] { return tr_error{}; },
          .on_done =
              [&renamed](tr_torrent_id_t, tr_error const& error) {
                  EXPECT_TRUE(error);
                  renamed = true;
              } });
    tr::test::runThreadlessDiskIo(*local_data);
    EXPECT_TRUE(renamed);
    EXPECT_TRUE(tr_sys_path_exists(pathOf("dl/top/a.bin")));
    EXPECT_TRUE(tr_sys_path_exists(pathOf("inc/top/b.bin")));
    EXPECT_FALSE(tr_sys_path_exists(pathOf("dl/sub/renamed")));

    shutdown(*local_data);
}

TEST_F(LocalDataWorkersTest, retainedBlocksStraddlingPieceRespectsStoredBytesCap)
{
    static auto constexpr PieceSize = uint32_t{ 24576U }; // 1.5 blocks; block 1 straddles pieces 0 and 1
    auto const info = tr_block_info{ 3U * BlockSize, PieceSize };

    auto const make_block = [](uint8_t const fill) {
        auto data = std::make_unique<tr::BlockData>();
        data->resize(BlockSize);
        std::ranges::fill(*data, fill);
        return data;
    };

    // Each piece is 24 KiB, but storing both of its 16 KiB blocks takes 32 KiB.
    // A 24 KiB cap cannot hold the piece, so stashing skips it.
    auto retained = tr::RetainedBlocks{ PieceSize };
    auto items = std::array{
        tr::RetainedBlocks::StashItem{ .block = 0U, .data = make_block(1U) },
        tr::RetainedBlocks::StashItem{ .block = 1U, .data = make_block(2U) },
    };
    retained.stash_batch(TorId, info, items);
    EXPECT_TRUE(std::empty(retained.take(TorId, 0U)));

    // Raising capacity to 32 KiB lets one straddling piece fit.
    retained.set_capacity(2U * BlockSize);
    items = {
        tr::RetainedBlocks::StashItem{ .block = 0U, .data = make_block(3U) },
        tr::RetainedBlocks::StashItem{ .block = 1U, .data = make_block(4U) },
    };
    retained.stash_batch(TorId, info, items);
    auto const piece0 = retained.take(TorId, 0U);
    ASSERT_EQ(2U, std::size(piece0));
    EXPECT_EQ(3U, piece0[0]->data()[0]);
    EXPECT_EQ(4U, piece0[1]->data()[0]);

    // With 64 KiB, stashing all three blocks retains both pieces and clones
    // straddling block 1 cleanly into each piece entry.
    retained.set_capacity(4U * BlockSize);
    auto all_items = std::array{
        tr::RetainedBlocks::StashItem{ .block = 0U, .data = make_block(5U) },
        tr::RetainedBlocks::StashItem{ .block = 1U, .data = make_block(6U) },
        tr::RetainedBlocks::StashItem{ .block = 2U, .data = make_block(7U) },
    };
    retained.stash_batch(TorId, info, all_items);
    auto const p0 = retained.take(TorId, 0U);
    auto const p1 = retained.take(TorId, 1U);
    ASSERT_EQ(2U, std::size(p0));
    ASSERT_EQ(2U, std::size(p1));
    EXPECT_EQ(5U, p0[0]->data()[0]);
    EXPECT_EQ(6U, p0[1]->data()[0]);
    EXPECT_EQ(6U, p1[0]->data()[0]);
    EXPECT_EQ(7U, p1[1]->data()[0]);

    // With room for only one complete straddling piece, completing piece 0 and
    // then piece 1 in the same batch evicts the older piece 0 and keeps piece 1.
    retained.set_capacity(3U * BlockSize);
    all_items = {
        tr::RetainedBlocks::StashItem{ .block = 0U, .data = make_block(8U) },
        tr::RetainedBlocks::StashItem{ .block = 1U, .data = make_block(9U) },
        tr::RetainedBlocks::StashItem{ .block = 2U, .data = make_block(10U) },
    };
    retained.stash_batch(TorId, info, all_items);
    EXPECT_TRUE(std::empty(retained.take(TorId, 0U)));
    auto const kept_p1 = retained.take(TorId, 1U);
    ASSERT_EQ(2U, std::size(kept_p1));
    EXPECT_EQ(9U, kept_p1[0]->data()[0]);
    EXPECT_EQ(10U, kept_p1[1]->data()[0]);

    // Incomplete pieces are evicted ahead of complete pieces even on aligned pieces.
    auto const aligned_info = tr_block_info{ 4U * BlockSize, 2U * BlockSize };
    retained.set_capacity(2U * BlockSize);
    all_items = {
        tr::RetainedBlocks::StashItem{ .block = 0U, .data = make_block(11U) },
        tr::RetainedBlocks::StashItem{ .block = 1U, .data = make_block(12U) },
        tr::RetainedBlocks::StashItem{ .block = 2U, .data = make_block(13U) },
    };
    retained.stash_batch(TorId, aligned_info, all_items);
    auto const kept_aligned_p0 = retained.take(TorId, 0U);
    ASSERT_EQ(2U, std::size(kept_aligned_p0));
    EXPECT_EQ(11U, kept_aligned_p0[0]->data()[0]);
    EXPECT_EQ(12U, kept_aligned_p0[1]->data()[0]);
    EXPECT_TRUE(std::empty(retained.take(TorId, 1U)));
}

TEST_F(LocalDataWorkersTest, readBufferPoolReusesAcrossVaryingRunSizesAndFallback)
{
    auto const desc = makeDescriptor({ { "a.bin", 4U * BlockSize }, { "b.bin", 4U * BlockSize } }, 4U * BlockSize);
    createFileWithContents(pathOf("a.bin"), patternString(0U, 4U * BlockSize));
    createFileWithContents(pathOf("b.bin"), patternString(4U * BlockSize, 4U * BlockSize));
    auto const local_data = makeLocalData(desc, 2U);

    auto const read_blocks = [&](std::vector<size_t> const& begins) {
        auto results = std::make_shared<std::vector<ReadResult>>(std::size(begins));
        for (auto i = size_t{}; i < std::size(begins); ++i) {
            local_data->read(
                TorId,
                { .begin = begins[i], .end = begins[i] + BlockSize },
                [results, i](tr_torrent_id_t, tr_byte_span_t, tr_error const& error, std::span<uint8_t const> const data) {
                    fillReadResult((*results)[i], error, data);
                });
        }
        EXPECT_TRUE(pumpUntil([results] { return std::ranges::all_of(*results, &ReadResult::done); }));
        return results;
    };

    // Exercise growing run sizes (1 -> 2 -> 4 -> 1 blocks) through the read buffer pool.
    for (
        auto const& batch : {
            std::vector<size_t>{ 0U },
            std::vector<size_t>{ 0U, BlockSize },
            std::vector<size_t>{ 0U, BlockSize, 2U * BlockSize, 3U * BlockSize },
            std::vector<size_t>{ 2U * BlockSize },
        }) {
        auto const results = read_blocks(batch);
        for (auto i = size_t{}; i < std::size(batch); ++i) {
            EXPECT_FALSE((*results)[i].error) << (*results)[i].error;
            EXPECT_EQ(patternString(batch[i], BlockSize), (*results)[i].data);
        }
    }

    // Remove b.bin so a merged read spanning a.bin and b.bin falls back to per-block reads.
    auto const closed = std::make_shared<bool>(false);
    local_data->close_torrent(TorId, [closed](tr_torrent_id_t) { *closed = true; });
    EXPECT_TRUE(pumpUntil([closed] { return *closed; }));
    ASSERT_TRUE(tr_sys_path_remove(pathOf("b.bin")));

    auto const mixed = std::vector<size_t>{ BlockSize, 2U * BlockSize, 3U * BlockSize, 4U * BlockSize, 5U * BlockSize };
    auto const mixed_results = read_blocks(mixed);
    for (auto i = size_t{}; i < 3U; ++i) {
        EXPECT_FALSE((*mixed_results)[i].error) << (*mixed_results)[i].error;
        EXPECT_EQ(patternString(mixed[i], BlockSize), (*mixed_results)[i].data);
    }
    for (auto i = size_t{ 3U }; i < std::size(mixed); ++i) {
        EXPECT_TRUE((*mixed_results)[i].error);
    }

    // Subsequent merged reads on a.bin continue to reuse the pool cleanly.
    auto const after = std::vector<size_t>{ 0U, BlockSize, 2U * BlockSize, 3U * BlockSize };
    auto const after_results = read_blocks(after);
    for (auto i = size_t{}; i < std::size(after); ++i) {
        EXPECT_FALSE((*after_results)[i].error) << (*after_results)[i].error;
        EXPECT_EQ(patternString(after[i], BlockSize), (*after_results)[i].data);
    }

    shutdown(*local_data);
}
