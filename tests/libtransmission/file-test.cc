// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint> // uint64_t
#include <cstdio> // stderr
#include <cstring>
#include <ctime> // time()
#include <ostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/macros.h>
#include <libtransmission/tr-strbuf.h>

#include "test-fixtures.h"

#if !defined(__OpenBSD__)
#define HAVE_UNIFIED_BUFFER_CACHE
#endif

#ifndef _WIN32
#define NATIVE_PATH_SEP "/"
#else
#define NATIVE_PATH_SEP "\\"
#endif

using namespace std::literals;

namespace tr::test
{
namespace
{
class FileTest : public SandboxedTest
{
protected:
    [[nodiscard]] auto createTestDir(std::string const& child_name)
    {
        auto test_dir = tr_pathbuf{ sandboxDir(), '/', child_name };
        tr_sys_dir_create(test_dir, 0, 0777);
        return test_dir;
    }

    static bool createSymlink(char const* dst_path, char const* src_path, [[maybe_unused]] bool dst_is_dir)
    {
#ifndef _WIN32
        return symlink(src_path, dst_path) != -1;
#else
        auto const wide_src_path = tr_win32_utf8_to_native(src_path);
        auto const wide_dst_path = tr_win32_utf8_to_native(dst_path);
        return CreateSymbolicLinkW(
                   wide_dst_path.c_str(),
                   wide_src_path.c_str(),
                   dst_is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) != 0U;
#endif
    }

    static bool createHardlink(char const* dst_path, char const* src_path)
    {
#ifndef _WIN32
        return link(src_path, dst_path) != -1;
#else
        auto const wide_src_path = tr_win32_utf8_to_native(src_path);
        auto const wide_dst_path = tr_win32_utf8_to_native(dst_path);
        return CreateHardLinkW(wide_dst_path.c_str(), wide_src_path.c_str(), nullptr) != 0;
#endif
    }

    // how much disk space the filesystem has given the file
    [[nodiscard]] static uint64_t allocatedBytes(tr_sys_file_t const fd)
    {
#ifndef _WIN32
        struct stat sb = {};
        EXPECT_EQ(0, fstat(fd, &sb));
        return static_cast<uint64_t>(sb.st_blocks) * 512U;
#else
        auto info = FILE_STANDARD_INFO{};
        EXPECT_NE(0, GetFileInformationByHandleEx(fd, FileStandardInfo, &info, sizeof(info)));
        return static_cast<uint64_t>(info.AllocationSize.QuadPart);
#endif
    }

#ifdef __linux__
    // ZFS and NFSv3 can't.
    // Calls fallocate() directly, so a libtransmission built without it still runs, and fails, the checks.
    [[nodiscard]] static bool canReserveBlocks(std::string_view const dir, uint64_t const size)
    {
        auto const path = tr_pathbuf{ dir, "/reservation-probe"sv };
        auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
        EXPECT_NE(TR_BAD_SYS_FILE, fd);
        auto const reserved = fallocate(fd, 0, 0, static_cast<off_t>(size)) == 0 && allocatedBytes(fd) >= size;
        tr_sys_file_close(fd);
        tr_sys_path_remove(path);
        return reserved;
    }
#endif

#ifdef _WIN32
    // FAT and exFAT don't, so growing a file allocates all of it.
    [[nodiscard]] static bool supportsSparseFiles(std::string_view const dir)
    {
        auto const wide_dir = tr_win32_utf8_to_native(dir);
        auto root = std::array<wchar_t, MAX_PATH + 1>{};
        auto flags = DWORD{};
        EXPECT_NE(0, GetVolumePathNameW(wide_dir.c_str(), std::data(root), static_cast<DWORD>(std::size(root))));
        EXPECT_NE(0, GetVolumeInformationW(std::data(root), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0));
        return (flags & FILE_SUPPORTS_SPARSE_FILES) != 0;
    }
#endif

    static void clearPathInfo(tr_sys_path_info* info)
    {
        *info = {};
    }

    [[nodiscard]] static bool pathContainsNoSymlinks(char const* path)
    {
        char const* p = path;

        while (*p != '\0') {
            char const* slash_pos = strchr(p, '/');

#ifdef _WIN32
            char const* backslash_pos = strchr(p, '\\');

            if (slash_pos == nullptr || (backslash_pos != nullptr && backslash_pos < slash_pos)) {
                slash_pos = backslash_pos;
            }
#endif

            if (slash_pos == nullptr) {
                slash_pos = p + strlen(p) - 1;
            }

            auto const path_part = std::string{ path, static_cast<size_t>(slash_pos - path + 1) };
            auto const info = tr_sys_path_get_info(path_part, TR_SYS_PATH_NO_FOLLOW);
            if (!info || (!info->isFile() && !info->isFolder())) {
                return false;
            }

            p = slash_pos + 1;
        }

        return true;
    }

    [[nodiscard]] static bool validatePermissions([[maybe_unused]] char const* path, [[maybe_unused]] unsigned int permissions)
    {
#ifndef _WIN32
        struct stat sb = {};
        return stat(path, &sb) != -1 && (sb.st_mode & 0777) == permissions;
#else
        /* No UNIX permissions on Windows */
        return true;
#endif
    }

    struct XnameTestData {
        std::string_view input;
        std::string_view output;
    };

    static void testPathXname(
        XnameTestData const* data,
        size_t data_size,
        std::string_view (*func)(std::string_view, tr_error*))
    {
        for (size_t i = 0; i < data_size; ++i) {
            auto error = tr_error{};
            auto const& [input, output] = data[i];
            auto const name = func(input, &error);

            if (!std::empty(data[i].output)) {
                EXPECT_NE(""sv, name);
                EXPECT_FALSE(error) << error;
                EXPECT_EQ(output, name) << " in [" << input << ']';
            } else {
                EXPECT_EQ(""sv, name) << " in [" << input << ']';
                EXPECT_TRUE(error);
            }
        }
    }

