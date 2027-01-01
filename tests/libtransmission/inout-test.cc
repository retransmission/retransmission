// This file Copyright © Retransmission authors and contributors.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/constants.h>
#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/inout.h>
#include <libtransmission/open-files.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>

#include "session-fixtures.h"

namespace
{
using InOutTest = tr::test::SessionTest;
using namespace std::literals;

// A vectored write that writes at most 10000 bytes per call, as a kernel
// may, so a call can stop inside a buffer.
auto n_short_writes = size_t{};
bool writeAtMost10000(
    tr_sys_file_t const fd,
    std::span<std::span<uint8_t const> const> const bufs,
    uint64_t const offset,
    uint64_t* const bytes_written,
    tr_error* const error)
{
    ++n_short_writes;
    auto clipped = std::vector<std::span<uint8_t const>>{};
    auto left = size_t{ 10000U };
    for (auto const buf : bufs) {
        if (left == 0U) {
            break;
        }
        clipped.push_back(buf.first(std::min(left, std::size(buf))));
        left -= std::size(clipped.back());
    }
    return tr_sys_file_write_at_v(fd, clipped, offset, bytes_written, error);
}

TEST_F(InOutTest, gatheredWriteSkipsALeadingEmptyBuffer)
{
    auto const path = tr_pathbuf{ sandboxDir(), "/empty-first.bin"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    // Over 1 MiB, so the copying write takes the second buffer alone.
    auto const data = std::vector<uint8_t>(size_t{ 2U } * 1024U * 1024U, uint8_t{ 7U });
    auto const bufs = std::array{ std::span<uint8_t const>{}, std::span<uint8_t const>{ data } };

    auto error = tr_error{};
    EXPECT_TRUE(tr::detail::write_entire_bufs(fd, 0U, bufs, error, tr_sys_file_write_at_v_by_copy)) << error;
    EXPECT_TRUE(tr_sys_file_close(fd));

    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(path, contents));
    ASSERT_EQ(std::size(data), std::size(contents));
    EXPECT_TRUE(std::ranges::all_of(contents, [](char const ch) { return ch == 7; }));
}

TEST_F(InOutTest, gatheredWriteFinishesAShortWriteThatStopsInsideABuffer)
{
    auto const path = tr_pathbuf{ sandboxDir(), "/short.bin"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    // The first call writes 10000 bytes, stopping 2000 bytes into the second buffer.
    auto data = std::vector<uint8_t>(24000U);
    for (size_t i = 0U; i < std::size(data); ++i) {
        data[i] = static_cast<uint8_t>(i % 251U);
    }
    auto const bytes = std::span<uint8_t const>{ data };
    auto const bufs = std::array{ bytes.first(8000U), bytes.subspan(8000U, 8000U), bytes.subspan(16000U) };

    n_short_writes = 0U;
    auto error = tr_error{};
    EXPECT_TRUE(tr::detail::write_entire_bufs(fd, 0U, bufs, error, writeAtMost10000)) << error;
    EXPECT_TRUE(tr_sys_file_close(fd));

    // The rest of the second buffer goes alone, then the third in one more call.
    EXPECT_EQ(2U, n_short_writes);
    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(path, contents));
    ASSERT_EQ(std::size(data), std::size(contents));
    EXPECT_TRUE(std::equal(std::begin(data), std::end(data), std::begin(contents), [](uint8_t a, char b) {
        return a == static_cast<uint8_t>(b);
    }));
}

TEST_F(InOutTest, writeFailsWhenExistingFileCannotBeOpened)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);

    auto const path = tr_torrentFindFile(tor, 0U);
    ASSERT_FALSE(std::empty(path));

    auto error = tr_error{};
    // tr_ioWrite() must run in the session thread; block until it's done
    auto const write_block = [session = session_, tor, &error] {
        auto const buf = std::vector<uint8_t>(TrBlockSize);
        error = tr_ioWrite(*tor->storage_descriptor(), session->openFiles(), tor->block_loc(0U).byte, buf);
    };

    // The fixture's verify closes the files it read, so warm the fd pool
    // with a write that succeeds: this is the steady state of a torrent
    // that's been receiving blocks from peers.
    blockingRunInSessionThread(write_block);
    ASSERT_FALSE(error) << error;

    // Evict the pooled fd, then make the path unopenable by replacing
    // the file with a directory.
    blockingRunInSessionThread([session = session_, tor] { session->openFiles().close_torrent(tor->id()); });
    ASSERT_TRUE(tr_sys_path_remove(path));
    ASSERT_TRUE(tr_sys_dir_create(path, 0, 0700));

    // The next write has to reopen the path. It must report the failure
    // to its caller: returning success would make the caller discard the
    // data, leaving pieces that later fail verification. Turning that
    // into the torrent's local error is on_block_written()'s job, which
    // TorrentDiskIoTest.failedWriteStopsTorrent covers.
    blockingRunInSessionThread(write_block);
    EXPECT_TRUE(error);
}
TEST_F(InOutTest, readFailsWhenFileIsShorterThanExpected)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);

    auto const path = tr_torrentFindFile(tor, 0U);
    ASSERT_FALSE(std::empty(path));

    // Something outside Transmission empties the file.
    createFileWithContents(path, ""sv);

    // The read must fail. Reporting success would hand the caller a
    // buffer whose bytes past the end of the file were never written.
    auto error = tr_error{};
    blockingRunInSessionThread([session = session_, tor, &error] {
        auto buf = std::vector<uint8_t>(TrBlockSize);
        error = tr_ioRead(*tor->storage_descriptor(), session->openFiles(), 0U, buf);
    });
    EXPECT_TRUE(error);
}

TEST_F(InOutTest, gatheredWriteSkipsAnEmptyBufferAfterAShortWrite)
{
    auto const path = tr_pathbuf{ sandboxDir(), "/short-then-empty.bin"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    // The first call stops 2000 bytes into the second buffer, and an empty one follows it.
    auto const data = std::vector<uint8_t>(16000U, uint8_t{ 7U });
    auto const bytes = std::span<uint8_t const>{ data };
    auto const bufs = std::array{ bytes.first(8000U), bytes.subspan(8000U), std::span<uint8_t const>{} };

    n_short_writes = 0U;
    auto error = tr_error{};
    EXPECT_TRUE(tr::detail::write_entire_bufs(fd, 0U, bufs, error, writeAtMost10000)) << error;
    EXPECT_TRUE(tr_sys_file_close(fd));

    // The rest of the second buffer goes alone, and the empty one is never written.
    EXPECT_EQ(1U, n_short_writes);
    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(path, contents));
    EXPECT_EQ(std::size(data), std::size(contents));
}

} // namespace
