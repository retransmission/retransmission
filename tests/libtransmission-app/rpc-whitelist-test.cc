// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission-app/rpc-whitelist.h>

using namespace std::string_view_literals;
using tr::app::rpc_whitelist_entries;
using tr::app::rpc_whitelist_text;
using tr::app::set_rpc_whitelist_entry;
using Entries = std::vector<std::string>;

// as libtransmission's RPC server reads the setting
TEST(AppRpcWhitelistTest, splitsOnCommasAndSemicolonsAndSkipsBlanks)
{
    EXPECT_EQ((Entries{ "127.0.0.1", "::1", "192.168.*.*" }), rpc_whitelist_entries(" 127.0.0.1 ;::1,, \t,192.168.*.* "sv));
    EXPECT_EQ(Entries{}, rpc_whitelist_entries(""sv));
    EXPECT_EQ(Entries{}, rpc_whitelist_entries(" ; , "sv));
}

TEST(AppRpcWhitelistTest, joinsWithCommas)
{
    EXPECT_EQ("127.0.0.1,::1"sv, rpc_whitelist_text(Entries{ "127.0.0.1", "::1" }));
    EXPECT_EQ(""sv, rpc_whitelist_text(Entries{}));
}

TEST(AppRpcWhitelistTest, anEditedEntryIsStripped)
{
    auto entries = Entries{ "127.0.0.1", "" };
    EXPECT_TRUE(set_rpc_whitelist_entry(entries, 1U, " 10.0.0.* "sv));
    EXPECT_EQ((Entries{ "127.0.0.1", "10.0.0.*" }), entries);

    // an entry may be set to what it already holds
    EXPECT_TRUE(set_rpc_whitelist_entry(entries, 1U, "10.0.0.*"sv));
}

TEST(AppRpcWhitelistTest, anEmptyDuplicateOrSplittableEntryIsRefused)
{
    auto entries = Entries{ "127.0.0.1", "::1" };
    auto const before = entries;

    EXPECT_FALSE(set_rpc_whitelist_entry(entries, 1U, " "sv));
    EXPECT_FALSE(set_rpc_whitelist_entry(entries, 1U, "127.0.0.1"sv));
    EXPECT_FALSE(set_rpc_whitelist_entry(entries, 1U, "10.0.0.1,10.0.0.2"sv));
    EXPECT_FALSE(set_rpc_whitelist_entry(entries, 1U, "10.0.0.1;"sv));
    EXPECT_FALSE(set_rpc_whitelist_entry(entries, 2U, "10.0.0.1"sv));
    EXPECT_EQ(before, entries);
}
