// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <gtest/gtest.h>

#include <libtransmission/values.h>

#include "libtransmission-app/units.h"

using tr::Values::Config;
using tr::Values::Memory;
using tr::Values::Ratio;
using tr::Values::Speed;
using tr::Values::Storage;

namespace
{

// puts back the tables that `set_units()` replaces
class AppUnitsTest : public ::testing::Test
{
protected:
    void TearDown() override
    {
        Config::speed = speed_;
        Config::memory = memory_;
        Config::storage = storage_;
        Config::ratio = ratio_;
    }

private:
    Config::Units<tr::Values::SpeedUnits> speed_ = Config::speed;
    Config::Units<tr::Values::MemoryUnits> memory_ = Config::memory;
    Config::Units<tr::Values::StorageUnits> storage_ = Config::storage;
    Config::RatioStrings ratio_ = Config::ratio;
};

} // namespace

TEST_F(AppUnitsTest, setUnitsNamesEveryUnit)
{
    tr::app::set_units(
        {
            .speed = { "o/s", "ko/s", "Mo/s", "Go/s", "To/s" },
            .memory = { "o", "Kio", "Mio", "Gio", "Tio" },
            .storage = { "o", "ko", "Mo", "Go", "To" },
            .ratio_none = "Aucun",
        });

    EXPECT_EQ("1.50 ko/s", (Speed{ 1'500U, Speed::Units::Byps }.to_string()));
    EXPECT_EQ("2 To/s", (Speed{ 2U, Speed::Units::TByps }.to_string()));
    EXPECT_EQ("1.50 Kio", (Memory{ 1'536U, Memory::Units::Bytes }.to_string()));
    EXPECT_EQ("2 Tio", (Memory{ 2U, Memory::Units::TBytes }.to_string()));
    EXPECT_EQ("1.50 ko", (Storage{ 1'500U, Storage::Units::Bytes }.to_string()));
    EXPECT_EQ("2 To", (Storage{ 2U, Storage::Units::TBytes }.to_string()));
    EXPECT_EQ("Aucun", Ratio{}.to_string());
}

TEST_F(AppUnitsTest, setUnitsPicksTheBases)
{
    tr::app::set_units(
        {
            .speed = { "B/s", "kB/s", "MB/s", "GB/s", "TB/s" },
            .memory = { "B", "KiB", "MiB", "GiB", "TiB" },
            .storage = { "B", "kB", "MB", "GB", "TB" },
            .ratio_none = "None",
        });

    EXPECT_EQ(1'000U, (Speed{ 1U, Speed::Units::KByps }.base_quantity()));
    EXPECT_EQ(1'024U, (Memory{ 1U, Memory::Units::KBytes }.base_quantity()));
    EXPECT_EQ(1'000U, (Storage{ 1U, Storage::Units::KBytes }.base_quantity()));
    EXPECT_EQ("\xE2\x88\x9E", (Ratio{ 1U, 0U }.to_string()));
}