    // tr_sys_dir_get_files() in unspecified order, as a set, expecting no error
    [[nodiscard]] static std::set<std::string> getFiles(
        std::string_view path,
        bool (*test)(std::string_view) = tr_basename_accept_all)
    {
        auto error = tr_error{};
        auto const files = tr_sys_dir_get_files(path, test, &error);
        EXPECT_FALSE(error) << error;
        return { std::begin(files), std::end(files) };
    }
};
} // namespace

TEST_F(FileTest, getInfo)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };

    // Can't get info of non-existent file/directory
    auto err = tr_error{};
    auto info = tr_sys_path_get_info(path1, 0, &err);
    EXPECT_FALSE(info.has_value());
    EXPECT_TRUE(err);
    err = {};

    auto t = time(nullptr);
    createFileWithContents(path1, "test");

    // Good file info
    info = tr_sys_path_get_info(path1, 0, &err);
    ASSERT_TRUE(info.has_value());
    EXPECT_FALSE(err) << err;
    EXPECT_EQ(TR_SYS_PATH_IS_FILE, info->type);
    EXPECT_EQ(4U, info->size);
    EXPECT_GE(info->last_modified_at, t - 1);
    EXPECT_LE(info->last_modified_at, time(nullptr) + 1);

    tr_sys_path_remove(path1);

    // Good directory info
    t = time(nullptr);
    tr_sys_dir_create(path1, 0, 0777);
    info = tr_sys_path_get_info(path1, 0, &err);
    ASSERT_TRUE(info.has_value());
    EXPECT_FALSE(err) << err;
    EXPECT_EQ(TR_SYS_PATH_IS_DIRECTORY, info->type);
    EXPECT_EQ(0U, info->size);
    EXPECT_GE(info->last_modified_at, t - 1);
    EXPECT_LE(info->last_modified_at, time(nullptr) + 1);
    tr_sys_path_remove(path1);

    if (createSymlink(path1.c_str(), path2.c_str(), false)) {
        // Can't get info of non-existent file/directory
        info = tr_sys_path_get_info(path1, 0, &err);
        EXPECT_FALSE(info.has_value());
        EXPECT_TRUE(err);
        err = {};

        t = time(nullptr);
        createFileWithContents(path2, "test");

        // Good file info
        info = tr_sys_path_get_info(path1, 0, &err);
        ASSERT_TRUE(info.has_value());
        EXPECT_FALSE(err) << err;
        EXPECT_EQ(TR_SYS_PATH_IS_FILE, info->type);
        EXPECT_EQ(4, info->size);
        EXPECT_GE(info->last_modified_at, t - 1);
        EXPECT_LE(info->last_modified_at, time(nullptr) + 1);

        // Symlink
        info = tr_sys_path_get_info(path1, TR_SYS_PATH_NO_FOLLOW, &err);
        ASSERT_TRUE(info.has_value());
        EXPECT_FALSE(err) << err;
        EXPECT_EQ(TR_SYS_PATH_IS_OTHER, info->type);
        EXPECT_EQ(0U, info->size);

        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);

        // Good directory info
        t = time(nullptr);
        tr_sys_dir_create(path2, 0, 0777);
        EXPECT_TRUE(createSymlink(path1.c_str(), path2.c_str(), true)); /* Win32: directory and file symlinks differ :( */
        info = tr_sys_path_get_info(path1, 0, &err);
        ASSERT_TRUE(info.has_value());
        EXPECT_FALSE(err) << err;
        EXPECT_EQ(TR_SYS_PATH_IS_DIRECTORY, info->type);
        EXPECT_EQ(0U, info->size);
        EXPECT_GE(info->last_modified_at, t - 1);
        EXPECT_LE(info->last_modified_at, time(nullptr) + 1);

        // Symlink
        info = tr_sys_path_get_info(path1, TR_SYS_PATH_NO_FOLLOW, &err);
        ASSERT_TRUE(info.has_value());
        EXPECT_FALSE(err) << err;
        EXPECT_EQ(TR_SYS_PATH_IS_OTHER, info->type);
        EXPECT_EQ(0U, info->size);

        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run symlink tests\n", __FUNCTION__);
    }
}

TEST_F(FileTest, readFile)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path = tr_pathbuf{ test_dir, "/a.txt"sv };
    auto constexpr Contents = "hello, world!"sv;
    createFileWithContents(path, Contents);

    auto n_read = uint64_t{};
    auto buf = std::array<char, 64>{};
    auto fd = tr_sys_file_open(path, TR_SYS_FILE_READ, 0);
    EXPECT_NE(TR_BAD_SYS_FILE, fd);

    // successful read
    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_file_read(fd, std::data(buf), std::size(buf), &n_read, &error));
    EXPECT_EQ(Contents, std::string_view(std::data(buf), n_read));
    EXPECT_EQ(std::size(Contents), n_read);
    EXPECT_FALSE(error) << error;

    // successful read_at
    auto const offset = 1U;
    EXPECT_TRUE(tr_sys_file_read_at(fd, std::data(buf), std::size(buf), offset, &n_read, &error));
    auto constexpr Expected = Contents.substr(offset);
    EXPECT_EQ(Expected, std::string_view(std::data(buf), n_read));
    EXPECT_EQ(std::size(Expected), n_read);
    EXPECT_FALSE(error) << error;

    tr_sys_file_close(fd);
}

TEST_F(FileTest, pathExists)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };

    // Empty path does not exist
    EXPECT_FALSE(tr_sys_path_exists(""sv));

    // Non-existent file and missing parent do not exist
    EXPECT_FALSE(tr_sys_path_exists(path1));
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ test_dir, "/missing/child"sv }));

    // Create file and see that it exists
    createFileWithContents(path1, "test");
    EXPECT_TRUE(tr_sys_path_exists(path1));

    // Regular file used as a directory prefix does not exist
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ path1, "/child"sv }));

    tr_sys_path_remove(path1);

    // UTF-8 path
    auto const utf8_path = tr_pathbuf{ test_dir, "/caf\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"sv };
    EXPECT_FALSE(tr_sys_path_exists(utf8_path));
    createFileWithContents(utf8_path, "test");
    EXPECT_TRUE(tr_sys_path_exists(utf8_path));
    tr_sys_path_remove(utf8_path);

    // Create directory and see that it exists
    tr_sys_dir_create(path1, 0, 0777);
    EXPECT_TRUE(tr_sys_path_exists(path1));

    tr_sys_path_remove(path1);

#ifdef _WIN32
    // A bare drive is the drive's root
    if (std::size(test_dir) >= 2U && test_dir[1] == ':') {
        EXPECT_TRUE(tr_sys_path_exists(test_dir.sv().substr(0, 2)));

        // An already-native path keeps its prefix
        EXPECT_TRUE(tr_sys_path_exists(tr_pathbuf{ R"(\\?\)"sv, test_dir }));
        EXPECT_TRUE(tr_sys_path_exists(tr_pathbuf{ R"(\\.\)"sv, test_dir }));
    }
#endif

    if (createSymlink(path1.c_str(), path2.c_str(), false)) {
        // Non-existent file does not exist (via symlink)
        EXPECT_FALSE(tr_sys_path_exists(path1));

        // Create file and see that it exists (via symlink)
        createFileWithContents(path2, "test");
        EXPECT_TRUE(tr_sys_path_exists(path1));

        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);

        // Symlink loop does not exist
        EXPECT_TRUE(createSymlink(path1.c_str(), path2.c_str(), false));
        EXPECT_TRUE(createSymlink(path2.c_str(), path1.c_str(), false));
        EXPECT_FALSE(tr_sys_path_exists(path1));
        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);

        /* Create directory and see that it exists (via symlink) */
        tr_sys_dir_create(path2, 0, 0777);
        EXPECT_TRUE(createSymlink(path1.c_str(), path2.c_str(), true)); /* Win32: directory and file symlinks differ :( */
        EXPECT_TRUE(tr_sys_path_exists(path1));

        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run symlink tests\n", __FUNCTION__);
    }
}

