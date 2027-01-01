// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cerrno>
#include <cstddef> // size_t, std::byte
#include <cstdint> // uint32_t
#include <ctime>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/block-info.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/error.h>
#include <libtransmission/file.h>
#include <libtransmission/macros.h>
#include <libtransmission/makemeta.h>
#include <libtransmission/quark.h>
#include <libtransmission/torrent-metainfo.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/variant.h>
#include <libtransmission/version.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
class MakemetaTest : public SandboxedTest
{
protected:
    static auto constexpr DefaultMaxFileCount = size_t{ 16 };
    static auto constexpr DefaultMaxFileSize = size_t{ 1024 };

    [[nodiscard]] static auto makeRandomFiles(
        std::string_view top,
        size_t n_files = std::max(size_t{ 1U }, tr_rand_int(DefaultMaxFileCount)),
        size_t max_size = DefaultMaxFileSize)
    {
        auto files = std::vector<std::pair<std::string, std::vector<std::byte>>>{};

        for (size_t i = 0U; i < n_files; ++i) {
            auto payload = std::vector<std::byte>{};
            payload.resize(tr_rand_int(max_size) + 1U);
            tr_rand_buffer(std::data(payload), std::size(payload));

            auto filename = tr_pathbuf{ top, '/', "test.XXXXXX" };
            createTmpfileWithContents(std::data(filename), std::data(payload), std::size(payload));
            tr_sys_path_native_separators(std::data(filename));

            files.emplace_back(std::string{ filename.sv() }, payload);
        }

        return files;
    }

    static auto testBuilder(tr_metainfo_builder& builder)
    {
        auto checksums = builder.make_checksums().get();
        EXPECT_FALSE(checksums.error) << checksums.error;
        builder.set_piece_hashes(std::move(checksums.piece_hashes));

        auto metainfo = tr_torrent_metainfo{};
        EXPECT_TRUE(metainfo.parse_benc(builder.benc()));
        EXPECT_EQ(builder.file_count(), metainfo.file_count());
        EXPECT_EQ(builder.piece_size(), metainfo.piece_size());
        EXPECT_EQ(builder.total_size(), metainfo.total_size());
        EXPECT_EQ(builder.total_size(), metainfo.total_size());
        for (size_t i = 0, n = std::min(builder.file_count(), metainfo.file_count()); i < n; ++i) {
            EXPECT_EQ(builder.file_size(i), metainfo.files().file_size(i));
            EXPECT_EQ(builder.path(i), metainfo.files().path(i));
        }
        EXPECT_EQ(builder.name(), metainfo.name());
        EXPECT_EQ(builder.comment(), metainfo.comment());
        EXPECT_EQ(builder.is_private(), metainfo.is_private());
        EXPECT_EQ(builder.announce_list().to_string(), metainfo.announce_list().to_string());
        return metainfo;
    }
};
} // namespace

TEST_F(MakemetaTest, comment)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };

    static auto constexpr Comment = "This is the comment"sv;
    builder.set_comment(Comment);

    EXPECT_EQ(Comment, testBuilder(builder).comment());
}

TEST_F(MakemetaTest, source)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };

    static auto constexpr Source = "This is the source"sv;
    builder.set_source(Source);

    EXPECT_EQ(Source, testBuilder(builder).source());
}

TEST_F(MakemetaTest, isPrivate)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();

    for (bool const is_private : { true, false }) {
        auto builder = tr_metainfo_builder{ filename };
        builder.set_private(is_private);
        EXPECT_EQ(is_private, testBuilder(builder).is_private());
    }
}

TEST_F(MakemetaTest, pieceSize)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();

    for (uint32_t const piece_size : { 16384, 32768 }) {
        auto builder = tr_metainfo_builder{ filename };
        builder.set_piece_size(piece_size);
        EXPECT_EQ(piece_size, testBuilder(builder).piece_size());
    }
}

TEST_F(MakemetaTest, webseeds)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };

    static auto constexpr Webseed = "https://www.example.com/linux.iso"sv;
    builder.set_webseeds(std::vector<std::string>{ std::string{ Webseed } });

    auto const metainfo = testBuilder(builder);
    EXPECT_EQ(1U, metainfo.webseed_count());
    EXPECT_EQ(Webseed, metainfo.webseed(0));
}

TEST_F(MakemetaTest, nameIsRootSingleFile)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };
    EXPECT_EQ(tr_sys_path_basename(filename), testBuilder(builder).name());
}

TEST_F(MakemetaTest, anonymizeTrue)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();

    auto builder = tr_metainfo_builder{ filename };
    builder.set_anonymize(true);
    auto const metainfo = testBuilder(builder);
    EXPECT_EQ(""sv, metainfo.creator());
    EXPECT_EQ(time_t{}, metainfo.date_created());
}

