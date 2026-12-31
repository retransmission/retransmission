// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include <libtransmission/log.h>
#include <libtransmission/types.h>

using namespace std::literals;

TEST(LogTest, unqueuedMessageKeepsTextAfterNul)
{
    auto const old_level = tr_logGetLevel();
    tr_logSetLevel(TR_LOG_INFO);
    tr_logSetQueueEnabled(false);

    testing::internal::CaptureStdout();
    tr_logAddMessage(__FILE__, __LINE__, TR_LOG_INFO, "before\0after"s, "name"sv);
    auto const out = testing::internal::GetCapturedStdout();

    tr_logSetLevel(old_level);

    EXPECT_TRUE(out.ends_with("] name: before\0after\n"sv)) << out;
}
