// This file Copyright (C) 2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/crypto-utils.h> // tr_base64_decode(), tr_sha1
#include <libtransmission/error.h>
#include <libtransmission/file.h> // tr_sys_path_exists()
#include <libtransmission/torrent-magnet.h>
#include <libtransmission/torrent-metainfo.h>

#include "session-fixtures.h"

namespace tr::test
{

using TorrentMagnetTest = SessionTest;

namespace
{
[[nodiscard]] std::string getMetadata(tr_torrent const& tor)
{
    auto metadata = std::string{};
    for (auto piece = 0;; ++piece) {
        auto const data = tor.get_metadata_piece(piece);
        if (!data) {
            return metadata;
        }

        metadata.append(reinterpret_cast<char const*>(std::data(*data)), std::size(*data));
    }
}
} // namespace

TEST_F(TorrentMagnetTest, getMetadataPiece)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    EXPECT_NE(nullptr, tor);

    auto const metadata = getMetadata(*tor);
    EXPECT_EQ(tor->info_dict_size(), std::size(metadata));

    auto benc = std::string{
        "d8:announce31:http://www.example.com/announce10:created by25:Transmission/2.61 (13407)13:creation datei1358704075e8:encoding5:UTF-84:info"
    };
    benc += metadata;
    benc += 'e';

    auto torrent_metainfo = tr_torrent_metainfo{};
    auto error = tr_error{};
    EXPECT_TRUE(torrent_metainfo.parse_benc(benc, &error));
    EXPECT_FALSE(error) << error.message();

    EXPECT_EQ(tor->info_hash(), torrent_metainfo.info_hash());
}

TEST_F(TorrentMagnetTest, getMetadataPieceAfterTrackerEdit)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);

    // two trackers add "announce-list", which precedes "info" in the .torrent file
    auto const old_offset = tor->info_dict_offset();
    EXPECT_TRUE(tor->set_announce_list("https://a.example.com/announce\nhttps://b.example.com/announce"));
    EXPECT_NE(old_offset, tor->info_dict_offset());

    EXPECT_EQ(tor->info_hash(), tr_sha1::digest(getMetadata(*tor)));
}

TEST_F(TorrentMagnetTest, getMetadataPieceAndTrackerEditIgnoreDiskWithoutTorrentFile)
{
    auto const hash = std::string(std::tuple_size_v<tr_sha1_digest_t>, 'h');
    auto const benc = fmt::format("d4:infod6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:{:s}ee", hash);

    auto builder = tr_torrent_builder{ session_ };
    ASSERT_TRUE(builder.set_metainfo(benc));
    builder.set_paused(true);

    // Pre-existing file at the stored path prevents saving a copy, so the torrent
    // has no owned .torrent file on disk and must neither serve nor rewrite it.
    auto const stored_path = builder.metainfo().torrent_file(session_->torrentDir());
    static auto constexpr Unrelated = "unrelated-disk-bytes"sv;
    createFileWithContents(stored_path, Unrelated);

    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);
    EXPECT_FALSE(tor->get_metadata_piece(0).has_value());
    EXPECT_TRUE(tor->set_announce_list("https://a.example.com/announce\nhttps://b.example.com/announce"));
    EXPECT_EQ(2U, std::size(tor->announce_list()));
    expectContents(stored_path, Unrelated);
}

TEST_F(TorrentMagnetTest, setMetadataPiece)
{
    auto* const tor = zeroTorrentMagnetInit();
    EXPECT_NE(nullptr, tor);
    EXPECT_FALSE(tor->has_metainfo());
    EXPECT_EQ(tor->get_metadata_percent().have(), 0U);
    EXPECT_EQ(tor->get_metadata_percent().total(), 0U);
    EXPECT_FALSE(tor->get_metadata_percent().is_complete());

    auto const metainfo_benc = tr_base64_decode(ZeroTorrentInfoDictBase64);
    auto const metainfo_size = std::size(metainfo_benc);
    auto const size = static_cast<int64_t>(metainfo_size);
    EXPECT_LE(metainfo_size, MetadataPieceSize);
    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(size, tr_time()));
        tor->set_metadata_piece(size, 0, std::data(metainfo_benc), metainfo_size);
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));
    blockingRunInSessionThread([&] {
        EXPECT_EQ(tor->info_dict_size(), metainfo_size);
        EXPECT_TRUE(tor->get_metadata_percent().is_complete());
        EXPECT_EQ(tor->get_metadata_percent().have(), metainfo_size);
        EXPECT_EQ(tor->get_metadata_percent().total(), metainfo_size);
    });
}

