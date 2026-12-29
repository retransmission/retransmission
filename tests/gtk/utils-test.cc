// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <giomm/file.h>
#include <giomm/init.h>

#include <glibmm/init.h>

#include <gtest/gtest.h>

#include <libtransmission/magnet-metainfo.h>

#include "Utils.h"

#include "test-fixtures.h"

using namespace std::literals;

namespace
{

class GtkUtilsTest : public GtkTest
{
protected:
    void SetUp() override
    {
        GtkTest::SetUp();
        Glib::init();
        Gio::init();
    }
};

TEST_F(GtkUtilsTest, addKeyNamesALocalFileByItsPath)
{
    EXPECT_EQ("/some/dir/a.torrent"sv, gtr_add_key(Gio::File::create_for_path("/some/dir/a.torrent")));
    EXPECT_EQ("/some/dir/a.torrent"sv, gtr_add_key(Gio::File::create_for_uri("file:///some/dir/a.torrent")));
}

TEST_F(GtkUtilsTest, addKeyNamesAUrlByItself)
{
    EXPECT_EQ("https://example.com/a.torrent"sv, gtr_add_key(Gio::File::create_for_uri("https://example.com/a.torrent")));
}

// How a `Gio::File` spells a magnet link depends on the GVfs backend that made it.
TEST_F(GtkUtilsTest, addKeyReturnsAMagnetLinkThatStillParses)
{
    static auto constexpr Link = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=name"sv;

    auto expected = tr_magnet_metainfo{};
    ASSERT_TRUE(expected.parseMagnet(Link));

    auto actual = tr_magnet_metainfo{};
    EXPECT_TRUE(actual.parseMagnet(gtr_add_key(Gio::File::create_for_commandline_arg(std::string{ Link }))));
    EXPECT_EQ(expected.info_hash(), actual.info_hash());
    EXPECT_EQ(expected.name(), actual.name());
}

TEST_F(GtkUtilsTest, spinParseNumberReadsANumber)
{
    EXPECT_EQ(std::optional{ 42.0 }, gtr_spin_parse_number("42"));
    EXPECT_EQ(std::optional{ -3.0 }, gtr_spin_parse_number("-3"));
    EXPECT_EQ(std::optional{ 1.5 }, gtr_spin_parse_number("1.5"));
    EXPECT_EQ(std::optional{ 7.0 }, gtr_spin_parse_number(" 7 "));
}

TEST_F(GtkUtilsTest, spinParseNumberReadsTheLocalesDigits)
{
    EXPECT_EQ(std::optional{ 42.0 }, gtr_spin_parse_number("\u0664\u0662")); // Arabic-Indic "42"
    EXPECT_EQ(std::optional{ -42.0 }, gtr_spin_parse_number("-\u0664\u0662"));
}

TEST_F(GtkUtilsTest, spinParseNumberRejectsTextThatIsNotANumber)
{
    auto huge_arabic = Glib::ustring{};
    for (auto i = 0; i < 320; ++i) {
        huge_arabic += "\u0669"; // Arabic-Indic '9'
    }
    EXPECT_FALSE(gtr_spin_parse_number(huge_arabic).has_value());
    EXPECT_FALSE(gtr_spin_parse_number("-" + huge_arabic).has_value());

    for (auto const* const text : { "", " ", "-", "abc", "3o", "1.5x", "\u0664x", "inf", "nan" }) {
        EXPECT_FALSE(gtr_spin_parse_number(text).has_value()) << text;
    }
}

TEST_F(GtkUtilsTest, openFileIgnoresEmptyAndRelativePaths)
{
    EXPECT_NO_THROW(gtr_open_file(""));

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*relative/path.torrent*");
    EXPECT_NO_THROW(gtr_open_file("relative/path.torrent"));
    g_test_assert_expected_messages();
}

TEST_F(GtkUtilsTest, formatLocalTimeRejectsOutOfRangeTimestamp)
{
    EXPECT_FALSE(gtr_format_local_time(INT64_MIN, "%c").has_value());
    EXPECT_FALSE(gtr_format_local_time(INT64_MAX, "%c").has_value());
    EXPECT_TRUE(gtr_format_local_time(1'700'000'000, "%Y").has_value());
}

} // namespace
