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

// The `rpc_whitelist` setting's entries, as libtransmission reads them: split on ',' and ';',
// each without its surrounding whitespace, and the empty ones skipped.
[[nodiscard]] std::vector<std::string> rpc_whitelist_entries(std::string_view whitelist);

// `entries` as the `rpc_whitelist` setting holds them
[[nodiscard]] std::string rpc_whitelist_text(std::span<std::string const> entries);

// Sets `entries[index]` to `entry` without its surrounding whitespace, e.g. after the user
// edits a list's row. Returns false and changes nothing for an entry that is empty, holds
// a separator, or is already elsewhere in the list.
[[nodiscard]] bool set_rpc_whitelist_entry(std::vector<std::string>& entries, size_t index, std::string_view entry);

} // namespace tr::app