TEST_F(TorrentMagnetTest, wrongSizeDoesNotBlockRightSize)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const metainfo_benc = tr_base64_decode(ZeroTorrentInfoDictBase64);
    auto const size = static_cast<int64_t>(std::size(metainfo_benc));
    auto const garbage = std::string(MetadataPieceSize, 'x');
    static auto constexpr WrongSize = int64_t{ MetadataPieceSize + 1 };

    // one peer announced a wrong size before another announced the right one
    blockingRunInSessionThread([&] {
        auto const now = tr_time();
        EXPECT_EQ(0, tor->get_next_metadata_request(WrongSize, now));
        EXPECT_EQ(0, tor->get_next_metadata_request(size, now));

        // the wrong size's piece doesn't fit the right size
        tor->set_metadata_piece(WrongSize, 0, std::data(garbage), std::size(garbage));
        tor->set_metadata_piece(size, 0, std::data(garbage), std::size(garbage));
        EXPECT_EQ(std::size(garbage), tor->get_metadata_percent().have());
        EXPECT_EQ(static_cast<uint64_t>(WrongSize), tor->get_metadata_percent().total());

        tor->set_metadata_piece(size, 0, std::data(metainfo_benc), std::size(metainfo_benc));
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));
    EXPECT_EQ(tor->info_hash(), tr_sha1::digest(getMetadata(*tor)));
}

TEST_F(TorrentMagnetTest, failedSizeIsRedownloaded)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const metainfo_benc = tr_base64_decode(ZeroTorrentInfoDictBase64);
    auto const size = static_cast<int64_t>(std::size(metainfo_benc));
    auto const garbage = std::string(std::size(metainfo_benc), 'x');

    // a piece that doesn't match the info hash
    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(size, tr_time()));
        tor->set_metadata_piece(size, 0, std::data(garbage), std::size(garbage));
    });
    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->get_metadata_percent().total() == 0U; }, 5000));
    EXPECT_FALSE(tor->has_metainfo());

    // the next request starts that size over
    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(size, tr_time()));
        tor->set_metadata_piece(size, 0, std::data(metainfo_benc), std::size(metainfo_benc));
    });
    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));
}

TEST_F(TorrentMagnetTest, infoDictThatIsNotCanonicalKeepsItsHash)
{
    // "name" is out of order, so re-encoding this dict would change its hash
    static auto constexpr InfoDict = "d4:name1:a6:lengthi1e12:piece lengthi16384e6:pieces20:xxxxxxxxxxxxxxxxxxxxe"sv;
    static auto constexpr Size = static_cast<int64_t>(std::size(InfoDict));
    auto const info_hash = tr_sha1::digest(InfoDict);

    // the tracker is saved in the torrent file too, ahead of the info dict
    auto const magnet_link = fmt::format(
        "magnet:?xt=urn:btih:{}&tr=https%3A%2F%2Fexample.com%2Fannounce",
        tr_sha1_string{ info_hash }.sv());
    auto builder = tr_torrent_builder{ session_ };
    EXPECT_TRUE(builder.set_metainfo_from_magnet_link(magnet_link));
    builder.set_paused(true);
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(Size, tr_time()));
        tor->set_metadata_piece(Size, 0, std::data(InfoDict), std::size(InfoDict));
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));
    EXPECT_EQ(info_hash, tor->info_hash());
    expectContents(tor->torrent_file(), fmt::format("d8:announce28:https://example.com/announce4:info{}e", InfoDict));

    // other peers are sent the dict as it arrived
    EXPECT_EQ(InfoDict, getMetadata(*tor));
}

TEST_F(TorrentMagnetTest, sourceIsSavedAfterTheInfoDict)
{
    static auto constexpr InfoDict = "d6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:xxxxxxxxxxxxxxxxxxxxe"sv;
    static auto constexpr Size = static_cast<int64_t>(std::size(InfoDict));

    // "source" sorts after "info".
    // A magnet link has no field for it.
    // The parser reads one from a Transmission 3.00-style magnet file.
    auto const info_hash = tr_sha1::digest(InfoDict);
    auto const magnet_file = fmt::format(
        "d11:magnet-infod9:info_hash20:{}e6:source3:fooe",
        std::string_view{ reinterpret_cast<char const*>(std::data(info_hash)), std::size(info_hash) });
    auto builder = tr_torrent_builder{ session_ };
    EXPECT_TRUE(builder.set_metainfo(magnet_file));
    builder.set_paused(true);
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(Size, tr_time()));
        tor->set_metadata_piece(Size, 0, std::data(InfoDict), std::size(InfoDict));
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));
    expectContents(tor->torrent_file(), fmt::format("d4:info{}6:source3:fooe", InfoDict));
}