TEST_F(FileTest, pathIsRelative)
{
    EXPECT_TRUE(tr_sys_path_is_relative(""));
    EXPECT_TRUE(tr_sys_path_is_relative("."));
    EXPECT_TRUE(tr_sys_path_is_relative(".."));
    EXPECT_TRUE(tr_sys_path_is_relative("x"));
    EXPECT_TRUE(tr_sys_path_is_relative("\\"));
    EXPECT_TRUE(tr_sys_path_is_relative(":"));

#ifdef _WIN32
    EXPECT_TRUE(tr_sys_path_is_relative("/"));
    EXPECT_TRUE(tr_sys_path_is_relative("\\x"));
    EXPECT_TRUE(tr_sys_path_is_relative("/x"));
    EXPECT_TRUE(tr_sys_path_is_relative("\\x\\y"));
    EXPECT_TRUE(tr_sys_path_is_relative("/x/y"));
    EXPECT_TRUE(tr_sys_path_is_relative("C:x"));
    EXPECT_TRUE(tr_sys_path_is_relative("C:x\\y"));
    EXPECT_TRUE(tr_sys_path_is_relative("C:x/y"));

    EXPECT_FALSE(tr_sys_path_is_relative("\\\\"));
    EXPECT_FALSE(tr_sys_path_is_relative("//"));
    EXPECT_FALSE(tr_sys_path_is_relative("\\\\x"));
    EXPECT_FALSE(tr_sys_path_is_relative("//x"));
    EXPECT_FALSE(tr_sys_path_is_relative("\\\\x\\y"));
    EXPECT_FALSE(tr_sys_path_is_relative("//x/y"));
    EXPECT_FALSE(tr_sys_path_is_relative("\\\\.\\x"));
    EXPECT_FALSE(tr_sys_path_is_relative("//./x"));

    EXPECT_FALSE(tr_sys_path_is_relative("a:"));
    EXPECT_FALSE(tr_sys_path_is_relative("a:\\"));
    EXPECT_FALSE(tr_sys_path_is_relative("a:/"));
    EXPECT_FALSE(tr_sys_path_is_relative("Z:"));
    EXPECT_FALSE(tr_sys_path_is_relative("Z:\\"));
    EXPECT_FALSE(tr_sys_path_is_relative("Z:/"));
#else /* _WIN32 */
    EXPECT_FALSE(tr_sys_path_is_relative("/"));
    EXPECT_FALSE(tr_sys_path_is_relative("/x"));
    EXPECT_FALSE(tr_sys_path_is_relative("/x/y"));
    EXPECT_FALSE(tr_sys_path_is_relative("//x"));
#endif /* _WIN32 */
}

