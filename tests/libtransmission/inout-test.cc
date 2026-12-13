// This file Copyright © Retransmission authors and contributors.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <functional>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/constants.h>
#include <libtransmission/error.h>
#include <libtransmission/file.h>
#include <libtransmission/inout.h>
#include <libtransmission/open-files.h>
#include <libtransmission/torrent.h>

#include "test-fixtures.h"

namespace
{
using InOutTest = tr::test::SessionTest;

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
} // namespace