TEST_F(MakemetaTest, anonymizeFalse)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();

    auto builder = tr_metainfo_builder{ filename };
    builder.set_anonymize(false);
    auto const metainfo = testBuilder(builder);
    EXPECT_EQ(TR_USER_AGENT, metainfo.creator().sv());
    auto const now = time(nullptr);
    EXPECT_LE(metainfo.date_created(), now);
    EXPECT_LE(now - 60, metainfo.date_created());
}

TEST_F(MakemetaTest, nameIsRootMultifile)
{
    auto const files = makeRandomFiles(sandboxDir(), 10);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };
    EXPECT_EQ(tr_sys_path_basename(filename), testBuilder(builder).name());
}

TEST_F(MakemetaTest, filesAreSortedByByteValue)
{
    auto const top = tr_pathbuf{ sandboxDir(), "/files"sv };
    createFileWithContents(tr_pathbuf{ top, "/retRansmission.05.txt"sv }, "d"sv);
    createFileWithContents(tr_pathbuf{ top, "/retrAnsmission.02.txt"sv }, "e"sv);
    createFileWithContents(tr_pathbuf{ top, "/rEtransmission.01.txt"sv }, "b"sv);
    createFileWithContents(tr_pathbuf{ top, "/reTransmission.04.txt"sv }, "c"sv);
    createFileWithContents(tr_pathbuf{ top, "/Retransmission.03.txt"sv }, "a"sv);

    auto builder = tr_metainfo_builder{ top };
    ASSERT_EQ(5U, builder.file_count());
    EXPECT_EQ("files/Retransmission.03.txt"sv, builder.path(0));
    EXPECT_EQ("files/rEtransmission.01.txt"sv, builder.path(1));
    EXPECT_EQ("files/reTransmission.04.txt"sv, builder.path(2));
    EXPECT_EQ("files/retRansmission.05.txt"sv, builder.path(3));
    EXPECT_EQ("files/retrAnsmission.02.txt"sv, builder.path(4));

    auto const metainfo = testBuilder(builder);
    ASSERT_EQ(1U, metainfo.piece_count());
    EXPECT_EQ(tr_sha1::digest("abcde"sv), (*metainfo.piece_hashes_in(builder.benc()))[0]);
}

TEST_F(MakemetaTest, filesAreSortedByPathElement)
{
    auto const top = tr_pathbuf{ sandboxDir(), "/files"sv };
    createFileWithContents(tr_pathbuf{ top, "/\xC3\xB8.txt"sv }, "e"sv);
    createFileWithContents(tr_pathbuf{ top, "/z.txt"sv }, "d"sv);
    createFileWithContents(tr_pathbuf{ top, "/foo.txt"sv }, "c"sv);
    createFileWithContents(tr_pathbuf{ top, "/foo-bar/x.txt"sv }, "b"sv);
    createFileWithContents(tr_pathbuf{ top, "/foo/x.txt"sv }, "a"sv);

    auto const builder = tr_metainfo_builder{ top };
    ASSERT_EQ(5U, builder.file_count());
    EXPECT_EQ("files/foo/x.txt"sv, builder.path(0));
    EXPECT_EQ("files/foo-bar/x.txt"sv, builder.path(1));
    EXPECT_EQ("files/foo.txt"sv, builder.path(2));
    EXPECT_EQ("files/z.txt"sv, builder.path(3));
    // U+00F8 sorts after ASCII because bytes compare as unsigned.
    EXPECT_EQ("files/\xC3\xB8.txt"sv, builder.path(4));
}

TEST_F(MakemetaTest, singleFile)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };

    auto trackers = tr_announce_list{};
    trackers.add("udp://tracker.openbittorrent.com:80"sv, trackers.nextTier());
    trackers.add("udp://tracker.publicbt.com:80"sv, trackers.nextTier());
    builder.set_announce_list(std::move(trackers));

    static auto constexpr Comment = "This is the comment"sv;
    builder.set_comment(Comment);

    static auto constexpr IsPrivate = false;
    builder.set_private(IsPrivate);

    static auto constexpr Anonymize = false;
    builder.set_anonymize(Anonymize);

    testBuilder(builder);
}

TEST_F(MakemetaTest, announceSingleTracker)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };

    // add a tracker
    static auto constexpr SingleAnnounce = "udp://tracker.openbittorrent.com:80"sv;
    auto trackers = tr_announce_list{};
    trackers.add(SingleAnnounce, trackers.nextTier());
    builder.set_announce_list(std::move(trackers));

    // generate the torrent and parse it as a variant
    auto checksums = builder.make_checksums().get();
    EXPECT_FALSE(checksums.error.has_value());
    builder.set_piece_hashes(std::move(checksums.piece_hashes));
    auto top = tr_variant_serde::benc().parse(builder.benc());
    ASSERT_TRUE(top);
    auto* map = top->get_if<tr_variant::Map>();

    // confirm there's an "announce" entry
    auto single_announce = map->value_if<std::string_view>(TR_KEY_announce);
    ASSERT_TRUE(single_announce);
    EXPECT_EQ(SingleAnnounce, *single_announce);

    // confirm there's not an "announce-list" entry
    EXPECT_EQ(map->find(TR_KEY_announce_list), std::end(*map));
}