TEST_F(FileTest, pathIsSame)
{
    // NOLINTBEGIN(readability-suspicious-call-argument)

    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };
    auto path3 = tr_pathbuf{ path2, "/c"sv };

    /* Two non-existent files are not the same */
    auto error = tr_error{};
    EXPECT_FALSE(tr_sys_path_is_same(path1, path1, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
    EXPECT_FALSE(error) << error;

    /* Two same files are the same */
    createFileWithContents(path1, "test");
    EXPECT_TRUE(tr_sys_path_is_same(path1, path1, &error));
    EXPECT_FALSE(error) << error;

    /* Existent and non-existent files are not the same */
    EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_is_same(path2, path1, &error));
    EXPECT_FALSE(error) << error;

    /* Two separate files (even with same content) are not the same */
    createFileWithContents(path2, "test");
    EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_path_remove(path1);

    /* Two same directories are the same */
    tr_sys_dir_create(path1, 0, 0777);
    EXPECT_TRUE(tr_sys_path_is_same(path1, path1, &error));
    EXPECT_FALSE(error) << error;

    /* File and directory are not the same */
    EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_is_same(path2, path1, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_path_remove(path2);

    /* Two separate directories are not the same */
    tr_sys_dir_create(path2, 0, 0777);
    EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_path_remove(path1);
    tr_sys_path_remove(path2);

    if (createSymlink(path1.c_str(), ".", true)) {
        /* Directory and symlink pointing to it are the same */
        EXPECT_TRUE(tr_sys_path_is_same(path1, test_dir.data(), &error));
        EXPECT_FALSE(error) << error;
        EXPECT_TRUE(tr_sys_path_is_same(test_dir.data(), path1, &error));
        EXPECT_FALSE(error) << error;

        /* Non-existent file and symlink are not the same */
        EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path2, path1, &error));
        EXPECT_FALSE(error) << error;

        /* Symlinks pointing to different directories are not the same */
        createSymlink(path2.c_str(), "..", true);
        EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path2, path1, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path2);

        /* Symlinks pointing to same directory are the same */
        createSymlink(path2.c_str(), ".", true);
        EXPECT_TRUE(tr_sys_path_is_same(path1, path2, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path2);

        /* Directory and symlink pointing to another directory are not the same */
        tr_sys_dir_create(path2, 0, 0777);
        EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path2, path1, &error));
        EXPECT_FALSE(error) << error;

        /* Symlinks pointing to same directory are the same */
        createSymlink(path3.c_str(), "..", true);
        EXPECT_TRUE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path1);

        /* File and symlink pointing to directory are not the same */
        createFileWithContents(path1, "test");
        EXPECT_FALSE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path3, path1, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path3);

        /* File and symlink pointing to same file are the same */
        createSymlink(path3.c_str(), path1.c_str(), false);
        EXPECT_TRUE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_TRUE(tr_sys_path_is_same(path3, path1, &error));
        EXPECT_FALSE(error) << error;

        /* Symlinks pointing to non-existent files are not the same */
        tr_sys_path_remove(path1);
        createSymlink(path1.c_str(), "missing", false);
        tr_sys_path_remove(path3);
        createSymlink(path3.c_str(), "missing", false);
        EXPECT_FALSE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path3, path1, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path3);

        /* Symlinks pointing to same non-existent file are not the same */
        createSymlink(path3.c_str(), ".." NATIVE_PATH_SEP "missing", false);
        EXPECT_FALSE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path3, path1, &error));
        EXPECT_FALSE(error) << error;

        /* Non-existent file and symlink pointing to non-existent file are not the same */
        tr_sys_path_remove(path3);
        EXPECT_FALSE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path3, path1, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run symlink tests\n", __FUNCTION__);
    }

    path3.assign(test_dir, "/c"sv);

    createFileWithContents(path1, "test");

    if (createHardlink(path2.c_str(), path1.c_str())) {
        /* File and hardlink to it are the same */
        EXPECT_TRUE(tr_sys_path_is_same(path1, path2, &error));
        EXPECT_FALSE(error) << error;

        /* Two hardlinks to the same file are the same */
        createHardlink(path3.c_str(), path2.c_str());
        EXPECT_TRUE(tr_sys_path_is_same(path2, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_TRUE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path2);

        EXPECT_TRUE(tr_sys_path_is_same(path1, path3, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path3);

        /* File and hardlink to another file are not the same */
        createFileWithContents(path3, "test");
        createHardlink(path2.c_str(), path3.c_str());
        EXPECT_FALSE(tr_sys_path_is_same(path1, path2, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_is_same(path2, path1, &error));
        EXPECT_FALSE(error) << error;

        tr_sys_path_remove(path3);
        tr_sys_path_remove(path2);
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run symlink tests\n", __FUNCTION__);
    }

    if (createSymlink(path2.c_str(), path1.c_str(), false) && createHardlink(path3.c_str(), path1.c_str())) {
        EXPECT_TRUE(tr_sys_path_is_same(path2, path3, &error));
        EXPECT_FALSE(error) << error;
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run combined symlink and hardlink tests\n", __FUNCTION__);
    }

    tr_sys_path_remove(path3);
    tr_sys_path_remove(path2);
    tr_sys_path_remove(path1);

    // NOLINTEND(readability-suspicious-call-argument)
}

TEST_F(FileTest, pathResolve)
{
    auto const test_dir = createTestDir(currentTestName());

    auto error = tr_error{};
    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };

    createFileWithContents(path1, "test");

    if (createSymlink(path2.c_str(), path1.c_str(), false)) {
        auto resolved = tr_sys_path_resolve(path2, &error);
        EXPECT_FALSE(error) << error;
        EXPECT_TRUE(pathContainsNoSymlinks(resolved.c_str()));

        tr_sys_path_remove(path2);
        tr_sys_path_remove(path1);

        tr_sys_dir_create(path1, 0, 0755);
        EXPECT_TRUE(createSymlink(path2.c_str(), path1.c_str(), true)); /* Win32: directory and file symlinks differ :( */
        resolved = tr_sys_path_resolve(path2, &error);
        EXPECT_FALSE(error) << error;
        EXPECT_TRUE(pathContainsNoSymlinks(resolved.c_str()));
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run symlink tests\n", __FUNCTION__);
    }

    tr_sys_path_remove(path2);
    tr_sys_path_remove(path1);

#ifdef _WIN32
    auto resolved = tr_sys_path_resolve(R"(\\127.0.0.1\NonExistent)"sv, &error);
    EXPECT_EQ(""sv, resolved);
    EXPECT_TRUE(error);
    error = {};

    resolved = tr_sys_path_resolve(R"(\\127.0.0.1\ADMIN$\NonExistent)"sv, &error);
    EXPECT_EQ(""sv, resolved);
    EXPECT_TRUE(error);
    error = {};

    for (
        auto const& input : {
            R"(\\127.0.0.1\ADMIN$\System32)"sv,
            R"(\\127.0.0.1\ADMIN$\\System32)"sv,
            R"(\\127.0.0.1\\ADMIN$\System32)"sv,
            R"(\\127.0.0.1\\ADMIN$\\System32)"sv,
            R"(\\127.0.0.1\ADMIN$/System32)"sv,
        }) {
        resolved = tr_sys_path_resolve(input, &error);
        EXPECT_EQ(R"(\\127.0.0.1\ADMIN$\System32)"sv, resolved);
        EXPECT_FALSE(error) << error;
    }
#endif
}

TEST_F(FileTest, pathBasename)
{
    static constexpr auto CommonXnameTests = std::to_array<XnameTestData>({
        { .input = "/", .output = "/" },
        { .input = "", .output = "." },
#ifdef _WIN32
        { .input = "\\", .output = "/" },
        /* Invalid paths */
        { .input = R"(\\\)", .output = "" },
        { .input = "123:", .output = "" },
        /* Reserved characters */
        { .input = "<", .output = "" },
        { .input = ">", .output = "" },
        { .input = ":", .output = "" },
        { .input = "\"", .output = "" },
        { .input = "|", .output = "" },
        { .input = "?", .output = "" },
        { .input = "*", .output = "" },
        { .input = "a\\<", .output = "" },
        { .input = "a\\>", .output = "" },
        { .input = "a\\:", .output = "" },
        { .input = "a\\\"", .output = "" },
        { .input = "a\\|", .output = "" },
        { .input = "a\\?", .output = "" },
        { .input = "a\\*", .output = "" },
        { .input = R"(c:\a\b<c\d)", .output = "" },
        { .input = R"(c:\a\b>c\d)", .output = "" },
        { .input = R"(c:\a\b:c\d)", .output = "" },
        { .input = R"(c:\a\b"c\d)", .output = "" },
        { .input = R"(c:\a\b|c\d)", .output = "" },
        { .input = R"(c:\a\b?c\d)", .output = "" },
        { .input = R"(c:\a\b*c\d)", .output = "" },
        { .input = R"(\\)", .output = "" },
        { .input = R"(\\a)"sv.substr(0, 2), .output = "" },
        { .input = "//", .output = "" },
        { .input = R"(\\?\UNC\)", .output = "" },
        { .input = R"(\\?\unc\)", .output = "" },
        { .input = R"(\\?\uNc\)", .output = "" },
        { .input = R"(\\?\UNC\a\b\c)", .output = "c" },
#else
        { .input = "////", .output = "/" },
#endif
    });

    testPathXname(CommonXnameTests.data(), CommonXnameTests.size(), tr_sys_path_basename);

    static constexpr auto BasenameTests = std::to_array<XnameTestData>({
        { .input = "a", .output = "a" },
        { .input = "aa", .output = "aa" },
        { .input = "/aa", .output = "aa" },
        { .input = "/a/b/c", .output = "c" },
        { .input = "/a/b/c/", .output = "c" },
#ifdef _WIN32
        { .input = R"(c:\a\b\c)", .output = "c" },
        { .input = "c:", .output = "/" },
        { .input = "c:/", .output = "/" },
        { .input = "c:\\", .output = "/" },
        { .input = "c:a/b", .output = "b" },
        { .input = "c:a", .output = "a" },
        { .input = R"(\\a\b\c)", .output = "c" },
        { .input = "//a/b", .output = "b" },
        { .input = "//1.2.3.4/b", .output = "b" },
        { .input = "\\\\a", .output = "a" },
        { .input = "\\\\1.2.3.4", .output = "1.2.3.4" },
        { .input = "\\", .output = "/" },
        { .input = "\\a", .output = "a" },
#endif
    });

    testPathXname(BasenameTests.data(), BasenameTests.size(), tr_sys_path_basename);
}

TEST_F(FileTest, pathDirname)
{
#ifdef _WIN32
    static auto constexpr DirnameTests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { R"(C:\a/b\c)"sv, R"(C:\a/b)"sv },
        { R"(C:\a/b\c\)"sv, R"(C:\a/b)"sv },
        { R"(C:\a/b)"sv, R"(C:\a)"sv },
        { "C:/a"sv, "C:/"sv },
        { "C:"sv, "C:"sv },
        { "C:/"sv, "C:/"sv },
        { "c:a/b"sv, "c:a"sv },
        { "c:a"sv, "c:"sv },
        { R"(\\a)"sv, R"(\)"sv },
        { R"(\\1.2.3.4)"sv, R"(\)"sv },
        { R"(\\)"sv, R"(\)"sv },
        { R"(a/b\c)"sv, "a/b"sv },
        // taken from Node.js unit tests
        // https://github.com/nodejs/node/blob/e46c680bf2b211bbd52cf959ca17ee98c7f657f5/test/parallel/test-path-dirname.js
        { R"(c:\)"sv, R"(c:\)"sv },
        { R"(c:\foo)"sv, R"(c:\)"sv },
        { R"(c:\foo\)"sv, R"(c:\)"sv },
        { R"(c:\foo\bar)"sv, R"(c:\foo)"sv },
        { R"(c:\foo\bar\)"sv, R"(c:\foo)"sv },
        { R"(c:\foo\bar\baz)"sv, R"(c:\foo\bar)"sv },
        { R"(c:\foo bar\baz)"sv, R"(c:\foo bar)"sv },
        { R"(\)"sv, R"(\)"sv },
        { R"(\foo)"sv, R"(\)"sv },
        { R"(\foo\)"sv, R"(\)"sv },
        { R"(\foo\bar)"sv, R"(\foo)"sv },
        { R"(\foo\bar\)"sv, R"(\foo)"sv },
        { R"(\foo\bar\baz)"sv, R"(\foo\bar)"sv },
        { R"(\foo bar\baz)"sv, R"(\foo bar)"sv },
        { "c:"sv, "c:"sv },
        { "c:foo"sv, "c:"sv },
        { R"(c:foo\)"sv, "c:"sv },
        { R"(c:foo\bar)"sv, "c:foo"sv },
        { R"(c:foo\bar\)"sv, "c:foo"sv },
        { R"(c:foo\bar\baz)"sv, R"(c:foo\bar)"sv },
        { R"(c:foo bar\baz)"sv, "c:foo bar"sv },
        { "file:stream"sv, "."sv },
        { R"(dir\file:stream)"sv, "dir"sv },
        { R"(\\unc\share)"sv, R"(\\unc\share)"sv },
        { R"(\\unc\share\foo)"sv, R"(\\unc\share\)"sv },
        { R"(\\unc\share\foo\)"sv, R"(\\unc\share\)"sv },
        { R"(\\unc\share\foo\bar)"sv, R"(\\unc\share\foo)"sv },
        { R"(\\unc\share\foo\bar\)"sv, R"(\\unc\share\foo)"sv },
        { R"(\\unc\share\foo\bar\baz)"sv, R"(\\unc\share\foo\bar)"sv },
        { "/a/b/"sv, "/a"sv },
        { "/a/b"sv, "/a"sv },
        { "/a"sv, "/"sv },
        { ""sv, "."sv },
        { "/"sv, "/"sv },
        { "////"sv, "/"sv },
        { "foo"sv, "."sv },
    });
