// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::equal
#include <array>
#include <cerrno>
#include <cstddef> // size_t
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/block-info.h>
#include <libtransmission/constants.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/log.h>
#include <libtransmission/macros.h>
#include <libtransmission/torrent-metainfo.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/types.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{

using TorrentMetainfoTest = SessionTest;

TEST_F(TorrentMetainfoTest, magnetLink)
{
    // background info @ http://wiki.theory.org/BitTorrent_Magnet-URI_Webseeding
    auto constexpr MagnetLink =
        "magnet:?"
        "xt=urn:btih:14ffe5dd23188fd5cb53a1d47f1289db70abf31e"
        "&dn=ubuntu_12_04_1_desktop_32_bit"
        "&tr=http%3A%2F%2Ftracker.publicbt.com%2Fannounce"
        "&tr=udp%3A%2F%2Ftracker.publicbt.com%3A80"
        "&ws=http%3A%2F%2F" TR_PROJ_DOMAIN_APEX;

    auto metainfo = tr_torrent_metainfo{};
    EXPECT_TRUE(metainfo.parseMagnet(MagnetLink));
    EXPECT_EQ(0U, metainfo.file_count()); // because it's a magnet link
    EXPECT_EQ(2U, std::size(metainfo.announce_list()));
    EXPECT_EQ(MagnetLink, metainfo.magnet());
}

#define BEFORE_PATH \
    "d10:created by25:Transmission/2.82 (14160)13:creation datei1402280218e8:encoding5:UTF-84:infod5:filesld6:lengthi2e4:pathl"
#define AFTER_PATH \
    "eed6:lengthi2e4:pathl5:b.txteee4:name3:foo12:piece lengthi32768e6:pieces20:aaaaaaaaaaaaaaaaaaaa7:privatei0eee"

// FIXME: split these into parameterized tests?
TEST_F(TorrentMetainfoTest, bucket)
{
    struct LocalTest {
        std::string_view benc;
        bool expected_parse_result;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .benc = BEFORE_PATH "5:a.txt" AFTER_PATH, .expected_parse_result = true },
        // allow empty components, but not =all= empty components, see bug #5517
        { .benc = BEFORE_PATH "0:5:a.txt" AFTER_PATH, .expected_parse_result = true },
        { .benc = BEFORE_PATH "0:0:" AFTER_PATH, .expected_parse_result = false },
        // allow path separators in a filename (replaced with '_')
        { .benc = BEFORE_PATH "7:a/a.txt" AFTER_PATH, .expected_parse_result = true },
        // allow "." components (skipped)
        { .benc = BEFORE_PATH "1:.5:a.txt" AFTER_PATH, .expected_parse_result = true },
        { .benc = BEFORE_PATH "5:a.txt1:." AFTER_PATH, .expected_parse_result = true },
        // allow ".." components (replaced with "__")
        { .benc = BEFORE_PATH "2:..5:a.txt" AFTER_PATH, .expected_parse_result = true },
        { .benc = BEFORE_PATH "5:a.txt2:.." AFTER_PATH, .expected_parse_result = true },
        // fail when coming across an invalid character
        { .benc = "dhe", .expected_parse_result = false },
        { .benc = "d10:longer than 10 characterse", .expected_parse_result = false },
        // fail when string is too short
        { .benc = "d10:short", .expected_parse_result = false },
        // fail on empty string
        { .benc = "", .expected_parse_result = false },
    });

    tr_logSetLevel(TR_LOG_OFF);

    for (auto const& [benc, expected_parse_result] : Tests) {
        auto metainfo = tr_torrent_metainfo{};
        EXPECT_EQ(expected_parse_result, metainfo.parse_benc(benc)) << "Benc: " << benc;
    }
}

TEST_F(TorrentMetainfoTest, sanitizesPathElements)
{
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { BEFORE_PATH "7:a/a.txt" AFTER_PATH, "foo/a_a.txt"sv },
        { BEFORE_PATH "1:a0:5:b.txt" AFTER_PATH, "foo/a/b.txt"sv },
        { BEFORE_PATH "5:a.txt0:" AFTER_PATH, "foo/a.txt"sv },
    });

    for (auto const& [benc, expected] : Tests) {
        auto tm = tr_torrent_metainfo{};
        ASSERT_TRUE(tm.parse_benc(benc)) << benc;
        EXPECT_EQ(expected, tm.file_subpath(0)) << benc;
    }
}

