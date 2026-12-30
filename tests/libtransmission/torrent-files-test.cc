// This file Copyright (C) 2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstdlib> // EXIT_SUCCESS, EXIT_FAILURE
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <csignal>

#include <sys/wait.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/torrent-files.h>
#include <libtransmission/torrent-metainfo.h>
#include <libtransmission/types.h>
#include "libtransmission/macros.h"
#include <libtransmission/tr-strbuf.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace
{
class TorrentFilesTest : public ::tr::test::SandboxedTest
{
protected:
    [[nodiscard]] static bool moveAndClean(
        tr_torrent_files const& files,
        std::span<std::string_view const> const roots,
        std::string_view const target,
        tr_error* const error = nullptr)
    {
        auto const leftovers = files.move(roots, target, "name", error);
        if (leftovers) {
            leftovers->remove();
        }
        return leftovers.has_value();
    }

    void expectFailedMoveKeepsSources(std::string_view const target) const
    {
        auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
        auto const roots = std::array<std::string_view, 1>{ download.sv() };
        auto files = tr_torrent_files{};
        files.add("name/a", 1);
        files.add("name/b", 1);
        createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
        createFileWithContents(tr_pathbuf{ download, "/name/b"sv }, "b"sv);

        // Nothing can replace a non-empty dir, so moving the second file fails.
        createFileWithContents(tr_pathbuf{ target, "/name/b/keep"sv }, "keep"sv);

        auto error = tr_error{};
        EXPECT_FALSE(files.move(roots, target, "name", &error));
        EXPECT_TRUE(error);
        expectContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
        expectContents(tr_pathbuf{ download, "/name/b"sv }, "b"sv);
        EXPECT_EQ(
            std::vector<std::string>{ "b" },
            tr_sys_dir_get_files(tr_pathbuf{ target, "/name"sv }, tr_basename_accept_all));
    }
};

// A move only copies its files when they cross a filesystem boundary.
// Skipped where /dev/shm is missing or shares a filesystem with the sandbox.
class TorrentFilesCrossFilesystemTest : public TorrentFilesTest
{
protected:
    void SetUp() override
    {
        TorrentFilesTest::SetUp();

        if (!tr_sys_path_exists("/dev/shm"sv)) {
            GTEST_SKIP() << "no /dev/shm";
        }

        other_filesystem_.emplace("/dev/shm");

        auto const from = tr_pathbuf{ sandboxDir(), "/probe"sv };
        auto const to = tr_pathbuf{ other_filesystem_->path(), "/probe"sv };
        createFileWithContents(from, "probe"sv);
        if (tr_file_rename_or_copy(from, to) != tr_file_moved::Copied) {
            GTEST_SKIP() << "the sandbox is on /dev/shm's filesystem";
        }
    }

    [[nodiscard]] std::string otherFilesystemDir() const
    {
        return other_filesystem_->path();
    }

private:
    std::optional<::tr::test::Sandbox> other_filesystem_;
};
} // namespace

TEST_F(TorrentFilesTest, consolidatesIntoSourceRoot)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const incomplete = tr_pathbuf{ sandboxDir(), "/incomplete"sv };
    auto const roots = std::array<std::string_view, 2>{ download.sv(), incomplete.sv() };
    auto files = tr_torrent_files{};
    files.add("name/first", 1);
    files.add("name/second", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/first"sv }, "first"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/name/second.part"sv }, "second"sv);
    // A normal source leaves a stale .part destination untouched.
    createFileWithContents(tr_pathbuf{ incomplete, "/name/first.part"sv }, "stale"sv);

    ASSERT_TRUE(moveAndClean(files, roots, incomplete));
    expectContents(tr_pathbuf{ incomplete, "/name/first"sv }, "first"sv);
    expectContents(tr_pathbuf{ incomplete, "/name/first.part"sv }, "stale"sv);
    expectContents(tr_pathbuf{ incomplete, "/name/second.part"sv }, "second"sv);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name"sv }));
}

TEST_F(TorrentFilesTest, cleanupPreservesNestedRootAndDestination)
{
    for (auto const destination_is_nested : { false, true }) {
        SCOPED_TRACE(destination_is_nested);
        auto const base = tr_pathbuf{ sandboxDir(), destination_is_nested ? "/destination"sv : "/source"sv };
        auto const download = tr_pathbuf{ base, "/download"sv };
        auto const nested = tr_pathbuf{ download, "/name/nested"sv };
        auto const target = destination_is_nested ? nested : tr_pathbuf{ base, "/target"sv };
        auto const incomplete = destination_is_nested ? tr_pathbuf{ base, "/incomplete"sv } : nested;
        auto const roots = std::array<std::string_view, 2>{ download.sv(), incomplete.sv() };
        auto files = tr_torrent_files{};
        files.add("name/data", 1);
        files.add("name/dir1/file", 1);
        createFileWithContents(tr_pathbuf{ download, "/name/data"sv }, "data"sv);
        createFileWithContents(tr_pathbuf{ download, "/name/dir1/file"sv }, "other"sv);
        // Even junk inside a protected root must survive.
        createFileWithContents(tr_pathbuf{ nested, "/desktop.ini"sv }, "protected"sv);
        // Junk in its parent must still be cleaned.
        createFileWithContents(tr_pathbuf{ download, "/name/desktop.ini"sv }, "junk"sv);

        ASSERT_TRUE(moveAndClean(files, roots, target));
        expectContents(tr_pathbuf{ nested, "/desktop.ini"sv }, "protected"sv);
        expectContents(tr_pathbuf{ target, "/name/data"sv }, "data"sv);
        expectContents(tr_pathbuf{ target, "/name/dir1/file"sv }, "other"sv);
        EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name/data"sv }));
        // A protected subtree must not prevent cleanup of its empty sibling.
        EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name/dir1"sv }));
        EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name/desktop.ini"sv }));
    }
}