#else
    static auto constexpr DirnameTests = std::to_array<std::pair<std::string_view, std::string_view>>({
        // taken from Node.js unit tests
        // https://github.com/nodejs/node/blob/e46c680bf2b211bbd52cf959ca17ee98c7f657f5/test/parallel/test-path-dirname.js
        { "/a/b/"sv, "/a"sv },
        { "/a/b"sv, "/a"sv },
        { "/a"sv, "/"sv },
        { ""sv, "."sv },
        { "/"sv, "/"sv },
        { "////"sv, "/"sv },
        { "//a"sv, "//"sv },
        { "foo"sv, "."sv },
        // taken from dirname(3) manpage
        { "usr"sv, "."sv },
        { "/usr/lib", "/usr"sv },
        { "/usr/"sv, "/"sv },
        { "/usr/"sv, "/"sv },
        { "/"sv, "/"sv },
        { "."sv, "."sv },
        { ".."sv, "."sv },
    });
#endif

    for (auto const& [input, expected] : DirnameTests) {
        EXPECT_EQ(expected, tr_sys_path_dirname(input))
            << "input[" << input << "] expected [" << expected << "] actual [" << tr_sys_path_dirname(input) << "]\n";
    }

    /* TODO: is_same(dirname(x) + '/' + basename(x), x) */
}

TEST_F(FileTest, pathRename)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };
    auto path3 = tr_pathbuf{ path2, "/c"sv };

    createFileWithContents(path1, "test");

    /* Preconditions */
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_FALSE(tr_sys_path_exists(path2));

    /* Forward rename works */
    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_path_rename(path1, path2, &error));
    EXPECT_FALSE(tr_sys_path_exists(path1));
    EXPECT_TRUE(tr_sys_path_exists(path2));
    EXPECT_FALSE(error) << error;

    /* Backward rename works */
    EXPECT_TRUE(tr_sys_path_rename(path2, path1, &error));
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_FALSE(tr_sys_path_exists(path2));
    EXPECT_FALSE(error) << error;

    /* Another backward rename [of non-existent file] does not work */
    EXPECT_FALSE(tr_sys_path_rename(path2, path1, &error));
    EXPECT_TRUE(error);
    error = {};

    /* Rename to file which couldn't be created does not work */
    EXPECT_FALSE(tr_sys_path_rename(path1, path3, &error));
    EXPECT_TRUE(error);
    error = {};

    /* Rename of non-existent file does not work */
    EXPECT_FALSE(tr_sys_path_rename(path3, path2, &error));
    EXPECT_TRUE(error);
    error = {};

    createFileWithContents(path2, "test");

    /* Renaming file does overwrite existing file */
    EXPECT_TRUE(tr_sys_path_rename(path2, path1, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_dir_create(path2, 0, 0777);

    /* Renaming file does not overwrite existing directory, and vice versa */
    EXPECT_FALSE(tr_sys_path_rename(path1, path2, &error));
    EXPECT_TRUE(error);
    error = {};
    EXPECT_FALSE(tr_sys_path_rename(path2, path1, &error));
    EXPECT_TRUE(error);
    error = {};

    tr_sys_path_remove(path2);

    path3.assign(test_dir, "/c"sv);

    if (createSymlink(path2.c_str(), path1.c_str(), false)) {
        /* Preconditions */
        EXPECT_TRUE(tr_sys_path_exists(path2));
        EXPECT_FALSE(tr_sys_path_exists(path3));
        EXPECT_TRUE(tr_sys_path_is_same(path1, path2));

        /* Rename of symlink works, files stay the same */
        EXPECT_TRUE(tr_sys_path_rename(path2, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_exists(path2));
        EXPECT_TRUE(tr_sys_path_exists(path3));
        EXPECT_TRUE(tr_sys_path_is_same(path1, path3));

        tr_sys_path_remove(path3);
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run symlink tests\n", __FUNCTION__);
    }

    if (createHardlink(path2.c_str(), path1.c_str())) {
        /* Preconditions */
        EXPECT_TRUE(tr_sys_path_exists(path2));
        EXPECT_FALSE(tr_sys_path_exists(path3));
        EXPECT_TRUE(tr_sys_path_is_same(path1, path2));

        /* Rename of hardlink works, files stay the same */
        EXPECT_TRUE(tr_sys_path_rename(path2, path3, &error));
        EXPECT_FALSE(error) << error;
        EXPECT_FALSE(tr_sys_path_exists(path2));
        EXPECT_TRUE(tr_sys_path_exists(path3));
        EXPECT_TRUE(tr_sys_path_is_same(path1, path3));

        tr_sys_path_remove(path3);
    } else {
        fmt::print(stderr, "WARNING: [{:s}] unable to run hardlink tests\n", __FUNCTION__);
    }

    tr_sys_path_remove(path1);
}

TEST_F(FileTest, pathRenameReplacesAReadOnlyFile)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const source = tr_pathbuf{ test_dir, "/source"sv };
    auto const target = tr_pathbuf{ test_dir, "/target"sv };
    createFileWithContents(source, "new");
    createFileWithContents(target, "old");
    makeReadOnly(target);

    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_path_rename(source, target, &error));
    EXPECT_FALSE(error) << error;
    expectContents(target, "new"sv);
    EXPECT_FALSE(tr_sys_path_exists(source));
}

TEST_F(FileTest, pathIsSameFilesystem)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const file = tr_pathbuf{ test_dir, "/a"sv };
    auto const missing = tr_pathbuf{ test_dir, "/missing"sv };
    createFileWithContents(file, "test");

    EXPECT_TRUE(tr_sys_path_is_same_filesystem(test_dir, test_dir));
    EXPECT_TRUE(tr_sys_path_is_same_filesystem(test_dir, file));
    EXPECT_FALSE(tr_sys_path_is_same_filesystem(test_dir, missing));
    EXPECT_FALSE(tr_sys_path_is_same_filesystem(missing, test_dir));
}

TEST_F(FileTest, pathRemoveRemovesAReadOnlyFile)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    createFileWithContents(path, "test");
    makeReadOnly(path);

    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_path_remove(path, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_exists(path));
}