TEST_F(TorrentMagnetTest, keepsWebseeds)
{
    static auto constexpr InfoDict = "d6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:xxxxxxxxxxxxxxxxxxxxe"sv;
    static auto constexpr Size = static_cast<int64_t>(std::size(InfoDict));

    auto builder = tr_torrent_builder{ session_ };
    EXPECT_TRUE(builder.set_metainfo_from_magnet_link(
        fmt::format(
            "magnet:?xt=urn:btih:{}&ws=https%3A%2F%2Fexample.com%2Fa",
            tr_sha1_string{ tr_sha1::digest(InfoDict) }.sv())));
    builder.set_paused(true);
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(Size, tr_time()));
        tor->set_metadata_piece(Size, 0, std::data(InfoDict), std::size(InfoDict));
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));
    ASSERT_EQ(1U, tor->webseed_count());
    EXPECT_EQ("https://example.com/a"sv, tor->webseed(0));
    expectContents(tor->torrent_file(), fmt::format("d4:info{}8:url-listl21:https://example.com/aee", InfoDict));
}

TEST_F(TorrentMagnetTest, bytesAfterTheInfoDictAreRefused)
{
    // a whole info dict, then what would parse as the torrent file's next entry
    static auto constexpr Metadata = "d6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:xxxxxxxxxxxxxxxxxxxxe3:foo3:bar"sv;
    static auto constexpr Size = static_cast<int64_t>(std::size(Metadata));
    auto const info_hash = tr_sha1::digest(Metadata);

    auto builder = tr_torrent_builder{ session_ };
    EXPECT_TRUE(builder.set_metainfo_from_magnet_link(tr_sha1_string{ info_hash }.sv()));
    builder.set_paused(true);
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(Size, tr_time()));
        tor->set_metadata_piece(Size, 0, std::data(Metadata), std::size(Metadata));
    });

    // the download is dropped and the torrent keeps the hash it was added with
    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->get_metadata_percent().total() == 0U; }, 5000));
    EXPECT_FALSE(tor->has_metainfo());
    EXPECT_EQ(info_hash, tor->info_hash());
    EXPECT_FALSE(tr_sys_path_exists(tor->torrent_file()));
}

TEST_F(TorrentMagnetTest, infoDictElsewhereInTheFileIsRefused)
{
    // the torrent file's "info" entry gets the string "abc".
    // A second "info" starts a dict that the metadata doesn't finish.
    static auto constexpr Metadata = "3:abc4:infod6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:xxxxxxxxxx"sv;
    static auto constexpr Size = static_cast<int64_t>(std::size(Metadata));

    // `6:source1:` supplies the last 10 bytes of "pieces", and the source, "e", ends the dict.
    // That dict is as long as the metadata but starts 11 bytes into it.
    auto const info_hash = tr_sha1::digest(Metadata);
    auto const magnet_file = fmt::format(
        "d11:magnet-infod9:info_hash20:{}e6:source1:ee",
        std::string_view{ reinterpret_cast<char const*>(std::data(info_hash)), std::size(info_hash) });
    auto builder = tr_torrent_builder{ session_ };
    EXPECT_TRUE(builder.set_metainfo(magnet_file));
    builder.set_paused(true);
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        EXPECT_EQ(0, tor->get_next_metadata_request(Size, tr_time()));
        tor->set_metadata_piece(Size, 0, std::data(Metadata), std::size(Metadata));
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->get_metadata_percent().total() == 0U; }, 5000));
    EXPECT_FALSE(tor->has_metainfo());
    EXPECT_FALSE(tr_sys_path_exists(tor->torrent_file()));
}