// 3.00 named these files with the name's path separators replaced by '_'
TEST_F(TorrentMetainfoTest, migrateFile)
{
    static auto constexpr Hash = "0123456789abcdef0123456789abcdef01234567"sv;
    static auto constexpr Name = "a/b/c"sv;
    auto const dir = tr_pathbuf{ sandboxDir(), "/torrents"sv };
    auto const legacy = tr_pathbuf{ dir, "/a_b_c."sv, Hash.substr(0, 16), ".torrent"sv };
    auto const current = tr_pathbuf{ dir, '/', Hash, ".torrent"sv };

    // No-op when no legacy file exists
    EXPECT_FALSE(tr_torrent_metainfo::migrate_file(dir, Name, Hash, ".torrent"sv));
    EXPECT_FALSE(tr_sys_path_exists(current));

    // Renames legacy file when current file does not exist
    createFileWithContents(legacy, "legacy-data"sv);
    EXPECT_TRUE(tr_torrent_metainfo::migrate_file(dir, Name, Hash, ".torrent"sv));
    EXPECT_FALSE(tr_sys_path_exists(legacy));
    ASSERT_TRUE(tr_sys_path_exists(current));
    expectContents(current, "legacy-data"sv);

    // No-op when only current file exists
    EXPECT_FALSE(tr_torrent_metainfo::migrate_file(dir, Name, Hash, ".torrent"sv));
    EXPECT_TRUE(tr_sys_path_exists(current));

    // Removes legacy file and keeps current file when both exist
    createFileWithContents(current, "current-data"sv);
    createFileWithContents(legacy, "stale-legacy"sv);
    EXPECT_FALSE(tr_torrent_metainfo::migrate_file(dir, Name, Hash, ".torrent"sv));
    EXPECT_FALSE(tr_sys_path_exists(legacy));
    ASSERT_TRUE(tr_sys_path_exists(current));
    expectContents(current, "current-data"sv);
}

TEST_F(TorrentMetainfoTest, removeFile)
{
    static auto constexpr Hash = "fedcba9876543210fedcba9876543210fedcba98"sv;
    static auto constexpr Name = "dir/sub/name"sv;
    auto const dir = tr_pathbuf{ sandboxDir(), "/torrents"sv };
    auto const legacy = tr_pathbuf{ dir, "/dir_sub_name."sv, Hash.substr(0, 16), ".torrent"sv };
    auto const current = tr_pathbuf{ dir, '/', Hash, ".torrent"sv };

    createFileWithContents(legacy, "legacy"sv);
    createFileWithContents(current, "current"sv);
    ASSERT_TRUE(tr_sys_path_exists(legacy));
    ASSERT_TRUE(tr_sys_path_exists(current));

    tr_torrent_metainfo::remove_file(dir, Name, Hash, ".torrent"sv);
    EXPECT_FALSE(tr_sys_path_exists(legacy));
    EXPECT_FALSE(tr_sys_path_exists(current));

    // Safe no-op when neither file exists
    tr_torrent_metainfo::remove_file(dir, Name, Hash, ".torrent"sv);
    EXPECT_FALSE(tr_sys_path_exists(legacy));
    EXPECT_FALSE(tr_sys_path_exists(current));
}