TEST_F(FileTest, pathRemove)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };
    auto const path3 = tr_pathbuf{ path2, "/c"sv };

    /* Can't remove non-existent file/directory */
    EXPECT_FALSE(tr_sys_path_exists(path1));
    auto error = tr_error{};
    EXPECT_FALSE(tr_sys_path_remove(path1, &error));
    EXPECT_TRUE(error);
    EXPECT_FALSE(tr_sys_path_exists(path1));
    error = {};

    /* Removing file works */
    createFileWithContents(path1, "test");
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_TRUE(tr_sys_path_remove(path1, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_exists(path1));

    /* Removing empty directory works */
    tr_sys_dir_create(path1, 0, 0777);
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_TRUE(tr_sys_path_remove(path1, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_FALSE(tr_sys_path_exists(path1));

    /* Removing non-empty directory fails */
    tr_sys_dir_create(path2, 0, 0777);
    createFileWithContents(path3, "test");
    EXPECT_TRUE(tr_sys_path_exists(path2));
    EXPECT_TRUE(tr_sys_path_exists(path3));
    EXPECT_FALSE(tr_sys_path_remove(path2, &error));
    EXPECT_TRUE(error);
    EXPECT_TRUE(tr_sys_path_exists(path2));
    EXPECT_TRUE(tr_sys_path_exists(path3));
    error = {};

    tr_sys_path_remove(path3);
    tr_sys_path_remove(path2);
}

TEST_F(FileTest, pathNativeSeparators)
{
    EXPECT_EQ(nullptr, tr_sys_path_native_separators(nullptr));

    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { "", "" },
        { "a", TR_IF_WIN32("a", "a") },
        { "/", TR_IF_WIN32("\\", "/") },
        { "/a/b/c", TR_IF_WIN32("\\a\\b\\c", "/a/b/c") },
        { "C:\\a/b\\c", TR_IF_WIN32("C:\\a\\b\\c", "C:\\a/b\\c") },
    });

    for (auto const& [input, expected] : Tests) {
        auto buf = tr_pathbuf{ input };
        EXPECT_EQ(expected, tr_sys_path_native_separators(std::data(buf)));
    }
}

TEST_F(FileTest, fileCopy)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a.txt" };
    auto const path2 = tr_pathbuf{ test_dir, "/b.txt" };
    auto constexpr Contents = "hello, world!"sv;

    // no source file
    auto error = tr_error{};
    EXPECT_FALSE(tr_sys_path_copy(path1, path2, &error));
    EXPECT_TRUE(error);
    error = {};

    createFileWithContents(path1, Contents);

    // source file exists but is inaccessible
    (void)chmod(path1.c_str(), 0);
    EXPECT_FALSE(tr_sys_path_copy(path1, test_dir, &error));
    EXPECT_TRUE(error);
    error = {};
    (void)chmod(path1.c_str(), 0600);

    // source file exists but target is invalid
    EXPECT_FALSE(tr_sys_path_copy(path1, test_dir, &error));
    EXPECT_TRUE(error);
    error = {};

    // source and target are valid
    createFileWithContents(path1, Contents);
    EXPECT_TRUE(tr_sys_path_copy(path1, path2, &error));
    EXPECT_FALSE(error) << error;
}

TEST_F(FileTest, fileOpen)
{
    auto const test_dir = createTestDir(currentTestName());

    // can't open non-existent file
    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    EXPECT_FALSE(tr_sys_path_exists(path1));
    auto error = tr_error{};
    EXPECT_EQ(TR_BAD_SYS_FILE, tr_sys_file_open(path1, TR_SYS_FILE_READ, 0600, &error));
    EXPECT_TRUE(error);
    EXPECT_FALSE(tr_sys_path_exists(path1));
    error = {};
    EXPECT_EQ(TR_BAD_SYS_FILE, tr_sys_file_open(path1, TR_SYS_FILE_WRITE, 0600, &error));
    EXPECT_TRUE(error);
    EXPECT_FALSE(tr_sys_path_exists(path1));
    error = {};

    // can't open directory
    tr_sys_dir_create(path1, 0, 0777);
#ifdef _WIN32
    // this works on *NIX
    EXPECT_EQ(TR_BAD_SYS_FILE, tr_sys_file_open(path1, TR_SYS_FILE_READ, 0600, &error));
    EXPECT_TRUE(error);
    error = {};
#endif
    EXPECT_EQ(TR_BAD_SYS_FILE, tr_sys_file_open(path1, TR_SYS_FILE_WRITE, 0600, &error));
    EXPECT_TRUE(error);
    error = {};

    tr_sys_path_remove(path1);

    // can create non-existent file
    auto fd = tr_sys_file_open(path1, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0640, &error);
    EXPECT_NE(TR_BAD_SYS_FILE, fd);
    EXPECT_FALSE(error) << error;
    tr_sys_file_close(fd);
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_TRUE(validatePermissions(path1.c_str(), 0640));

    // can open existing file
    EXPECT_TRUE(tr_sys_path_exists(path1));
    fd = tr_sys_file_open(path1, TR_SYS_FILE_READ, 0600, &error);
    EXPECT_NE(TR_BAD_SYS_FILE, fd);
    EXPECT_FALSE(error) << error;
    tr_sys_file_close(fd);
    fd = tr_sys_file_open(path1, TR_SYS_FILE_WRITE, 0600, &error);
    EXPECT_NE(TR_BAD_SYS_FILE, fd);
    EXPECT_FALSE(error) << error;
    tr_sys_file_close(fd);

    tr_sys_path_remove(path1);
    createFileWithContents(path1, "test");

    /* File gets truncated */
    auto info = tr_sys_path_get_info(path1, TR_SYS_PATH_NO_FOLLOW);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(4U, info->size);
    fd = tr_sys_file_open(path1, TR_SYS_FILE_WRITE | TR_SYS_FILE_TRUNCATE, 0600, &error);
    EXPECT_NE(TR_BAD_SYS_FILE, fd);
    EXPECT_FALSE(error) << error;
    info = tr_sys_path_get_info(path1);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(0U, info->size);
    tr_sys_file_close(fd);
    info = tr_sys_path_get_info(path1, TR_SYS_PATH_NO_FOLLOW);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(0U, info->size);

    /* TODO: symlink and hardlink tests */

    tr_sys_path_remove(path1);
}

TEST_F(FileTest, fileWriteAtV)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    // Buffers of different sizes, written after a gap, and a call may
    // stop short, so loop as a caller does.
    auto const data = std::array<std::string_view, 3U>{ "hello"sv, ", "sv, "world"sv };
    auto bufs = std::vector<std::span<uint8_t const>>{};
    for (auto const sv : data) {
        bufs.emplace_back(reinterpret_cast<uint8_t const*>(std::data(sv)), std::size(sv));
    }

    auto remaining = std::span<std::span<uint8_t const> const>{ bufs };
    auto offset = uint64_t{ 3U };
    auto error = tr_error{};
    while (!std::empty(remaining)) {
        auto n_written = uint64_t{};
        ASSERT_TRUE(tr_sys_file_write_at_v(fd, remaining, offset, &n_written, &error)) << error;
        ASSERT_GT(n_written, 0U);
        offset += n_written;
        // This test's buffers are small enough that no call splits one.
        while (n_written > 0U) {
            ASSERT_GE(n_written, std::size(remaining.front()));
            n_written -= std::size(remaining.front());
            remaining = remaining.subspan(1U);
        }
    }

    EXPECT_TRUE(tr_sys_file_close(fd));

    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(path, contents));
    EXPECT_EQ("\0\0\0hello, world"sv, std::string_view(std::data(contents), std::size(contents)));

    EXPECT_TRUE(tr_sys_path_remove(path));
}

