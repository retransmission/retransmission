// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/mime-types.h>
#include <libtransmission/utils.h>

#include "test-fixtures.h"

using UtilsTest = ::tr::test::TransmissionTest;
using namespace std::literals;

TEST_F(UtilsTest, mimeTypes)
{
    EXPECT_EQ("audio/x-flac"sv, tr_get_mime_type_for_filename("music.flac"sv));
    EXPECT_EQ("audio/x-flac"sv, tr_get_mime_type_for_filename("music.FLAC"sv));
    EXPECT_EQ("video/x-msvideo"sv, tr_get_mime_type_for_filename(".avi"sv));
    EXPECT_EQ("video/x-msvideo"sv, tr_get_mime_type_for_filename("/path/to/FILENAME.AVI"sv));
    EXPECT_EQ("application/octet-stream"sv, tr_get_mime_type_for_filename("music.ajoijfeisfe"sv));

    // a digit sorts before an underscore
    EXPECT_EQ("application/x-authorware-bin"sv, tr_get_mime_type_for_filename("file.x32"sv));
    EXPECT_EQ("model/vnd.parasolid.transmit.binary"sv, tr_get_mime_type_for_filename("file.x_b"sv));
}

TEST_F(UtilsTest, suffixForMimeType)
{
    // most torrents' files are audio or video
    static auto constexpr Suffixes = std::array{
        "aac"sv, "avi"sv, "flac"sv, "m4a"sv, "m4v"sv, "mkv"sv,  "mov"sv,
        "mp3"sv, "mp4"sv, "mpeg"sv, "ogg"sv, "wav"sv, "webm"sv, "wmv"sv,
    };
    for (auto const suffix : Suffixes) {
        auto const filename = "file."s.append(suffix);
        EXPECT_EQ(suffix, tr_get_suffix_for_mime_type(tr_get_mime_type_for_filename(filename))) << filename;
    }

    EXPECT_EQ(""sv, tr_get_suffix_for_mime_type("application/x-no-such-type"sv));
}

TEST_F(UtilsTest, suffixForMimeTypeRoundTrips)
{
    for (auto const& [suffix, mime_type] : MimeTypeSuffixes) {
        auto const filename = "file."s.append(tr_get_suffix_for_mime_type(mime_type));
        EXPECT_EQ(mime_type, tr_get_mime_type_for_filename(filename)) << suffix;
    }
}