TEST_F(TorrentMetainfoTest, parseBencFuzzRegressions)
{
    static auto constexpr Tests = std::to_array<std::string_view>({
        "ZC/veNSVW0Ss+KGfMqH4DQqtYXzgmVi5oBi0XlxviLytlwwjf7MLanOcnS73eSB/iye83hVyvSWg27tPl5oqWdNEZ0euMbo7E8FH/xgTvUEOnBVgvPno50CyI7c5F2QTw16avUB7dvGzx5xIjzJ2qkD2BsNtOoiZI3skC6XwSifsDfJUN8NxHFiwvWxmZRLq2eQlE2wGxAW5aLj6U1MHDzPZ83+2o81pRyMr11bHmWFcNorTGLeOpHBd9veduHpNOKNwOatoXeb57jZCy1Zmu9y/wCuUx6DP3I5FGQ/t3AYh7w028Z/zgIlvWat6QjqSPp7j1nEbl6SNZNl1doGmusl9hvRsbaCq9b1XHpTDtQSJ8Owj07fph0p0ZVu5kJpQBfOGsHLh6ALVrTepptIvcnNW9+nauE+NJa2z+9Yla7780sCdBsGYZZA6HUr0J9GXES7+uRPPBwAl2YB1qWhCsOCClixTiAlwrsBl1bJ/a4FV04aU5jXDEYrpJMzdSAEoypDWMsn3Fc5umLqJ1jtqPqykKY0HjPrCkVAMmvmacauBzIj5Eg/uw0xtZp+wXdLQv8qyuXgsJs7dExZbgTgfPY4niTBpftM6YFQrCx/IxiMshYp7tMolykoed/8gZMm6yyWizzml4BlvnvY3+J2eVKRvS7QToRKxN5eFP9l/pflrK+8cHbwVnjQ1pE3hTQACmNIQHRTY2QoOGwG+HTwo48akfbJnjJ3F0iN6miy7lvv5u0p1rpbM2On5FJ3G98OYnzGIxf8BomHvVp/3eX6QJZUMZKsUTpgbRqg0AJH9FjiERQ9v6B25Va+Q0yV8z5DmiA5AgyIwkIzlSBAl0PYsNaw+rH06a93yBhAfK6EPSArYLjMI6o/1kF4UxNyfE+F79xbdCAKRAX3iJ7DH1GncFoIQ1fZd/uZaF9tXjViQ7P/sHuKdZvfLpvJq88JV5Pcdsfdlle86QAF4weB+k/k8f/xgvxRNbbcAfjLvEHhDBzfEvHkgFrW19WvLHyAqjjUovpecIu3KeCqwyOr1dHViUVelxqc5BklyGQ+Asd6GnWPSzO5Hamj4rYrapgogEup5PKm1j2CgL2HH2tySWwjgtOWbooGhsdBnCeQOsapCxwc6ALtudG4Q9RBu6A6pLUfFE3rm1RuvNGoJNHiEQ4BAFiqLpYJd4lR7V2fI6EIKug0dB3SpHpUeNCQbG67IM+kVe0I+vP3cECGOGXo="sv,
    });

    for (auto const& test : Tests) {
        auto tm = tr_torrent_metainfo{};
        tm.parse_benc(tr_base64_decode(test));
    }
}

TEST_F(TorrentMetainfoTest, parseBencFuzz)
{
    auto buf = std::vector<char>{};

    for (size_t i = 0; i < 100000U; ++i) {
        buf.resize(tr_rand_int(1024U));
        tr_rand_buffer(std::data(buf), std::size(buf));
        // std::cerr << '[' << tr_base64_encode({ std::data(buf), std::size(buf) }) << ']' << std::endl;

        auto tm = tr_torrent_metainfo{};
        tm.parse_benc({ std::data(buf), std::size(buf) });
    }
}

TEST_F(TorrentMetainfoTest, AndroidTorrent)
{
    auto const filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/Android-x86 8.1 r6 iso.torrent"sv };

    auto builder = tr_torrent_builder{ session_ };
    auto error = tr_error{};
    EXPECT_TRUE(builder.set_metainfo_from_file(filename, &error));
    EXPECT_FALSE(error) << error;
    auto const& metainfo = builder.metainfo();
    EXPECT_EQ(336, metainfo.info_dict_offset());
    EXPECT_EQ(26583, metainfo.info_dict_size());
}

TEST_F(TorrentMetainfoTest, builderSaveContents)
{
    auto const sandbox = tr::test::Sandbox::createSandbox(::testing::TempDir(), TR_PROJ_APPNAME "-test-XXXXXX");
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/Android-x86 8.1 r6 iso.torrent"sv };
    auto const tgt_filename = tr_pathbuf{ sandbox, "save-contents-test.torrent" };

    // try saving without passing any metainfo.
    auto builder = tr_torrent_builder{ session_ };
    auto error = tr_error{};
    EXPECT_FALSE(builder.save(tgt_filename, &error));
    EXPECT_TRUE(error);
    EXPECT_EQ(EINVAL, error.code());
    error = {};

    // now try saving _with_ metainfo
    EXPECT_TRUE(builder.set_metainfo_from_file(src_filename, &error));
    EXPECT_FALSE(error) << error;
    EXPECT_TRUE(builder.save(tgt_filename, &error));
    EXPECT_FALSE(error) << error;

    // the saved contents should match the source file's contents
    auto src_contents = std::vector<char>{};
    EXPECT_TRUE(tr_file_read(src_filename.sv(), src_contents, &error));
    auto tgt_contents = std::vector<char>{};
    EXPECT_TRUE(tr_file_read(tgt_filename.sv(), tgt_contents, &error));
    EXPECT_EQ(src_contents, tgt_contents);

    // cleanup
    EXPECT_TRUE(tr_sys_path_remove(tgt_filename, &error));
    EXPECT_FALSE(error) << error;
}