TEST_F(FileTest, fileWriteAtVByCopyCopiesUpTo1MiB)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    // 80 blocks of 16 KiB, each filled with its own index.
    static auto constexpr BlockSize = size_t{ 16384U };
    static auto constexpr NBlocks = size_t{ 80U };
    auto data = std::vector<uint8_t>(BlockSize * NBlocks);
    auto bufs = std::vector<std::span<uint8_t const>>{};
    for (auto block = size_t{}; block < NBlocks; ++block) {
        auto const buf = std::span{ data }.subspan(block * BlockSize, BlockSize);
        std::ranges::fill(buf, static_cast<uint8_t>(block));
        bufs.emplace_back(buf);
    }

    // The first call copies the first 64 blocks, 1 MiB, and writes them at once.
    auto error = tr_error{};
    auto n_written = uint64_t{};
    ASSERT_TRUE(tr_sys_file_write_at_v_by_copy(fd, bufs, 0U, &n_written, &error)) << error;
    EXPECT_EQ(1024U * 1024U, n_written);

    auto const rest = std::span{ bufs }.subspan(n_written / BlockSize);
    ASSERT_TRUE(tr_sys_file_write_at_v_by_copy(fd, rest, n_written, &n_written, &error)) << error;
    EXPECT_EQ(BlockSize * std::size(rest), n_written);
    EXPECT_TRUE(tr_sys_file_close(fd));

    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(path, contents));
    EXPECT_TRUE(std::ranges::equal(data, contents, {}, {}, [](char const ch) { return static_cast<uint8_t>(ch); }));

    EXPECT_TRUE(tr_sys_path_remove(path));
}

TEST_F(FileTest, fileWriteAtVByCopySkipsEmptyBufferBeforeLargeBuffer)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    auto const data = std::vector<uint8_t>((1024U * 1024U) + 1U, 42U);
    auto const bufs = std::array{ std::span<uint8_t const>{}, std::span<uint8_t const>{ data } };
    auto error = tr_error{};
    auto n_written = uint64_t{};
    EXPECT_TRUE(tr_sys_file_write_at_v_by_copy(fd, bufs, 0U, &n_written, &error)) << error;
    EXPECT_EQ(std::size(data), n_written);
    EXPECT_TRUE(tr_sys_file_close(fd));
    EXPECT_TRUE(tr_sys_path_remove(path));
}

TEST_F(FileTest, fileTruncate)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);

    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_file_truncate(fd, 10, &error));
    EXPECT_FALSE(error) << error;
    auto info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(10U, info->size);

    EXPECT_TRUE(tr_sys_file_truncate(fd, 20, &error));
    EXPECT_FALSE(error) << error;
    info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(20U, info->size);

    EXPECT_TRUE(tr_sys_file_truncate(fd, 0, &error));
    EXPECT_FALSE(error) << error;
    info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(0U, info->size);

    EXPECT_TRUE(tr_sys_file_truncate(fd, 50, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_file_close(fd);

    info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(50U, info->size);

    fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);

    EXPECT_TRUE(tr_sys_file_truncate(fd, 25, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_file_close(fd);

    info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(25U, info->size);

    // try to truncate a closed file
    EXPECT_FALSE(tr_sys_file_truncate(fd, 10, &error)); // coverity[USE_AFTER_FREE]
    EXPECT_TRUE(error);
    error = {};

    tr_sys_path_remove(path);
}

TEST_F(FileTest, filePreallocateFast)
{
    static auto constexpr Size = (uint64_t{ 1024U } * 1024U) + 17U;

    auto const test_dir = createTestDir(currentTestName());
#ifdef __linux__
    if (!canReserveBlocks(test_dir, Size)) {
        GTEST_SKIP() << "the test folder's filesystem can't reserve blocks";
    }
#elif defined(_WIN32)
    if (!supportsSparseFiles(test_dir)) {
        GTEST_SKIP() << "the test folder's filesystem doesn't support sparse files";
    }
#endif
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_READ | TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_file_preallocate(fd, Size, TR_SYS_FILE_PREALLOC_FAST, &error)) << error;
    EXPECT_FALSE(error) << error;

    auto const info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(Size, info->size);

#if defined(__linux__) || defined(__APPLE__)
    EXPECT_GE(allocatedBytes(fd), Size);
#elif defined(_WIN32)
    EXPECT_EQ(0U, allocatedBytes(fd)); // sparse
#endif

    tr_sys_file_close(fd);
    tr_sys_path_remove(path);
}

TEST_F(FileTest, filePreallocateFull)
{
    static auto constexpr Size = (uint64_t{ 1024U } * 1024U) + 17U;

    auto const test_dir = createTestDir(currentTestName());
#ifdef __linux__
    if (!canReserveBlocks(test_dir, Size)) {
        GTEST_SKIP() << "the test folder's filesystem can't reserve blocks";
    }
#endif
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_READ | TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    auto error = tr_error{};
    auto const success = tr_sys_file_preallocate(fd, Size, 0, &error);

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
    EXPECT_TRUE(success) << error;
    EXPECT_GE(allocatedBytes(fd), Size);
#else
    // some of these can't reserve blocks without writing
    if (!success) {
        auto const code = error.code();
        EXPECT_TRUE(code == EINVAL || code == EOPNOTSUPP || code == ENOTSUP || code == ENOSYS) << error;
    }
#endif

    if (success) {
        EXPECT_FALSE(error) << error;

        auto const info = tr_sys_path_get_info(path);
        ASSERT_TRUE(info.has_value());
        EXPECT_EQ(Size, info->size);
    }

    tr_sys_file_close(fd);
    tr_sys_path_remove(path);
}

TEST_F(FileTest, filePreallocateReadOnly)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    createFileWithContents(path, "test");
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_READ, 0);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    for (auto const flags : { 0, int{ TR_SYS_FILE_PREALLOC_FAST } }) {
        auto error = tr_error{};
        EXPECT_FALSE(tr_sys_file_preallocate(fd, 4096U, flags, &error));
        EXPECT_TRUE(error);
#ifdef _WIN32
        EXPECT_EQ(ERROR_ACCESS_DENIED, error.code()) << error;
#elif defined(__linux__) || defined(__APPLE__)
        // EINVAL would come from ftruncate(), meaning the reservation call wasn't compiled in
        EXPECT_EQ(EBADF, error.code()) << error;
#endif
    }

    tr_sys_file_close(fd);
    tr_sys_path_remove(path);
}

TEST_F(FileTest, filePreallocateZeroBytes)
{
    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    for (auto const flags : { 0, int{ TR_SYS_FILE_PREALLOC_FAST } }) {
        auto error = tr_error{};
        EXPECT_TRUE(tr_sys_file_preallocate(fd, 0U, flags, &error)) << error;
        EXPECT_FALSE(error) << error;

        auto const info = tr_sys_path_get_info(path);
        ASSERT_TRUE(info.has_value());
        EXPECT_EQ(0U, info->size);
    }

    tr_sys_file_close(fd);
    tr_sys_path_remove(path);
}

#ifdef __linux__
TEST_F(FileTest, filePreallocateFastFallsBackToTruncate)
{
    // a pipe fails fallocate() with ESPIPE and ftruncate() with EINVAL
    auto fds = std::array<int, 2U>{};
    ASSERT_EQ(0, pipe(std::data(fds)));

    auto error = tr_error{};
    EXPECT_FALSE(tr_sys_file_preallocate(fds[1], 4096U, 0, &error));
    EXPECT_EQ(ESPIPE, error.code()) << error;

    error = {};
    EXPECT_FALSE(tr_sys_file_preallocate(fds[1], 4096U, TR_SYS_FILE_PREALLOC_FAST, &error));
    EXPECT_EQ(EINVAL, error.code()) << error;

    close(fds[0]);
    close(fds[1]);
}
#endif

