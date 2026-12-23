// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstddef> // size_t
#include <string>
#include <string_view>

#include <libtransmission/quark.h>
#include <libtransmission/shared-string.h>

#include "test-fixtures.h"

using QuarkTest = ::tr::test::TransmissionTest;
using namespace std::literals;

TEST_F(QuarkTest, allPredefinedKeysCanBeLookedUp)
{
    for (size_t i = 0; i < TR_N_KEYS; ++i) {
        auto const str = tr_quark_get_string_view(i);
        auto const q = tr_quark_lookup(str);
        ASSERT_TRUE(q.has_value());
        EXPECT_EQ(i, *q);
    }
}

TEST_F(QuarkTest, predefinedKeysSharePooledStrings)
{
    EXPECT_TRUE(tr_quark_get_shared_string(TR_KEY_NONE).empty());
    EXPECT_EQ(""sv, tr_quark_get_shared_string(TR_KEY_NONE).sv());

    for (size_t i = 0; i < TR_N_KEYS; ++i) {
        auto const sv = tr_quark_get_string_view(i);
        auto const& cached = tr_quark_get_shared_string(i);
        EXPECT_EQ(&cached, &tr_quark_get_shared_string(i));
        EXPECT_EQ(sv, cached.sv());

        auto const fresh = tr::shared_string{ sv };
        EXPECT_EQ(cached, fresh);
        if (i != TR_KEY_NONE) {
            EXPECT_FALSE(cached.empty());
            EXPECT_EQ(std::data(cached.sv()), std::data(fresh.sv()));
        }
    }
}

TEST_F(QuarkTest, unknownStringsAreNotFound)
{
    EXPECT_FALSE(tr_quark_lookup("this string is not a predefined quark"sv).has_value());
    EXPECT_FALSE(tr_quark_lookup("announce\0extra"sv).has_value());
}