TEST_F(TorrentMetainfoTest, saveAnnounceList)
{
    auto constexpr Urls = std::to_array<char const*>({
        "https://www.example.com/a/announce",
        "https://www.example.com/b/announce",
        "https://www.example.com/c/announce",
    });
    auto constexpr Tiers = std::to_array<tr_tracker_tier_t>({ 0, 1, 2 });

    // first, set up a scratch torrent
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/Android-x86 8.1 r6 iso.torrent"sv };
    auto const tgt_filename = tr_pathbuf{ sandboxDir(), "/save-announce-list-test.torrent"sv };
    auto error = tr_error{};
    EXPECT_TRUE(tr_sys_path_copy(src_filename, tgt_filename, &error)) << error;

    auto tm = tr_torrent_metainfo{};
    EXPECT_TRUE(tm.parse_torrent_file(tgt_filename.sv()));
    auto const old_offset = tm.info_dict_offset();

    // give it new trackers
    auto& announce_list = tm.announce_list();
    announce_list = tr_announce_list{};
    EXPECT_TRUE(announce_list.add(Urls[0], Tiers[0]));
    EXPECT_TRUE(announce_list.add(Urls[1], Tiers[1]));
    EXPECT_TRUE(announce_list.add(Urls[2], Tiers[2]));

    // a failed save leaves the file and info_dict_offset() alone
    EXPECT_FALSE(tm.save_announce_list("/this/path/does/not/exist", &error));
    EXPECT_TRUE(error);
    EXPECT_NE(0, error.code());
    EXPECT_EQ(old_offset, tm.info_dict_offset());
    error = {};

    // a file without the torrent's info dict is left alone
    auto const no_info_filename = tr_pathbuf{ sandboxDir(), "/no-info.torrent"sv };
    auto constexpr NoInfo = "d7:comment3:fooe"sv;
    EXPECT_TRUE(tr_file_save(no_info_filename.sv(), NoInfo, &error)) << error;
    EXPECT_FALSE(tm.save_announce_list(no_info_filename.sv(), &error));
    EXPECT_TRUE(error);
    EXPECT_EQ(old_offset, tm.info_dict_offset());
    error = {};
    auto contents = std::vector<char>{};
    EXPECT_TRUE(tr_file_read(no_info_filename.sv(), contents, &error)) << error;
    EXPECT_EQ(NoInfo, std::string_view(std::data(contents), std::size(contents)));

    // now save to a real torrent file
    EXPECT_TRUE(tm.save_announce_list(tgt_filename.sv(), &error));
    EXPECT_FALSE(error) << error;

    // the saved file is the same torrent with the new trackers
    auto saved = tr_torrent_metainfo{};
    EXPECT_TRUE(saved.parse_torrent_file(tgt_filename.sv()));
    EXPECT_EQ(tm.info_hash(), saved.info_hash());
    EXPECT_EQ(tm.date_created(), saved.date_created());
    EXPECT_TRUE(
        std::equal(
            std::begin(announce_list),
            std::end(announce_list),
            std::begin(saved.announce_list()),
            std::end(saved.announce_list())));

    // the new trackers moved the info dict, and tm knows where to
    EXPECT_NE(old_offset, saved.info_dict_offset());
    EXPECT_EQ(saved.info_dict_offset(), tm.info_dict_offset());
}

