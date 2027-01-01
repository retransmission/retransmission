// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <string>
#include <string_view>

#include "test-assets.h"

namespace tr::test
{

char const* assetsDir() noexcept
{
    return LIBTRANSMISSION_TEST_ASSETS_DIR;
}

std::string assetPath(std::string_view const name)
{
    return std::string{ assetsDir() }.append("/").append(name);
}

} // namespace tr::test