TEST_F(MakemetaTest, announceMultiTracker)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };

    // add the trackers
    auto trackers = tr_announce_list{};
    for (auto const& url : { "udp://tracker.openbittorrent.com:80"sv, "udp://tracker.publicbt.com:80"sv }) {
        trackers.add(url, trackers.nextTier());
    }
    builder.set_announce_list(std::move(trackers));

    // generate the torrent and parse it as a variant
    auto checksums = builder.make_checksums().get();
    EXPECT_FALSE(checksums.error.has_value());
    builder.set_piece_hashes(std::move(checksums.piece_hashes));
    auto top = tr_variant_serde::benc().parse(builder.benc());
    ASSERT_TRUE(top);
    auto* map = top->get_if<tr_variant::Map>();

    // confirm there's an "announce" entry
    auto single_announce = map->value_if<std::string_view>(TR_KEY_announce);
    ASSERT_TRUE(single_announce);
    EXPECT_EQ(builder.announce_list().at(0).announce.sv(), *single_announce);

    // confirm there's an "announce-list" entry
    auto* announce_list_variant = map->find_if<tr_variant::Vector>(TR_KEY_announce_list);
    ASSERT_NE(announce_list_variant, nullptr);
    EXPECT_EQ(std::size(builder.announce_list()), std::size(*announce_list_variant));
}

TEST_F(MakemetaTest, privateAndSourceHasDifferentInfoHash)
{
    auto const files = makeRandomFiles(sandboxDir(), 1);
    auto const [filename, payload] = files.front();
    auto builder = tr_metainfo_builder{ filename };
    auto trackers = tr_announce_list{};
    trackers.add("udp://tracker.openbittorrent.com:80"sv, trackers.nextTier());
    builder.set_announce_list(std::move(trackers));
    auto base_metainfo = testBuilder(builder);

    builder.set_private(true);
    auto private_metainfo = testBuilder(builder);
    EXPECT_NE(base_metainfo.info_hash(), private_metainfo.info_hash());

    builder.set_source("FOO");
    auto private_source_metainfo = testBuilder(builder);
    EXPECT_NE(base_metainfo.info_hash(), private_source_metainfo.info_hash());
    EXPECT_NE(private_metainfo.info_hash(), private_source_metainfo.info_hash());
}

TEST_F(MakemetaTest, rejectsOversizedTorrent)
{
    auto const top = tr_pathbuf{ sandboxDir(), "/oversized"sv };
    ASSERT_TRUE(tr_sys_dir_create(top, 0, 0755));

    // Five 15 TiB sparse files: each is below ext4's 16 TiB file limit, and together they pass the 64 TiB torrent limit.
    auto constexpr SparseFileSize = uint64_t{ 15 } << 40;
    for (int i = 0; i < 5; ++i) {
        auto const path = tr_pathbuf{ top, '/', fmt::format("file-{}.bin", i) };
        auto error = tr_error{};
        auto const fd = tr_sys_file_open(path, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE, 0644, &error);
        ASSERT_NE(TR_BAD_SYS_FILE, fd) << error;
#ifdef _WIN32
        // Windows files are sparse only on request
        auto const ok = tr_sys_file_preallocate(fd, SparseFileSize, TR_SYS_FILE_PREALLOC_FAST, &error);
#else
        auto const ok = tr_sys_file_truncate(fd, SparseFileSize, &error);
#endif
        tr_sys_file_close(fd);
        if (!ok) {
            GTEST_SKIP() << "filesystem does not support 15 TiB sparse files: " << error;
        }
        auto const info = tr_sys_path_get_info(path);
        if (!info || info->size != SparseFileSize) {
            GTEST_SKIP() << "filesystem truncated sparse file size";
        }
    }

    auto builder = tr_metainfo_builder{ top };
    EXPECT_EQ(5U * SparseFileSize, builder.total_size());
    EXPECT_TRUE(tr_metainfo_builder::is_legal_piece_size(builder.piece_size()));
    EXPECT_EQ(0U, builder.piece_count());
    EXPECT_TRUE(builder.set_piece_size(1U << 25));
    EXPECT_EQ(1U << 25, builder.piece_size());
    EXPECT_EQ(0U, builder.piece_count());

    auto const checksums = builder.make_checksums().get();
    EXPECT_EQ(EFBIG, checksums.error.code());
    EXPECT_TRUE(std::empty(checksums.piece_hashes));
}

} // namespace tr::test