TEST_F(TorrentFilesTest, cleanupRemovesJunkAndPreservesOrdinaryEntries)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const target = tr_pathbuf{ sandboxDir(), "/target"sv };
    auto const unused = tr_pathbuf{ sandboxDir(), "/unused"sv };
    auto const roots = std::array<std::string_view, 2>{ download.sv(), unused.sv() };
    auto files = tr_torrent_files{};
    files.add("name/data", 1);
    files.add("name/nested/data", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/data"sv }, "first"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/nested/data"sv }, "second"sv);
    // The nested tree becomes empty; notes.txt keeps its parent alive.
    createFileWithContents(tr_pathbuf{ download, "/name/nested/.DS_Store"sv }, "junk"sv);
    createFileWithContents(
        tr::detail::file_copy_temp_path(tr_pathbuf{ download, "/name/nested/data"sv }),
        "interrupted copy"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/notes.txt"sv }, "notes"sv);
    createFileWithContents(tr_pathbuf{ unused, "/name/desktop.ini"sv }, "unused root"sv);
    ASSERT_TRUE(moveAndClean(files, roots, target));
    expectContents(tr_pathbuf{ target, "/name/data"sv }, "first"sv);
    expectContents(tr_pathbuf{ target, "/name/nested/data"sv }, "second"sv);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name/data"sv }));
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name/nested"sv }));
    expectContents(tr_pathbuf{ download, "/name/notes.txt"sv }, "notes"sv);
    expectContents(tr_pathbuf{ unused, "/name/desktop.ini"sv }, "unused root"sv);
}

TEST_F(TorrentFilesTest, killedMoveLeavesCopiesThatOnlyARetryRemoves)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const incomplete = tr_pathbuf{ sandboxDir(), "/incomplete"sv };
    auto const roots = std::array<std::string_view, 2>{ download.sv(), incomplete.sv() };
    auto files = tr_torrent_files{};
    files.add("name/whole", 5);
    files.add("name/different", 5);
    files.add("name/single", 5);
    createFileWithContents(tr_pathbuf{ download, "/name/whole"sv }, "whole"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/name/whole"sv }, "whole"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/different"sv }, "other"sv);
    createFileWithContents(tr_pathbuf{ incomplete, "/name/different"sv }, "not the same size"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/single"sv }, "single"sv);

    // Without knowing a move was killed, a same-named file may be another torrent's.
    auto leftovers = files.move(roots, download, "name");
    ASSERT_TRUE(leftovers);
    EXPECT_TRUE(std::empty(leftovers->sources));

    files.add_copies_left_by_killed_move(*leftovers, roots, download);
    leftovers->remove();
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ incomplete, "/name/whole"sv }));
    expectContents(tr_pathbuf{ incomplete, "/name/different"sv }, "not the same size"sv);
    expectContents(tr_pathbuf{ download, "/name/whole"sv }, "whole"sv);
    expectContents(tr_pathbuf{ download, "/name/different"sv }, "other"sv);
    expectContents(tr_pathbuf{ download, "/name/single"sv }, "single"sv);
}

TEST_F(TorrentFilesTest, failedMovePutsBackWhatMoved)
{
    expectFailedMoveKeepsSources(tr_pathbuf{ sandboxDir(), "/target"sv });
}

TEST_F(TorrentFilesCrossFilesystemTest, moveRemovesCopiedSources)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const target = tr_pathbuf{ otherFilesystemDir(), "/target"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 1);
    files.add("name/b", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/b"sv }, "b"sv);

    auto error = tr_error{};
    auto const leftovers = files.move(roots, target, "name", &error);
    ASSERT_TRUE(leftovers);
    EXPECT_FALSE(error) << error;
    expectContents(tr_pathbuf{ target, "/name/a"sv }, "a"sv);
    expectContents(tr_pathbuf{ target, "/name/b"sv }, "b"sv);

    // The sources stay until the caller has saved the new location.
    expectContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
    expectContents(tr_pathbuf{ download, "/name/b"sv }, "b"sv);

    leftovers->remove();
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name"sv }));
}

TEST_F(TorrentFilesCrossFilesystemTest, moveThatMayOnlyRenameLeavesACopyAlone)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const target = tr_pathbuf{ otherFilesystemDir(), "/target"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);

    auto error = tr_error{};
    auto needs_copy = false;
    EXPECT_FALSE(files.move(roots, target, "name", &error, &needs_copy));
    EXPECT_TRUE(needs_copy);
    EXPECT_FALSE(error) << error;
    expectContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ target, "/name"sv }));
}