// The info dict's keys aren't sorted. A tracker edit, which rewrites the
// file, keeps the info dict's bytes, and with them the info hash and the
// place of the piece hashes.
TEST_F(TorrentMetainfoTest, saveAnnounceListKeepsTheInfoDictsBytes)
{
    auto const hash = std::string(std::tuple_size_v<tr_sha1_digest_t>, 'h');
    auto const filename = tr_pathbuf{ sandboxDir(), "/unsorted.torrent"sv };
    auto const benc = fmt::format("d4:infod6:pieces20:{:s}6:lengthi1e4:name1:a12:piece lengthi16384eee", hash);
    auto error = tr_error{};
    ASSERT_TRUE(tr_file_save(filename.sv(), benc, &error)) << error;

    auto tm = tr_torrent_metainfo{};
    ASSERT_TRUE(tm.parse_torrent_file(filename.sv()));
    EXPECT_TRUE(tm.announce_list().add("https://example.com/announce"sv, 0));
    EXPECT_TRUE(tm.save_announce_list(filename.sv(), &error)) << error;

    auto saved = tr_torrent_metainfo{};
    ASSERT_TRUE(saved.parse_torrent_file(filename.sv()));
    EXPECT_EQ(tm.info_hash(), saved.info_hash());
    EXPECT_EQ(1U, std::size(saved.announce_list()));
    EXPECT_EQ(saved.info_dict_offset(), tm.info_dict_offset());

    auto const empty_filename = tr_pathbuf{ sandboxDir(), "/empty.torrent"sv };
    ASSERT_TRUE(tr_file_save(empty_filename.sv(), ""sv, &error)) << error;
    EXPECT_FALSE(tm.save_announce_list(empty_filename.sv(), &error));
    EXPECT_TRUE(error);

    auto const other_benc = fmt::format("d4:infod6:lengthi1e4:name1:b12:piece lengthi16384e6:pieces20:{:s}ee", hash);
    auto const other_filename = tr_pathbuf{ sandboxDir(), "/other.torrent"sv };
    ASSERT_TRUE(tr_file_save(other_filename.sv(), other_benc, &error)) << error;
    auto const offset_before = tm.info_dict_offset();
    error = {};
    EXPECT_FALSE(tm.save_announce_list(other_filename.sv(), &error));
    EXPECT_EQ(EINVAL, error.code());
    EXPECT_EQ(offset_before, tm.info_dict_offset());
    expectContents(other_filename.sv(), other_benc);

    error = tr_error::from_errno(ENOENT);
    EXPECT_EQ(nullptr, tr_torrent_metainfo::read_piece_hashes(empty_filename.sv(), tm.info_hash(), 1U, &error));
    EXPECT_EQ(EINVAL, error.code());
}

TEST_F(TorrentMetainfoTest, magnetInfoHash)
{
    // compatibility with magnet torrents created by Transmission <= 3.0
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/gimp-2.10.32-1-arm64.dmg.torrent"sv };
    auto tm = tr_torrent_metainfo{};
    EXPECT_TRUE(tm.parse_torrent_file(src_filename));
}

TEST_F(TorrentMetainfoTest, HoffmanStyleWebseeds)
{
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/debian-11.2.0-amd64-DVD-1.iso.torrent"sv };
    auto tm = tr_torrent_metainfo{};
    EXPECT_TRUE(tm.parse_torrent_file(src_filename));
    EXPECT_EQ(size_t{ 2 }, tm.webseed_count());
    EXPECT_EQ(
        "https://cdimage.debian.org/cdimage/release/11.2.0//srv/cdbuilder.debian.org/dst/deb-cd/weekly-builds/amd64/iso-dvd/debian-11.2.0-amd64-DVD-1.iso"sv,
        tm.webseed(0));
    EXPECT_EQ(
        "https://cdimage.debian.org/cdimage/archive/11.2.0//srv/cdbuilder.debian.org/dst/deb-cd/weekly-builds/amd64/iso-dvd/debian-11.2.0-amd64-DVD-1.iso"sv,
        tm.webseed(1));
}

TEST_F(TorrentMetainfoTest, GetRightStyleWebseedList)
{
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/webseed-getright-list.torrent"sv };
    auto tm = tr_torrent_metainfo{};
    EXPECT_TRUE(tm.parse_torrent_file(src_filename));
    EXPECT_EQ(size_t{ 2 }, tm.webseed_count());
    EXPECT_EQ("http://www.webseed-one.com/"sv, tm.webseed(0));
    EXPECT_EQ("http://webseed-two.com/"sv, tm.webseed(1));
}

TEST_F(TorrentMetainfoTest, GetRightStyleWebseedString)
{
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, "/webseed-getright-string.torrent"sv };
    auto tm = tr_torrent_metainfo{};
    EXPECT_TRUE(tm.parse_torrent_file(src_filename));
    EXPECT_EQ(size_t{ 1 }, tm.webseed_count());
    EXPECT_EQ("http://www.webseed-one.com/"sv, tm.webseed(0));
}

