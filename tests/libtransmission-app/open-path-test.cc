// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <optional>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/file-utils.h> // tr_file_save()
#include <libtransmission/file.h>
#include <libtransmission/quark.h>
#include <libtransmission/torrent-files.h> // tr_torrent_files::sanitize_subpath()

#include "libtransmission-app/open-path.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent.h"

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

namespace
{

using namespace std::literals;
using namespace tr::app;

// exposes the session type, which a live session learns from the server
class TestSession : public Session
{
public:
    using Session::Session;
    using Session::set_session_type;
};

class AppOpenPathTest
    : public SandboxedTest
    , public SessionUnderTest<TestSession>
{
protected:
    void SetUp() override
    {
        session_.set_session_type(Session::Type::Local);
    }

    [[nodiscard]] std::string path(std::string_view const subpath) const
    {
        return std::empty(subpath) ? sandbox_dir() : fmt::format("{:s}/{:s}", sandbox_dir(), subpath);
    }

    void make_folder(std::string_view const subpath) const
    {
        ASSERT_TRUE(tr_sys_dir_create(path(subpath), TR_SYS_DIR_CREATE_PARENTS, 0777));
    }

    void make_file(std::string_view const subpath) const
    {
        ASSERT_TRUE(tr_file_save(path(subpath), "data"sv));
    }

    // a torrent whose `current_dir` is `path(current_subdir)`
    [[nodiscard]] Torrent make_torrent(
        std::string_view const name,
        bool const is_folder,
        bool const is_done = true,
        std::string_view const current_subdir = {}) const
    {
        auto tor = Torrent{ prefs_, 1 };
        tor.update(make_row(
            1,
            kv(TR_KEY_current_dir, path(current_subdir)),
            kv(TR_KEY_is_folder, is_folder),
            kv(TR_KEY_left_until_done, is_done ? 0 : 1),
            kv(TR_KEY_metadata_percent_complete, 1.0),
            kv(TR_KEY_name, name)));
        return tor;
    }
};

} // namespace

TEST_F(AppOpenPathTest, opensNothingUnlessTheFilesAreOnThisMachine)
{
    make_folder("bravo"sv);
    auto const tor = make_torrent("bravo"sv, true);

    for (auto const type : { std::optional{ Session::Type::Remote }, std::optional<Session::Type>{} }) {
        session_.set_session_type(type);
        EXPECT_FALSE(can_open_path(session_, tor));
        EXPECT_FALSE(open_folder_path(session_, tor));
        EXPECT_FALSE(open_torrent_path(session_, tor));
        EXPECT_FALSE(open_path(session_, tor, "bravo"sv, PathKind::Folder));
    }

    session_.set_session_type(Session::Type::Embedded);
    EXPECT_TRUE(can_open_path(session_, tor));
    EXPECT_EQ(open_folder_path(session_, tor), path("bravo"sv));
}

TEST_F(AppOpenPathTest, opensNothingWithoutMetadata)
{
    auto tor = make_torrent("bravo"sv, true);
    tor.update(make_row(1, kv(TR_KEY_metadata_percent_complete, 0.5)));

    EXPECT_FALSE(can_open_path(session_, tor));
    EXPECT_FALSE(open_folder_path(session_, tor));
    EXPECT_FALSE(open_torrent_path(session_, tor));
}

TEST_F(AppOpenPathTest, folderTorrentOpensItsTopFolder)
{
    make_folder("bravo"sv);
    auto const tor = make_torrent("bravo"sv, true);

    EXPECT_EQ(open_folder_path(session_, tor), path("bravo"sv));
    EXPECT_EQ(open_torrent_path(session_, tor), path("bravo"sv));
}

TEST_F(AppOpenPathTest, folderTorrentWithoutItsFolderOpensCurrentDir)
{
    auto const tor = make_torrent("bravo"sv, true);

    EXPECT_EQ(open_folder_path(session_, tor), path({}));
    EXPECT_EQ(open_torrent_path(session_, tor), path({}));
}

// a name the filesystem can't hold, e.g. `../a`, names a folder the way the session changed it
TEST_F(AppOpenPathTest, folderTorrentOpensTheFolderTheSessionMade)
{
    auto const folder = tr_torrent_files::sanitize_subpath("../a"sv);
    ASSERT_FALSE(std::empty(folder));
    make_folder(folder);
    auto const tor = make_torrent("../a"sv, true);

    EXPECT_EQ(open_folder_path(session_, tor), path(folder));
}

TEST_F(AppOpenPathTest, singleFileTorrentOpensItsFileOnceDone)
{
    make_file("alpha.iso"sv);

    auto const done = make_torrent("alpha.iso"sv, false);
    EXPECT_EQ(open_folder_path(session_, done), path({}));
    EXPECT_EQ(open_torrent_path(session_, done), path("alpha.iso"sv));

    auto const partial = make_torrent("alpha.iso"sv, false, false);
    EXPECT_EQ(open_torrent_path(session_, partial), path({}));

    auto unwanted_partial = make_torrent("alpha.iso"sv, false);
    unwanted_partial.update(make_row(1, kv(TR_KEY_total_size, 100), kv(TR_KEY_have_valid, 50)));
    EXPECT_EQ(open_torrent_path(session_, unwanted_partial), path({}));
}