TEST_F(TorrentFilesTest, moveThatMayOnlyRenameRenames)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const target = tr_pathbuf{ sandboxDir(), "/target"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);

    auto error = tr_error{};
    auto needs_copy = false;
    EXPECT_TRUE(files.move(roots, target, "name", &error, &needs_copy));
    EXPECT_FALSE(needs_copy);
    EXPECT_FALSE(error) << error;
    expectContents(tr_pathbuf{ target, "/name/a"sv }, "a"sv);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name/a"sv }));
}

TEST_F(TorrentFilesTest, moveReportsEachFile)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const target = tr_pathbuf{ sandboxDir(), "/target"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 3);
    files.add("name/b", 5);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "aaa"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/b"sv }, "bbbbb"sv);

    auto reports = std::vector<std::tuple<std::string, size_t, uint64_t>>{};
    auto const on_progress = [&reports](tr_torrent_files::MoveProgress const& progress) {
        EXPECT_EQ(2U, progress.file_count);
        EXPECT_EQ(8U, progress.bytes_total);
        reports.emplace_back(progress.subpath, progress.file_index, progress.bytes_done);
    };
    EXPECT_TRUE(files.move(roots, target, "name", nullptr, nullptr, on_progress));

    // renames move each file whole
    using Report = std::tuple<std::string, size_t, uint64_t>;
    EXPECT_EQ((std::vector<Report>{ { "name/a", 0U, 0U }, { "name/b", 1U, 3U } }), reports);
}

TEST_F(TorrentFilesCrossFilesystemTest, moveReportsTheBytesItCopies)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const target = tr_pathbuf{ otherFilesystemDir(), "/target"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 3);
    files.add("name/b", 5);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "aaa"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/b"sv }, "bbbbb"sv);

    auto done = std::vector<uint64_t>{};
    auto const on_progress = [&done](tr_torrent_files::MoveProgress const& progress) {
        done.push_back(progress.bytes_done);
    };
    EXPECT_TRUE(files.move(roots, target, "name", nullptr, nullptr, on_progress));

    EXPECT_TRUE(std::ranges::is_sorted(done));
    ASSERT_FALSE(std::empty(done));
    EXPECT_EQ(8U, done.back());
}

TEST_F(TorrentFilesTest, removeReportsTheFilesItRemoves)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 1);
    files.add("name/sub/b", 1);
    files.add("name/sub/c", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/sub/b"sv }, "b"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/sub/c"sv }, "c"sv);

    auto reports = std::vector<std::pair<size_t, size_t>>{};
    auto error = tr_error{};
    files.remove(roots, tr_sys_path_remove, &error, [&reports](size_t const n_removed, size_t const n_files) {
        reports.emplace_back(n_removed, n_files);
    });

    // the folders couldn't go until their files had, which is no failure
    EXPECT_FALSE(error) << error;
    using Report = std::pair<size_t, size_t>;
    EXPECT_EQ((std::vector<Report>{ { 0U, 3U }, { 1U, 3U }, { 2U, 3U }, { 3U, 3U } }), reports);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name"sv }));
}

// A remove function that takes a whole folder, as a trash function
// does, still brings the count to every file.
TEST_F(TorrentFilesTest, removeCountsTheFilesInAFolderRemovedWhole)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 1);
    files.add("name/sub/b", 1);
    files.add("name/sub/c", 1);
    createFileWithContents(tr_pathbuf{ download, "/name/a"sv }, "a"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/sub/b"sv }, "b"sv);
    createFileWithContents(tr_pathbuf{ download, "/name/sub/c"sv }, "c"sv);

    auto removed = std::vector<std::string>{};
    auto const remove_whole = [&removed](std::string_view const path, tr_error* /*error*/) {
        removed.emplace_back(tr_sys_path_basename(path));
        auto ec = std::error_code{};
        std::filesystem::remove_all(std::filesystem::path{ std::u8string{ std::begin(path), std::end(path) } }, ec);
        return !ec;
    };

    auto reports = std::vector<std::pair<size_t, size_t>>{};
    files.remove(roots, remove_whole, nullptr, [&reports](size_t const n_removed, size_t const n_files) {
        reports.emplace_back(n_removed, n_files);
    });

    using Report = std::pair<size_t, size_t>;
    EXPECT_EQ((std::vector<std::string>{ "name" }), removed);
    EXPECT_EQ((std::vector<Report>{ { 0U, 3U }, { 3U, 3U } }), reports);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, "/name"sv }));
}

TEST_F(TorrentFilesCrossFilesystemTest, failedMoveKeepsCopiedSources)
{
    expectFailedMoveKeepsSources(tr_pathbuf{ otherFilesystemDir(), "/target"sv });
}