TEST_F(TorrentMetainfoTest, piecesKeyTest)
{
    static auto constexpr BadTorrents = std::to_array<std::pair<std::string_view, std::string_view>>({
        { "missing-pieces-key.torrent"sv, "missing v1 metadata"sv },
        { "bad-pieces-key.torrent"sv, "missing v1 metadata"sv },
        { "empty-pieces-key.torrent"sv, "missing v1 metadata"sv },
        { "too-few-pieces.torrent"sv, "'pieces' and torrent size mismatch: 7, 6"sv },
        { "too-many-pieces.torrent"sv, "'pieces' and torrent size mismatch: 5, 6"sv },
        { "dup-pieces-key.torrent"sv, "invalid duplicate 'pieces'"sv },
        { "invalid-pieces-length.torrent"sv,
          "invalid 'pieces' size: 119"sv }, // Test for https://github.com/transmission/transmission/issues/3591
    });

    {
        auto tm = tr_torrent_metainfo{};
        static auto constexpr Path = LIBTRANSMISSION_TEST_ASSETS_DIR "/perfect-pieces.torrent"sv;
        EXPECT_TRUE(tm.parse_torrent_file(Path));
    }

    for (auto const& [name, errmsg] : BadTorrents) {
        auto error = tr_error{};
        auto tm = tr_torrent_metainfo{};
        auto const path = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, '/', name };
        EXPECT_FALSE(tm.parse_torrent_file(path, nullptr, &error));
        EXPECT_EQ(error.code(), EINVAL);
        EXPECT_EQ(error.message(), errmsg);
    }
}

TEST_F(TorrentMetainfoTest, acceptsSmallV1Pieces)
{
    auto benc = "d4:infod6:lengthi32768e4:name4:test12:piece lengthi8192e6:pieces80:"s;
    benc += std::string(80U, 'a');
    benc += "ee";

    auto tm = tr_torrent_metainfo{};
    ASSERT_TRUE(tm.parse_benc(benc));
    EXPECT_EQ(8192U, tm.piece_size());
    EXPECT_EQ(4U, tm.piece_count());
    EXPECT_EQ(4U, tm.block_count());
    EXPECT_EQ(8192U, tm.block_info().block_size());
}

TEST_F(TorrentMetainfoTest, pathKeyTest)
{
    static auto constexpr BadTorrents = std::array{ "dup-files.torrent"sv };

    for (auto const& name : BadTorrents) {
        auto tm = tr_torrent_metainfo{};
        auto const path = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, '/', name };
        EXPECT_FALSE(tm.parse_torrent_file(path));
    }
}

TEST_F(TorrentMetainfoTest, utf8Test)
{
// MacOS implementation uses non-deterministic conversion for illegal UTF-8
#if (defined(__APPLE__) && defined(__clang__))
    GTEST_SKIP();
#endif
    auto const src_filename = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR "/bad-utf8-path.torrent"sv };
    auto tm = tr_torrent_metainfo{};
    EXPECT_TRUE(tm.parse_torrent_file(src_filename));

    // good name: bad-utf8-path/πfile.😀😀😀
    EXPECT_EQ("bad-utf8-path/\u03C0file.\U0001F600\U0001F600\U0001F600", tm.file_subpath(0));
    // bad name, gets masked to: bad-utf8-path/file�.foo
    EXPECT_EQ("bad-utf8-path/file\uFFFD.foo", tm.file_subpath(1));
}

TEST_F(TorrentMetainfoTest, preservesInfoDictOrder)
{
    // These torrents' info dict are ordered differently, but they are identical otherwise.
    //
    // BEP-3 requires any dict to be sorted, but there are torrents where this is not
    // obeyed in the wild.
    //
    // These v1 hashes are calculated by hand with this command:
    // dd if=${TORRENT_FILE} skip=225 count=343 bs=1 status=none | sha1sum -b
    static auto constexpr Tests = std::to_array<std::pair<std::string_view, std::string_view>>({
        { "unordered-info-dict.torrent"sv, "e44a814ac5ed962f9181638d1136a6aface3f734"sv },
        { "perfect-pieces.torrent"sv, "efa7eb3dec5661698f353fde079418543a63e872"sv },
    });

    for (auto const& [name, v1hash] : Tests) {
        auto tm = tr_torrent_metainfo{};
        auto const path = tr_pathbuf{ LIBTRANSMISSION_TEST_ASSETS_DIR, '/', name };
        EXPECT_TRUE(tm.parse_torrent_file(path)) << name;

        EXPECT_EQ(tm.info_hash_string(), v1hash);
    }
}