// a same-named folder in `current_dir` is some other torrent's
TEST_F(AppOpenPathTest, singleFileTorrentIgnoresAFolderWithItsName)
{
    make_folder("alpha.iso"sv);
    auto const tor = make_torrent("alpha.iso"sv, false);

    EXPECT_EQ(open_folder_path(session_, tor), path({}));
    EXPECT_EQ(open_torrent_path(session_, tor), path({}));
}

// the file tree's rule: a complete file opens itself, anything else opens the
// nearest existing folder, the row's own folder included
TEST_F(AppOpenPathTest, rowOpensItsFileOrTheNearestFolder)
{
    make_folder("bravo/docs"sv);
    make_file("bravo/docs/readme.txt"sv);
    auto const tor = make_torrent("bravo"sv, true);

    EXPECT_EQ(open_path(session_, tor, "bravo/docs/readme.txt"sv, PathKind::CompleteFile), path("bravo/docs/readme.txt"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/docs/readme.txt"sv, PathKind::File), path("bravo/docs"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/docs/notes.txt"sv, PathKind::CompleteFile), path("bravo/docs"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/docs"sv, PathKind::Folder), path("bravo/docs"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/video/clips/a.mkv"sv, PathKind::File), path("bravo"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/video/clips"sv, PathKind::Folder), path("bravo"sv));
    EXPECT_EQ(open_path(session_, tor, {}, PathKind::Folder), path({}));
}

// a file row never opens a folder that has its name
TEST_F(AppOpenPathTest, fileRowStartsAtItsFolder)
{
    make_folder("bravo/docs/readme.txt"sv);
    auto const tor = make_torrent("bravo"sv, true);

    EXPECT_EQ(open_path(session_, tor, "bravo/docs/readme.txt"sv, PathKind::CompleteFile), path("bravo/docs"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/docs/readme.txt"sv, PathKind::File), path("bravo/docs"sv));
}

TEST_F(AppOpenPathTest, opensNothingWithoutCurrentDir)
{
    auto const gone = make_torrent("bravo"sv, true, true, "gone"sv);
    EXPECT_FALSE(open_folder_path(session_, gone));
    EXPECT_FALSE(open_path(session_, gone, "bravo/a.txt"sv, PathKind::CompleteFile));

    auto relative = make_torrent("bravo"sv, true);
    relative.update(make_row(1, kv(TR_KEY_current_dir, "."sv)));
    EXPECT_FALSE(open_folder_path(session_, relative));
    EXPECT_FALSE(open_path(session_, relative, "bravo/a.txt"sv, PathKind::CompleteFile));

    auto with_nul = make_torrent("bravo"sv, true);
    with_nul.update(make_row(1, kv(TR_KEY_current_dir, sandbox_dir() + std::string{ "\0/extra"sv })));
    EXPECT_FALSE(open_folder_path(session_, with_nul));
    EXPECT_FALSE(open_path(session_, with_nul, "bravo/a.txt"sv, PathKind::CompleteFile));
}

TEST_F(AppOpenPathTest, neverLeavesCurrentDir)
{
    make_folder("inner/bravo"sv);
    make_file("secret.txt"sv);

    EXPECT_EQ(open_folder_path(session_, make_torrent("../.."sv, true, true, "inner"sv)), path("inner"sv));

    auto const tor = make_torrent("bravo"sv, true, true, "inner"sv);
    EXPECT_EQ(open_path(session_, tor, "../secret.txt"sv, PathKind::CompleteFile), path("inner"sv));
    EXPECT_EQ(open_path(session_, tor, "bravo/../../secret.txt"sv, PathKind::CompleteFile), path("inner"sv));
    EXPECT_EQ(open_path(session_, tor, R"(..\secret.txt)"sv, PathKind::CompleteFile), path("inner"sv));
    EXPECT_EQ(open_path(session_, tor, "..\0/a"sv, PathKind::Folder), path("inner"sv));
    EXPECT_EQ(open_path(session_, tor, "/bravo"sv, PathKind::Folder), path("inner"sv));
    EXPECT_EQ(open_path(session_, tor, R"(\bravo)"sv, PathKind::Folder), path("inner"sv));
}

TEST_F(AppOpenPathTest, trailingSeparatorInCurrentDirIsNotDoubled)
{
    make_folder("bravo"sv);

    auto tor = make_torrent("bravo"sv, true);
    tor.update(make_row(1, kv(TR_KEY_current_dir, fmt::format("{:s}/", sandbox_dir()))));

    EXPECT_EQ(open_folder_path(session_, tor), path("bravo"sv));

#ifndef _WIN32
    make_folder(R"(dir\/bravo)"sv);
    auto const backslash_dir = make_torrent("bravo"sv, true, true, R"(dir\)"sv);
    EXPECT_EQ(open_folder_path(session_, backslash_dir), path(R"(dir\/bravo)"sv));
#endif
}

TEST_F(AppOpenPathTest, opensUnderCurrentDirNotDownloadDir)
{
    make_folder("complete/bravo"sv);
    make_folder("incomplete/bravo"sv);

    auto tor = make_torrent("bravo"sv, true, false, "incomplete"sv);
    tor.update(make_row(1, kv(TR_KEY_download_dir, path("complete"sv))));

    EXPECT_EQ(open_folder_path(session_, tor), path("incomplete/bravo"sv));
}