#ifndef _WIN32
TEST_F(TorrentFilesCrossFilesystemTest, killDuringCopyLeavesEverySourceInPlace)
{
    // A rename carries `a` to the target. Only a copy can carry `b`.
    auto constexpr BSize = uint64_t{ 256U } * 1024U * 1024U;
    auto const rename_root = tr_pathbuf{ sandboxDir(), "/rename-root"sv };
    auto const copy_root = tr_pathbuf{ otherFilesystemDir(), "/copy-root"sv };
    auto const target = tr_pathbuf{ sandboxDir(), "/target"sv };
    auto const roots = std::array<std::string_view, 2>{ rename_root.sv(), copy_root.sv() };
    auto files = tr_torrent_files{};
    files.add("name/a", 1);
    files.add("name/b", BSize);
    auto const source_a = tr_pathbuf{ rename_root, "/name/a"sv };
    auto const source_b = tr_pathbuf{ copy_root, "/name/b"sv };
    createFileWithContents(source_a, "a"sv);
    createFileWithContents(source_b, ""sv);
    auto const fd = tr_sys_file_open(source_b, TR_SYS_FILE_WRITE, 0);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);
    ASSERT_TRUE(tr_sys_file_truncate(fd, BSize));
    tr_sys_file_close(fd);

    auto const target_b = tr_pathbuf{ target, "/name/b"sv };
    auto const temp_b = tr::detail::file_copy_temp_path(target_b);

    auto const pid = fork();
    ASSERT_NE(-1, pid);
    if (pid == 0) {
        _exit(files.move(roots, target, "name") ? EXIT_SUCCESS : EXIT_FAILURE);
    }

    while (!tr_sys_path_exists(temp_b)) {
        std::this_thread::yield();
    }
    kill(pid, SIGKILL);
    auto status = 0;
    ASSERT_EQ(pid, waitpid(pid, &status, 0));
    if (!WIFSIGNALED(status)) {
        GTEST_SKIP() << "the copy finished before the kill landed";
    }

    expectContents(source_a, "a"sv);
    EXPECT_EQ(BSize, tr_sys_path_get_info(source_b).value_or(tr_sys_path_info{}).size);
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ target, "/name/a"sv }));
    EXPECT_FALSE(tr_sys_path_exists(target_b));

    // A retry finishes the move and replaces what the kill left.
    ASSERT_TRUE(moveAndClean(files, roots, target));
    expectContents(tr_pathbuf{ target, "/name/a"sv }, "a"sv);
    EXPECT_EQ(BSize, tr_sys_path_get_info(target_b).value_or(tr_sys_path_info{}).size);
    EXPECT_FALSE(tr_sys_path_exists(temp_b));
    EXPECT_FALSE(tr_sys_path_exists(source_a));
    EXPECT_FALSE(tr_sys_path_exists(source_b));
}
#endif

TEST_F(TorrentFilesTest, removePreservesRootsWithoutMatchingFiles)
{
    auto const used = tr_pathbuf{ sandboxDir(), "/used"sv };
    auto const unused = tr_pathbuf{ sandboxDir(), "/unused"sv };
    auto const roots = std::array<std::string_view, 2>{ used.sv(), unused.sv() };
    auto files = tr_torrent_files{};
    files.add("name/data", 1);
    createFileWithContents(tr_pathbuf{ used, "/name/data"sv }, "data"sv);
    auto const junk = tr_pathbuf{ unused, "/name/desktop.ini"sv };
    auto const empty = tr_pathbuf{ unused, "/name/empty"sv };
    createFileWithContents(junk, "foreign"sv);
    ASSERT_TRUE(tr_sys_dir_create(empty, TR_SYS_DIR_CREATE_PARENTS, 0700));

    files.remove(roots, tr_sys_path_remove);

    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ used, "/name"sv }));
    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(junk, contents));
    EXPECT_EQ("foreign"sv, (std::string_view{ contents.data(), contents.size() }));
    EXPECT_TRUE(tr_sys_path_exists(empty));

    // A previously used root is also left alone after its data is deleted by hand.
    auto const data = tr_pathbuf{ used, "/name/data"sv };
    auto const leftover_junk = tr_pathbuf{ used, "/name/.DS_Store"sv };
    auto const leftover_empty = tr_pathbuf{ used, "/name/empty"sv };
    createFileWithContents(data, "data"sv);
    createFileWithContents(leftover_junk, "junk"sv);
    ASSERT_TRUE(tr_sys_dir_create(leftover_empty, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_sys_path_remove(data));

    files.remove(roots, tr_sys_path_remove);

    expectContents(leftover_junk, "junk"sv);
    EXPECT_TRUE(tr_sys_path_exists(leftover_empty));
}

