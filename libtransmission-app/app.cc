// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <string>
#include <string_view>

#include <fmt/format.h>

#include <libtransmission/macros.h> // TR_PROJ_URL_HELP
#include <libtransmission/utils.h> // tr_lib_init()
#include <libtransmission/version.h>

#include "libtransmission-app/app.h"

namespace tr::app
{
void init()
{
    tr_lib_init();
    tr_locale_set_global("");
}

std::string help_url(std::string_view const page)
{
    return fmt::format("{:s}/gtk/{:d}.{:d}x/{:s}", TR_PROJ_URL_HELP, MAJOR_VERSION, MINOR_VERSION / 10, page);
}
} // namespace tr::app