TEST_F(TorrentMetainfoTest, v2InfoHashNeedsV2Metadata)
{
    // the same one-piece torrent, without and with `meta version`
    static auto constexpr V1Info = "d6:lengthi16e4:name3:foo12:piece lengthi16384e6:pieces20:01234567890123456789e"sv;
    static auto constexpr HybridInfo =
        "d6:lengthi16e12:meta versioni2e4:name3:foo12:piece lengthi16384e6:pieces20:01234567890123456789e"sv;

    auto const to_benc = [](std::string_view const info) {
        auto benc = std::string{ "d4:info" };
        benc += info;
        benc += 'e';
        return benc;
    };

    auto tm = tr_torrent_metainfo{};
    ASSERT_TRUE(tm.parse_benc(to_benc(V1Info)));
    EXPECT_FALSE(tm.has_v2_metadata());
    EXPECT_EQ(tr_sha1_string{ tr_sha1::digest(V1Info) }, tm.info_hash_string());
    EXPECT_TRUE(std::empty(tm.info_hash2_string()));

    ASSERT_TRUE(tm.parse_benc(to_benc(HybridInfo)));
    EXPECT_TRUE(tm.has_v2_metadata());
    EXPECT_EQ(tr_sha1_string{ tr_sha1::digest(HybridInfo) }, tm.info_hash_string());
    EXPECT_EQ(tr_sha256_string{ tr_sha256::digest(HybridInfo) }, tm.info_hash2_string());
}

TEST_F(TorrentMetainfoTest, rejectsDuplicateInfoDictAndResetsOnFailure)
{
    auto const hash = std::string(std::tuple_size_v<tr_sha1_digest_t>, 'h');
    auto const duplicate_info = fmt::format(
        "d4:infod6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:{:s}e4:infodee",
        hash);
    auto const mismatched_pieces = fmt::format(
        "d4:infod6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces40:{:s}{:s}ee",
        hash,
        hash);

    auto tm = tr_torrent_metainfo{};
    auto error = tr_error{};
    EXPECT_FALSE(tm.parse_benc(duplicate_info, &error));
    EXPECT_EQ(EINVAL, error.code());
    EXPECT_TRUE(std::empty(tm.info_hash_string()));
    EXPECT_EQ(0U, tm.info_dict_size());

    error = {};
    EXPECT_FALSE(tm.parse_benc(mismatched_pieces, &error));
    EXPECT_EQ(EINVAL, error.code());
    EXPECT_TRUE(std::empty(tm.info_hash_string()));
    EXPECT_EQ(0U, tm.info_dict_size());
}

TEST_F(TorrentMetainfoTest, singleFileDotNameSanitizesOrRejects)
{
    auto const pieces = std::string(std::tuple_size_v<tr_sha1_digest_t>, 'h');
    auto const benc = fmt::format("d4:infod6:lengthi16384e4:name2:..12:piece lengthi16384e6:pieces20:{:s}ee", pieces);

    auto tm = tr_torrent_metainfo{};
    auto error = tr_error{};
#ifdef _WIN32
    EXPECT_FALSE(tm.parse_benc(benc, &error));
    EXPECT_EQ(EINVAL, error.code());
#else
    ASSERT_TRUE(tm.parse_benc(benc, &error)) << error;
    EXPECT_EQ("_.."sv, tm.file_subpath(0));
#endif
}

namespace
{
[[nodiscard]] std::string makeSingleFileBenc(int64_t const length, int64_t const piece_length, size_t const n_pieces = 1U)
{
    auto const pieces = std::string(n_pieces * std::tuple_size_v<tr_sha1_digest_t>, 'h');
    return fmt::format(
        "d4:infod6:lengthi{}e4:name1:t12:piece lengthi{}e6:pieces{}:{}ee",
        length,
        piece_length,
        std::size(pieces),
        pieces);
}
} // namespace