TEST_F(TorrentFilesTest, removeIsolatesCleanupToMovedFiles)
{
    auto const outer = tr_pathbuf{ sandboxDir(), "/outer"sv };
    auto const download = tr_pathbuf{ outer, "/download"sv };
    auto const outer_empty = tr_pathbuf{ outer, "/victim_empty"sv };
    auto const outer_junk = tr_pathbuf{ outer, "/.DS_Store"sv };
    auto const outer_target = tr_pathbuf{ outer, "/target"sv };
    auto const outer_target_junk = tr_pathbuf{ outer_target, "/.DS_Store"sv };
    ASSERT_TRUE(tr_sys_dir_create(outer_empty, TR_SYS_DIR_CREATE_PARENTS, 0700));
    createFileWithContents(outer_junk, "outer junk"sv);
    createFileWithContents(outer_target_junk, "target junk"sv);

    // Single-file torrent with traversal info.name: its sanitized file is removed
    // while the parent directory and download-dir itself are untouched.
    auto const pieces = std::string(20U, 'A');
    auto const info = "d6:lengthi16384e4:name4:../.12:piece lengthi16384e6:pieces20:" + pieces + "e";
    auto const benc = "d4:info" + info + "e";
    auto metainfo = tr_torrent_metainfo{};
    ASSERT_TRUE(metainfo.parse_benc(benc));
    ASSERT_EQ("../."sv, metainfo.name());

    auto const single_file = tr_pathbuf{ download, '/', metainfo.file_subpath(0) };
    createFileWithContents(single_file, "payload"sv);
    auto const roots = std::array<std::string_view, 1>{ download.sv() };

    auto error = tr_error{};
    metainfo.files().remove(roots, tr_sys_path_remove, &error);
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_exists(single_file));
    EXPECT_TRUE(tr_sys_path_exists(download));
    EXPECT_TRUE(tr_sys_path_exists(outer_empty));
    expectContents(outer_junk, "outer junk"sv);

    // Multi-file torrent whose name traverses to a sibling directory: only the
    // sanitized subtree inside download-dir is cleaned up.
    auto const sanitized_root = tr_torrent_files::sanitize_subpath("../target"sv);
    auto files = tr_torrent_files{};
    files.add(tr_pathbuf{ sanitized_root, "/data.bin"sv }, 4U);
    createFileWithContents(tr_pathbuf{ download, '/', sanitized_root, "/data.bin"sv }, "data"sv);
    createFileWithContents(tr_pathbuf{ download, '/', sanitized_root, "/.DS_Store"sv }, "junk"sv);

    error = {};
    files.remove(roots, tr_sys_path_remove, &error);
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ download, '/', sanitized_root }));
    EXPECT_TRUE(tr_sys_path_exists(outer_target));
    expectContents(outer_target_junk, "target junk"sv);
}

TEST_F(TorrentFilesTest, removeSkipsEmptyRootsWithoutTouchingSiblings)
{
    auto const outer = tr_pathbuf{ sandboxDir(), "/outer"sv };
    auto const download = tr_pathbuf{ outer, "/download"sv };
    auto const inner_empty = tr_pathbuf{ download, "/unrelated_empty"sv };
    auto const inner_junk = tr_pathbuf{ download, "/.DS_Store"sv };
    auto const outer_empty = tr_pathbuf{ outer, "/victim_empty"sv };
    auto const outer_junk = tr_pathbuf{ outer, "/.DS_Store"sv };
    ASSERT_TRUE(tr_sys_dir_create(inner_empty, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_sys_dir_create(outer_empty, TR_SYS_DIR_CREATE_PARENTS, 0700));
    createFileWithContents(inner_junk, "inner junk"sv);
    createFileWithContents(outer_junk, "outer junk"sv);

    auto error = tr_error{};
    auto const empty_files = tr_torrent_files{};
    empty_files.remove(download, tr_sys_path_remove, &error);

    EXPECT_FALSE(error) << error;
    EXPECT_TRUE(tr_sys_path_exists(download));
    EXPECT_TRUE(tr_sys_path_exists(inner_empty));
    expectContents(inner_junk, "inner junk"sv);
    EXPECT_TRUE(tr_sys_path_exists(outer_empty));
    expectContents(outer_junk, "outer junk"sv);
}

TEST_F(TorrentFilesTest, removeHandlesNearNameMaxFilename)
{
    auto const download = tr_pathbuf{ sandboxDir(), "/download"sv };
    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto const long_name = std::string(250U, 'a');
    auto files = tr_torrent_files{};
    files.add(long_name, 4U);
    auto const long_path = tr_pathbuf{ download, '/', long_name };
    createFileWithContents(long_path, "long"sv);

    auto error = tr_error{};
    files.remove(roots, tr_sys_path_remove, &error);

    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_exists(long_path));
}

#ifndef _WIN32
TEST_F(TorrentFilesTest, removeDoesNotFollowDirectorySymlinks)
{
    auto const outer = tr_pathbuf{ sandboxDir(), "/outer"sv };
    auto const download = tr_pathbuf{ outer, "/download"sv };
    auto const target = tr_pathbuf{ outer, "/target"sv };
    auto const target_junk = tr_pathbuf{ target, "/.DS_Store"sv };
    createFileWithContents(target_junk, "target junk"sv);

    auto files = tr_torrent_files{};
    files.add("sym/data.bin"sv, 4U);
    createFileWithContents(tr_pathbuf{ download, "/sym/data.bin"sv }, "data"sv);
    auto const link_path = tr_pathbuf{ download, "/sym/escape"sv };
    ASSERT_EQ(0, symlink(target.c_str(), link_path.c_str()));

    auto const roots = std::array<std::string_view, 1>{ download.sv() };
    auto error = tr_error{};
    files.remove(roots, tr_sys_path_remove, &error);

    EXPECT_FALSE(error) << error;
    EXPECT_TRUE(tr_sys_path_exists(target));
    expectContents(target_junk, "target junk"sv);
}
#endif

