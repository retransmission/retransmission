// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "session-test-fixtures.h"

namespace app_session_test
{

AppSessionRpcTest::AppSessionRpcTest() = default;

AppSessionRpcTest::~AppSessionRpcTest() = default;

AppSessionLifecycleTest::AppSessionLifecycleTest()
    : SessionUnderTest<TestSession>{ sandbox_dir() }
{
}

AppSessionLifecycleTest::~AppSessionLifecycleTest() = default;

} // namespace app_session_test
