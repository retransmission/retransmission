// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/transmission.h>
#import "SessionSettings.h"

#include <gtest/gtest.h>

namespace
{
class SessionSettingsTest : public ::testing::Test
{
  protected:
    NSString* suite = NSUUID.UUID.UUIDString;
    NSUserDefaults* defaults = [[NSUserDefaults alloc] initWithSuiteName:suite];

    void SetUp() override
    {
        [defaults setObject:@"~/Downloads" forKey:@"DownloadFolder"];
        [defaults setObject:@"~/Incomplete" forKey:@"IncompleteDownloadFolder"];
        [defaults setObject:@"user" forKey:@"RPCUsername"];
        [defaults setObject:NSDate.date forKey:@"SpeedLimitAutoOnDate"];
        [defaults setObject:NSDate.date forKey:@"SpeedLimitAutoOffDate"];
    }

    void TearDown() override
    {
        [defaults removePersistentDomainForName:suite];
    }
};

TEST_F(SessionSettingsTest, ManualLimitsAndFixedPort)
{
    [defaults setBool:YES forKey:@"SpeedLimit"];
    [defaults setInteger:51413 forKey:@"BindPort"];
    auto const settings = sessionSettingsFromDefaults(defaults);
    EXPECT_EQ(true, settings.value_if<bool>(TR_KEY_alt_speed_enabled));
    EXPECT_EQ(51413, settings.value_if<int64_t>(TR_KEY_peer_port));
    EXPECT_EQ(std::string_view{ @"~/Downloads".stringByExpandingTildeInPath.UTF8String }, settings.value_if<std::string_view>(TR_KEY_download_dir));
}

TEST_F(SessionSettingsTest, ScheduledLimitsAndRandomPort)
{
    [defaults setBool:YES forKey:@"SpeedLimitAuto"];
    [defaults setBool:YES forKey:@"RandomPort"];
    [defaults setInteger:65536 forKey:@"BindPort"];
    auto const settings = sessionSettingsFromDefaults(defaults);
    EXPECT_FALSE(settings.contains(TR_KEY_alt_speed_enabled));
    EXPECT_FALSE(settings.contains(TR_KEY_peer_port));
    EXPECT_EQ(true, settings.value_if<bool>(TR_KEY_alt_speed_time_enabled));
    EXPECT_EQ(true, settings.value_if<bool>(TR_KEY_peer_port_random_on_start));
    auto const port = [defaults integerForKey:@"BindPort"];
    EXPECT_GE(port, 49152);
    EXPECT_LE(port, 65535);
}
} // namespace