TEST_F(TorrentMagnetTest, unaskedSizeIsForgotten)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const data = std::string(MetadataPieceSize, 'x');
    static auto constexpr Abandoned = int64_t{ MetadataPieceSize } * 2;
    static auto constexpr Fetched = int64_t{ MetadataPieceSize } * 3;

    blockingRunInSessionThread([&] {
        auto const now = tr_time();
        EXPECT_EQ(0, tor->get_next_metadata_request(Abandoned, now));
        tor->set_metadata_piece(Abandoned, 0, std::data(data), std::size(data));
        EXPECT_EQ(0, tor->get_next_metadata_request(Fetched, now));
        EXPECT_EQ(static_cast<uint64_t>(Abandoned), tor->get_metadata_percent().total());

        // a minute later, only `Fetched` is still being asked for
        EXPECT_EQ(1, tor->get_next_metadata_request(Fetched, now + 60));
        EXPECT_EQ(static_cast<uint64_t>(Fetched), tor->get_metadata_percent().total());
        EXPECT_EQ(0U, tor->get_metadata_percent().have());
    });
}

TEST_F(TorrentMagnetTest, sizesShareOneMemoryLimit)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);

    auto const data = std::string(MetadataPieceSize, 'x');
    static auto constexpr Biggest = int64_t{ tr_metadata_download::MaxMetadataSize };
    static auto constexpr Small = int64_t{ MetadataPieceSize } * 3;

    blockingRunInSessionThread([&] {
        auto const now = tr_time();
        EXPECT_EQ(0, tor->get_next_metadata_request(Biggest, now));
        EXPECT_EQ(0, tor->get_next_metadata_request(Small, now));

        // all but the last piece of the biggest size, then a piece of another size: exactly the limit
        for (auto piece = int64_t{}; piece < (Biggest / MetadataPieceSize) - 1; ++piece) {
            tor->set_metadata_piece(Biggest, piece, std::data(data), std::size(data));
        }
        tor->set_metadata_piece(Small, 0, std::data(data), std::size(data));
        EXPECT_EQ(static_cast<uint64_t>(Biggest), tor->get_metadata_percent().total());

        // one more piece is over the limit, so the other size is dropped
        tor->set_metadata_piece(Small, 1, std::data(data), std::size(data));
        EXPECT_EQ(static_cast<uint64_t>(Small), tor->get_metadata_percent().total());
        EXPECT_EQ(uint64_t{ MetadataPieceSize } * 2U, tor->get_metadata_percent().have());
    });
}

TEST_F(TorrentMagnetTest, metadataHaveCountsReceivedBytes)
{
    static auto constexpr LastPieceSize = size_t{ 100U };
    static auto constexpr Size = MetadataPieceSize + LastPieceSize;

    auto download = tr_metadata_download{ "test", Size };
    EXPECT_EQ(download.get_metadata_size(), Size);
    EXPECT_EQ(download.get_metadata_have(), 0U);

    auto const first = std::vector<char>(MetadataPieceSize, 'a');
    auto const last = std::vector<char>(LastPieceSize, 'b');
    EXPECT_FALSE(download.set_metadata_piece(1, std::data(last), std::size(last)));
    EXPECT_EQ(download.get_metadata_have(), LastPieceSize);

    EXPECT_TRUE(download.set_metadata_piece(0, std::data(first), std::size(first)));
    EXPECT_EQ(download.get_metadata_have(), Size);

    // pieces are joined in order, not arrival order
    auto expected = first;
    expected.insert(std::end(expected), std::begin(last), std::end(last));
    EXPECT_EQ(expected, download.get_metadata());
}

TEST_F(TorrentMagnetTest, setMetainfoFromFileLoadsMissingPieceHashes)
{
    auto const hash = std::string(std::tuple_size_v<tr_sha1_digest_t>, 'h');
    auto const benc = fmt::format("d4:infod6:lengthi1e4:name1:a12:piece lengthi16384e6:pieces20:{:s}ee", hash);
    auto const torrent_path = tr_pathbuf{ sandboxDir(), "/source.torrent"sv };
    createFileWithContents(torrent_path, benc);

    auto tm = tr_torrent_metainfo{};
    ASSERT_TRUE(tm.parse_torrent_file(torrent_path));
    ASSERT_EQ(nullptr, tm.piece_hashes());

    auto builder = tr_torrent_builder{ session_ };
    ASSERT_TRUE(builder.set_metainfo_from_magnet_link(tm.info_hash_string().sv()));
    builder.set_paused(true);
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    EXPECT_TRUE(tr_torrentSetMetainfoFromFile(tor, &tm, torrent_path.c_str()));
    EXPECT_TRUE(tor->has_metainfo());
    ASSERT_NE(nullptr, tor->metainfo().piece_hashes());
    EXPECT_EQ(1U, std::size(*tor->metainfo().piece_hashes()));
}

} // namespace tr::test
