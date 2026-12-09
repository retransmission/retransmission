// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <string>
#include <string_view>

namespace tr::app
{

// should be called once when starting the app
void init();

// The user guide's URL for this version, or for `page` in it, e.g. "html/preferences.html"
[[nodiscard]] std::string help_url(std::string_view page = {});

} // namespace tr::app