TEST_F(TorrentFilesTest, isValidSubpathComponent)
{
    static auto constexpr IsWin32 = TR_IF_WIN32(true, false);

    // Invalid on every platform
    for (auto const bad : { ""sv, "."sv, ".."sv, "a/b"sv, "a\0b"sv, "a\tb"sv, "a\nb"sv }) {
        SCOPED_TRACE(bad);
        EXPECT_FALSE(tr_torrent_files::is_valid_subpath_component(bad, true));
        EXPECT_FALSE(tr_torrent_files::is_valid_subpath_component(bad, false));
    }

    // Valid on every platform
    for (auto const good : { "hello-world.txt"sv, ".hidden"sv, "Snow Leopard"sv, "10.6"sv }) {
        SCOPED_TRACE(good);
        EXPECT_TRUE(tr_torrent_files::is_valid_subpath_component(good, true));
        EXPECT_TRUE(tr_torrent_files::is_valid_subpath_component(good, false));
    }

    // Invalid on Windows (and portable mode), legal filenames on POSIX
    for (
        auto const win32_bad : {
            R"(hello\world.txt)"sv,
            R"(..\..\escaped.txt)"sv,
            "victim.txt:ads"sv,
            "C:"sv,
            ".. "sv,
            "foo."sv,
            " foo"sv,
            "CON"sv,
            "NUL.txt"sv,
            "COM1"sv,
        }) {
        SCOPED_TRACE(win32_bad);
        EXPECT_FALSE(tr_torrent_files::is_valid_subpath_component(win32_bad, false));
        EXPECT_EQ(!IsWin32, tr_torrent_files::is_valid_subpath_component(win32_bad, true));
    }
}

TEST_F(TorrentFilesTest, add)
{
    auto constexpr Path = "/hello/world"sv;
    auto constexpr Size = size_t{ 1024 };

    auto files = tr_torrent_files{};
    EXPECT_EQ(size_t{ 0U }, files.file_count());
    EXPECT_TRUE(std::empty(files));

    auto const file_index = files.add(Path, Size);
    EXPECT_EQ(tr_file_index_t{ 0U }, file_index);
    EXPECT_EQ(size_t{ 1U }, files.file_count());
    EXPECT_EQ(Size, files.file_size(file_index));
    EXPECT_EQ(Path, files.path(file_index));
    EXPECT_FALSE(std::empty(files));
}

TEST_F(TorrentFilesTest, setPath)
{
    auto constexpr Path1 = "/hello/world"sv;
    auto constexpr Path2 = "/hello/there"sv;
    auto constexpr Size = size_t{ 2048 };

    auto files = tr_torrent_files{};
    auto const file_index = files.add(Path1, Size);
    EXPECT_EQ(Path1, files.path(file_index));
    EXPECT_EQ(Size, files.file_size(file_index));

    files.set_path(file_index, Path2);
    EXPECT_EQ(Path2, files.path(file_index));
    EXPECT_EQ(Size, files.file_size(file_index));
}

TEST_F(TorrentFilesTest, clear)
{
    auto constexpr Path1 = "/hello/world"sv;
    auto constexpr Path2 = "/hello/there"sv;
    auto constexpr Size = size_t{ 2048 };

    auto files = tr_torrent_files{};
    files.add(Path1, Size);
    EXPECT_EQ(size_t{ 1U }, files.file_count());
    files.add(Path2, Size);
    EXPECT_EQ(size_t{ 2U }, files.file_count());

    files.clear();
    EXPECT_TRUE(std::empty(files));
    EXPECT_EQ(size_t{ 0U }, files.file_count());
}

TEST_F(TorrentFilesTest, sortedByPath)
{
    auto files = tr_torrent_files{};
    files.add("name/c"sv, 3U);
    files.add("name/a"sv, 1U);
    files.add("name/b"sv, 2U);

    auto const expected = std::vector<std::pair<std::string_view, uint64_t>>{
        { "name/a"sv, 1U },
        { "name/b"sv, 2U },
        { "name/c"sv, 3U },
    };
    EXPECT_EQ(expected, files.sorted_by_path());
}

TEST_F(TorrentFilesTest, findDuplicatePath)
{
    auto files = tr_torrent_files{};
    EXPECT_EQ(std::nullopt, files.find_duplicate_path());

    files.add("name/a"sv, 1U);
    EXPECT_EQ(std::nullopt, files.find_duplicate_path());

    files.add("name/c"sv, 3U);
    files.add("name/b"sv, 2U);
    EXPECT_EQ(std::nullopt, files.find_duplicate_path());

    files.add("name/b"sv, 4U);
    EXPECT_EQ("name/b"sv, files.find_duplicate_path());
}

TEST_F(TorrentFilesTest, find)
{
    static auto constexpr Contents = "hello"sv;
    auto const filename = tr_pathbuf{ sandboxDir(), "/first_dir/hello.txt"sv };
    createFileWithContents(std::string{ filename }, std::data(Contents), std::size(Contents));

    auto files = tr_torrent_files{};
    auto const file_index = files.add("first_dir/hello.txt", 1024);

    auto const search_path_1 = tr_pathbuf{ sandboxDir() };
    auto const search_path_2 = tr_pathbuf{ "/tmp"sv };

    auto search_path = std::vector<std::string_view>{ search_path_1.sv(), search_path_2.sv() };
    auto found = files.find(file_index, search_path);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(filename, found->filename());
    EXPECT_EQ(search_path_1, found->base);
    EXPECT_EQ("first_dir/hello.txt"sv, found->subpath);
    EXPECT_FALSE(found->is_partial);

    // same search, but with the search paths reversed
    search_path = std::vector<std::string_view>{ search_path_2.sv(), search_path_1.sv() };
    found = files.find(file_index, search_path);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(filename, found->filename());

    // now make it an incomplete file
    auto const partial_filename = tr_pathbuf{ filename, tr_torrent_files::PartialFileSuffix };
    EXPECT_TRUE(tr_sys_path_rename(filename, partial_filename));
    search_path = std::vector<std::string_view>{ search_path_1.sv(), search_path_2.sv() };
    found = files.find(file_index, search_path);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(partial_filename, found->filename());
    EXPECT_EQ(search_path_1, found->base);
    EXPECT_EQ("first_dir/hello.txt"sv, found->subpath);
    EXPECT_TRUE(found->is_partial);

    // same search, but with the search paths reversed
    search_path = std::vector<std::string_view>{ search_path_2.sv(), search_path_1.sv() };
    found = files.find(file_index, search_path);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(partial_filename, found->filename());

    // what about if we look for a file that does not exist
    EXPECT_TRUE(tr_sys_path_remove(partial_filename));
    EXPECT_FALSE(files.find(file_index, search_path));
}