// Apple only: on Linux, ext4 refuses this size with or without the reservation, and XFS fills the disk before failing.
#ifdef __APPLE__
TEST_F(FileTest, filePreallocateFastStopsWhenOutOfSpace)
{
    // more than any test machine's disk, though ftruncate() alone could make it
    static auto constexpr Size = uint64_t{ 100U } << 40U;

    auto const test_dir = createTestDir(currentTestName());
    auto const path = tr_pathbuf{ test_dir, "/a"sv };
    auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0600);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);

    auto error = tr_error{};
    EXPECT_FALSE(tr_sys_file_preallocate(fd, Size, TR_SYS_FILE_PREALLOC_FAST, &error));
    EXPECT_TRUE(error.is_out_of_space()) << error;

    auto const info = tr_sys_path_get_info(path);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(0U, info->size);

    tr_sys_file_close(fd);
    tr_sys_path_remove(path);
}
#endif

TEST_F(FileTest, dirCreate)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ path1, "/b"sv };

    // Can create directory which has parent
    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_dir_create(path1, 0, 0700, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_TRUE(validatePermissions(path1.c_str(), 0700));

    tr_sys_path_remove(path1);
    createFileWithContents(path1, "test");

    // Can't create directory where file already exists
    EXPECT_FALSE(tr_sys_dir_create(path1, 0, 0700, &error));
    EXPECT_TRUE(error);
    error = {};
    EXPECT_FALSE(tr_sys_dir_create(path1, TR_SYS_DIR_CREATE_PARENTS, 0700, &error));
    EXPECT_TRUE(error);
    error = {};

    tr_sys_path_remove(path1);

    // Can't create directory which has no parent
    EXPECT_FALSE(tr_sys_dir_create(path2, 0, 0700, &error));
    EXPECT_TRUE(error);
    EXPECT_FALSE(tr_sys_path_exists(path2));
    error = {};

    // Can create directory with parent directories
    EXPECT_TRUE(tr_sys_dir_create(path2, TR_SYS_DIR_CREATE_PARENTS, 0751, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_TRUE(tr_sys_path_exists(path1));
    EXPECT_TRUE(tr_sys_path_exists(path2));
    EXPECT_TRUE(validatePermissions(path1.c_str(), 0751));
    EXPECT_TRUE(validatePermissions(path2.c_str(), 0751));

    // Can create existing directory (no-op)
    EXPECT_TRUE(tr_sys_dir_create(path1, 0, 0700, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_TRUE(tr_sys_dir_create(path1, TR_SYS_DIR_CREATE_PARENTS, 0700, &error));
    EXPECT_FALSE(error) << error;

    tr_sys_path_remove(path2);
    tr_sys_path_remove(path1);
}

TEST_F(FileTest, dirCreateTemp)
{
    auto const test_dir = createTestDir(currentTestName());

    auto error = tr_error{};
    auto path = tr_pathbuf{ test_dir, "/test-XXXXXX" };
    EXPECT_TRUE(tr_sys_dir_create_temp(std::data(path), &error));
    EXPECT_FALSE(error) << error;
    tr_sys_path_remove(path);

    path.assign(test_dir, "/path-does-not-exist/test-XXXXXX");
    EXPECT_FALSE(tr_sys_dir_create_temp(std::data(path), &error));
    EXPECT_TRUE(error);
}

TEST_F(FileTest, dirGetFiles)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const path1 = tr_pathbuf{ test_dir, "/a"sv };
    auto const path2 = tr_pathbuf{ test_dir, "/b"sv };
    auto const path3 = tr_pathbuf{ test_dir, "/c"sv };

    // an empty folder lists nothing -- not even the `.` and `..` entries
    EXPECT_EQ(std::set<std::string>{}, getFiles(test_dir));

    createFileWithContents(path1, "test");
    EXPECT_EQ(std::set<std::string>({ "a" }), getFiles(test_dir));

    createFileWithContents(path2, "test");
    EXPECT_EQ(std::set<std::string>({ "a", "b" }), getFiles(test_dir));

    // subfolders are listed, as base names like everything else
    tr_sys_dir_create(path3, 0, 0700);
    createFileWithContents(tr_pathbuf{ path3, "/d"sv }, "test");
    EXPECT_EQ(std::set<std::string>({ "a", "b", "c" }), getFiles(test_dir));

    tr_sys_path_remove(path1);
    EXPECT_EQ(std::set<std::string>({ "b", "c" }), getFiles(test_dir));
}

TEST_F(FileTest, dirGetFilesPredicate)
{
    auto const test_dir = createTestDir(currentTestName());

    createFileWithContents(tr_pathbuf{ test_dir, "/visible"sv }, "test");
    createFileWithContents(tr_pathbuf{ test_dir, "/.hidden"sv }, "test");

    auto error = tr_error{};
    auto const defaulted = tr_sys_dir_get_files(test_dir, tr_basename_is_not_dotfile, &error);
    EXPECT_FALSE(error) << error;
    EXPECT_EQ(std::vector<std::string>({ "visible" }), defaulted);

    EXPECT_EQ(std::set<std::string>({ "visible" }), getFiles(test_dir, tr_basename_is_not_dotfile));
    EXPECT_EQ(std::set<std::string>({ ".hidden", "visible" }), getFiles(test_dir, tr_basename_accept_all));
}

TEST_F(FileTest, dirGetFilesUtf8)
{
    auto const test_dir = createTestDir(currentTestName());

    // hiragana has no decomposed form, so this name survives the
    // NFD normalization that some filesystems apply to what they store
    auto constexpr Name = "こんにちは.txt"sv;
    createFileWithContents(tr_pathbuf{ test_dir, '/', Name }, "test");

    EXPECT_EQ(std::set<std::string>({ std::string{ Name } }), getFiles(test_dir));
}

// A folder that isn't there is "no files", not an error: callers watch
// folders that may not exist yet and would otherwise log on every poll.
TEST_F(FileTest, dirGetFilesNotAFolder)
{
    auto const test_dir = createTestDir(currentTestName());

    auto const file = tr_pathbuf{ test_dir, "/foo.fxt"sv };
    createFileWithContents(file, "test");

    // path does not exist
    auto error = tr_error{};
    EXPECT_EQ(std::vector<std::string>{}, tr_sys_dir_get_files("/no/such/path", tr_basename_accept_all, &error));
    EXPECT_FALSE(error) << error;

    // path is a file
    EXPECT_EQ(std::vector<std::string>{}, tr_sys_dir_get_files(file, tr_basename_accept_all, &error));
    EXPECT_FALSE(error) << error;
}

#ifndef _WIN32
TEST_F(FileTest, dirGetFilesUnreadable)
{
    if (getuid() == 0) {
        GTEST_SKIP() << "root can read a folder regardless of its permissions";
    }

    auto const test_dir = createTestDir(currentTestName());
    auto const unreadable = tr_pathbuf{ test_dir, "/unreadable"sv };
    tr_sys_dir_create(unreadable, 0, 0700);
    createFileWithContents(tr_pathbuf{ unreadable, "/a"sv }, "test");
    ASSERT_EQ(0, chmod(unreadable.c_str(), 0));

    auto error = tr_error{};
    EXPECT_EQ(std::vector<std::string>{}, tr_sys_dir_get_files(unreadable, tr_basename_accept_all, &error));
    EXPECT_TRUE(error);

    // let the sandbox clean up after itself
    EXPECT_EQ(0, chmod(unreadable.c_str(), 0700));
}
#endif

} // namespace tr::test