TEST_F(TorrentMetainfoTest, rejectsOutOfRangeSizes)
{
    static auto constexpr BadPieceLength = "invalid 'piece length': "sv;
    static auto constexpr TooBig = "torrent size exceeds maximum supported size"sv;
    static auto constexpr MaxInt64 = std::numeric_limits<int64_t>::max();
    static auto constexpr MaxTotalSize = tr_block_info::max_total_size(TrBlockSize);

    auto const make_multi_file_benc = [](int64_t const a, int64_t const b, int64_t const c) {
        return fmt::format(
            "d4:infod5:filesld6:lengthi{}e4:pathl1:aeed6:lengthi{}e4:pathl1:beed6:lengthi{}e4:pathl1:ceee"
            "4:name1:t12:piece lengthi16384e6:pieces20:hhhhhhhhhhhhhhhhhhhhee",
            a,
            b,
            c);
    };

    auto const tests = std::vector<std::pair<std::string, std::string_view>>{
        { makeSingleFileBenc(1, -16384), BadPieceLength },
        { makeSingleFileBenc(1, 0), BadPieceLength },
        { makeSingleFileBenc(1, int64_t{ 1 } << 32), BadPieceLength },
        { makeSingleFileBenc(1, (int64_t{ 1 } << 32) + 16384), BadPieceLength }, // is 16384 in 32 bits
        // 'piece length' is outside of 'info'
        { "d4:infod6:lengthi1e4:name1:t6:pieces20:hhhhhhhhhhhhhhhhhhhhe12:piece lengthi16384ee", BadPieceLength },

        { makeSingleFileBenc(-16384, 16384), TooBig },
        { makeSingleFileBenc(MaxTotalSize + 1U, 16384), TooBig },
        { makeSingleFileBenc((int64_t{ 1 } << 32) + 1, 1), TooBig }, // is one piece in 32 bits
        { make_multi_file_benc(32768, -16384, 0), TooBig }, // sums to 16384
        { make_multi_file_benc(MaxTotalSize, 1, 0), TooBig },
        { make_multi_file_benc(MaxInt64, MaxInt64, 16386), TooBig }, // sums to 16384 in 64 bits
    };

    for (auto const& [benc, errmsg] : tests) {
        auto tm = tr_torrent_metainfo{};
        auto error = tr_error{};
        EXPECT_FALSE(tm.parse_benc(benc, &error)) << benc;
        EXPECT_EQ(EINVAL, error.code()) << benc;
        EXPECT_TRUE(error.message().starts_with(errmsg)) << benc << ' ' << error;
    }
}

TEST_F(TorrentMetainfoTest, acceptsSizesAtTheLimits)
{
    static auto constexpr MaxPieceSize = std::numeric_limits<uint32_t>::max();

    auto tm = tr_torrent_metainfo{};
    auto error = tr_error{};

    // v1 torrents can have pieces smaller than a block
    ASSERT_TRUE(tm.parse_benc(makeSingleFileBenc(20000, 8192, 3U), &error)) << error;
    EXPECT_EQ(8192U, tm.piece_size());
    EXPECT_EQ(3U, tm.piece_count());
    EXPECT_EQ(3U, tm.block_info().block_count());

    ASSERT_TRUE(tm.parse_benc(makeSingleFileBenc(1, MaxPieceSize), &error)) << error;
    EXPECT_EQ(MaxPieceSize, tm.piece_size());

    static auto constexpr PieceSize = uint32_t{ 1U } << 31;
    static auto constexpr MaxTotalSize = tr_block_info::max_total_size(PieceSize);
    ASSERT_TRUE(tm.parse_benc(makeSingleFileBenc(MaxTotalSize, PieceSize, 32768U), &error)) << error;
    EXPECT_EQ(MaxTotalSize, tm.total_size());
    EXPECT_EQ(32768U, tm.piece_count());
}

TEST_F(TorrentMetainfoTest, ignoresPieceLengthOutsideInfo)
{
    static auto constexpr Benc =
        "d4:infod6:lengthi1e4:name1:t12:piece lengthi32768e6:pieces20:hhhhhhhhhhhhhhhhhhhhe12:piece lengthi16384ee"sv;

    auto tm = tr_torrent_metainfo{};
    ASSERT_TRUE(tm.parse_benc(Benc));
    EXPECT_EQ(32768U, tm.piece_size());
}

} // namespace tr::test