TEST_F(TorrentFilesTest, hasAnyLocalData)
{
    static auto constexpr Contents = "hello"sv;
    auto const filename = tr_pathbuf{ sandboxDir(), "/first_dir/hello.txt"sv };
    createFileWithContents(std::string{ filename }, std::data(Contents), std::size(Contents));

    auto files = tr_torrent_files{};
    files.add("first_dir/hello.txt", 1024);

    auto const search_path_1 = tr_pathbuf{ sandboxDir() };
    auto const search_path_2 = tr_pathbuf{ "/tmp"sv };

    auto const search_path = std::vector<std::string_view>{ search_path_1.sv(), search_path_2.sv() };
    auto const span = std::span{ search_path };
    EXPECT_TRUE(files.has_any_local_data(span));
    EXPECT_TRUE(files.has_any_local_data(span.first(1U)));
    EXPECT_FALSE(files.has_any_local_data(span.subspan(1U)));
    EXPECT_FALSE(files.has_any_local_data({}));
}

TEST_F(TorrentFilesTest, mimeType)
{
    auto const filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/alice_in_wonderland_librivox_archive.torrent"sv };
    auto metainfo = tr_torrent_metainfo{};
    EXPECT_TRUE(metainfo.parse_torrent_file(filename));
    EXPECT_EQ("audio/mpeg"sv, metainfo.files().primary_mime_type());
}

