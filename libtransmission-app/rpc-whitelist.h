// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tr::app
{

// as libtransmission reads them: split on ',' and ';', trimmed, with empty ones skipped
[[nodiscard]] std::vector<std::string> rpc_whitelist_entries(std::string_view whitelist);

[[nodiscard]] std::string rpc_whitelist_text(std::span<std::string const> entries);

// trims `entry`; false, changing nothing, if it's empty, holds a separator, or is already elsewhere in the list
[[nodiscard]] bool set_rpc_whitelist_entry(std::vector<std::string>& entries, size_t index, std::string_view entry);

} // namespace tr::app
