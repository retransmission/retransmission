// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <string>
#include <string_view>

namespace tr::test
{

// The absolute path of the directory with the test assets.
// A function, because a macro would put this path in the object file of every test that uses it,
// and compiler caches could then not share those objects between source trees.
[[nodiscard]] char const* assetsDir() noexcept;

// The absolute path of the test asset `name`.
[[nodiscard]] std::string assetPath(std::string_view name);

} // namespace tr::test