TEST_F(TorrentFilesTest, mimeTypeVideoMp4)
{
    auto files = tr_torrent_files{};
    files.add("name/name.mp4"sv, 4'500'000'000U);
    files.add("name/name.info"sv, 2048U);
    files.add("name/SHA512sum"sv, 139U);
    EXPECT_EQ("video/mp4"sv, files.primary_mime_type());
}

TEST_F(TorrentFilesTest, sanitizeSubpathReservedCharacters)
{
    static auto constexpr Win32ReservedChars = "\"*:<>?\\/|"sv;
    static auto constexpr IsWin32 = TR_IF_WIN32(true, false);

    auto input = std::string{};
    auto portable_expected = std::string{};
    auto os_specific_expected = std::string{};
    for (auto byte = 0; byte <= 0xff; ++byte) {
        auto const ch = static_cast<char>(byte);
        auto const is_common_reserved = byte <= 31 || ch == '/';
        auto const is_win32_reserved = Win32ReservedChars.contains(ch);

        input.push_back(ch);
        portable_expected.push_back(is_common_reserved || is_win32_reserved ? '_' : ch);
        os_specific_expected.push_back(is_common_reserved || (IsWin32 && is_win32_reserved) ? '_' : ch);
    }

    EXPECT_EQ(portable_expected, tr_torrent_files::sanitize_subpath(input, false));
    EXPECT_EQ(os_specific_expected, tr_torrent_files::sanitize_subpath(input, true));
}

TEST_F(TorrentFilesTest, sanitizeSubpathReservedNames)
{
    static auto constexpr ReservedNames = std::to_array<std::string_view>({
        "AUX"sv,  "CON"sv,  "NUL"sv,  "PRN"sv,  "COM1"sv, "COM2"sv, "COM3"sv, "COM4"sv, "COM5"sv,   "COM6"sv,
        "COM7"sv, "COM8"sv, "COM9"sv, "COM¹"sv, "COM²"sv, "COM³"sv, "LPT¹"sv, "LPT²"sv, "LPT³"sv,   "LPT1"sv,
        "LPT2"sv, "LPT3"sv, "LPT4"sv, "LPT5"sv, "LPT6"sv, "LPT7"sv, "LPT8"sv, "LPT9"sv, "CONIN$"sv, "CONOUT$"sv,
    });
    static auto constexpr NotReserved = std::to_array<std::string_view>({
        ""sv,     ".foo"sv, "AUXILIARY"sv, "COM0"sv, "COM10"sv,   "COM10.txt"sv, "COM⁰"sv,   "COM⁴"sv,     "COM⁵"sv,
        "COM⁶"sv, "COM⁷"sv, "COM⁸"sv,      "COM⁹"sv, "CONSOLE"sv, "CONIN"sv,     "CONOUT"sv, "LPT0"sv,     "LPT10"sv,
        "LPT⁰"sv, "LPT⁴"sv, "LPT⁵"sv,      "LPT⁶"sv, "LPT⁷"sv,    "LPT⁸"sv,      "LPT⁹"sv,   "NULx.txt"sv, "PRN_suffix"sv,
    });
    static auto constexpr IsWin32 = TR_IF_WIN32(true, false);

    auto const expect_reserved = [](std::string_view path) {
        auto expected = std::string{ "_" };
        expected.append(path);
        EXPECT_EQ(expected, tr_torrent_files::sanitize_subpath(path, false)) << path;
        expected = IsWin32 ? std::string{ "_" } : std::string{};
        expected.append(path);
        EXPECT_EQ(expected, tr_torrent_files::sanitize_subpath(path)) << path;
    };
    auto const expect_not_reserved = [](std::string_view path) {
        EXPECT_EQ(path, tr_torrent_files::sanitize_subpath(path, false)) << path;
        EXPECT_EQ(path, tr_torrent_files::sanitize_subpath(path)) << path;
    };

    for (auto const name : ReservedNames) {
        auto near_miss = std::string{ name };
        near_miss += 'x';
        expect_not_reserved(near_miss);

        for (auto const suffix : { ""sv, ".txt"sv, ".tar.gz"sv }) {
            auto input = std::string{ name };
            input.append(suffix);

            expect_reserved(input);

            auto lowercase = input;
            for (auto& ch : lowercase) {
                if (ch >= 'A' && ch <= 'Z') {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            expect_reserved(lowercase);

            auto mixed_case = std::string{ name };
            auto lowercase_next = false;
            for (auto& ch : mixed_case) {
                if (ch >= 'A' && ch <= 'Z') {
                    if (lowercase_next) {
                        ch = static_cast<char>(ch - 'A' + 'a');
                    }
                    lowercase_next = !lowercase_next;
                }
            }
            mixed_case.append(suffix);
            expect_reserved(mixed_case);
        }
    }

    for (auto const path : NotReserved) {
        expect_not_reserved(path);
    }

    EXPECT_EQ(""sv, tr_torrent_files::sanitize_subpath("."sv, false));
    EXPECT_EQ(""sv, tr_torrent_files::sanitize_subpath(".."sv, false));
    EXPECT_EQ(IsWin32 ? ""sv : "_."sv, tr_torrent_files::sanitize_subpath("."sv));
    EXPECT_EQ(IsWin32 ? ""sv : "_.."sv, tr_torrent_files::sanitize_subpath(".."sv));
}

TEST_F(TorrentFilesTest, sanitizeSubpathWin32TrailingCharacters)
{
    static auto constexpr IsWin32 = TR_IF_WIN32(true, false);
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { " name "sv, "name"sv },
        { "name..."sv, "name"sv },
        { "name. "sv, "name"sv },
        { "name . "sv, "name"sv },
        { " NUL. "sv, "_NUL"sv },
    });

    for (auto const& [path, win32_expected] : Tests) {
        EXPECT_EQ(IsWin32 ? win32_expected : path, tr_torrent_files::sanitize_subpath(path, true)) << path;
        EXPECT_EQ(win32_expected, tr_torrent_files::sanitize_subpath(path, false)) << path;
    }

    // Only ASCII space (0x20) is stripped
    auto constexpr TabbedPath = "\tname\n"sv;
    auto constexpr TabbedExpected = "_name_"sv;
    EXPECT_EQ(TabbedExpected, tr_torrent_files::sanitize_subpath(TabbedPath, true));
    EXPECT_EQ(TabbedExpected, tr_torrent_files::sanitize_subpath(TabbedPath, false));

    auto constexpr WhitespaceOnly = " "sv;
    auto constexpr WhitespaceOnlyExpectedWin32 = ""sv;
    auto constexpr WhitespaceOnlyExpectedOthers = " ";
    EXPECT_EQ(
        IsWin32 ? WhitespaceOnlyExpectedWin32 : WhitespaceOnlyExpectedOthers,
        tr_torrent_files::sanitize_subpath(WhitespaceOnly, true));
    EXPECT_EQ(WhitespaceOnlyExpectedWin32, tr_torrent_files::sanitize_subpath(WhitespaceOnly, false));
}

TEST_F(TorrentFilesTest, sanitizeSubpathAppends)
{
    auto output = std::string{ "prefix" };
    tr_torrent_files::sanitize_subpath("NUL.txt"sv, output, false);
    EXPECT_EQ("prefix_NUL.txt"sv, output);

    tr_torrent_files::sanitize_subpath("A/B"sv, output, false);
    EXPECT_EQ("prefix_NUL.txtA_B"sv, output);

    tr_torrent_files::sanitize_subpath(""sv, output, false);
    EXPECT_EQ("prefix_NUL.txtA_B"sv, output);
}

TEST_F(TorrentFilesTest, totalSizeSaturatesOnOverflow)
{
    auto constexpr MaxU64 = std::numeric_limits<uint64_t>::max();
    auto files = tr_torrent_files{};
    files.add("dir/a"sv, MaxU64 - 10U);
    files.add("dir/b"sv, 10U);
    EXPECT_EQ(MaxU64, files.total_size());

    files.add("dir/c"sv, 1U);
    EXPECT_EQ(MaxU64, files.total_size());
}
