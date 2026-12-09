// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/rpc-whitelist.h"

#include <algorithm>
#include <cstddef> // size_t
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "libtransmission/string-utils.h"

using namespace std::string_view_literals;

namespace tr::app
{
namespace
{
auto constexpr Separators = ",;"sv;
} // namespace

std::vector<std::string> rpc_whitelist_entries(std::string_view whitelist)
{
    auto entries = std::vector<std::string>{};
    for (auto entry = std::string_view{}; tr_strv_sep(&whitelist, &entry, Separators);) {
        if (entry = tr_strv_strip(entry); !std::empty(entry)) {
            entries.emplace_back(entry);
        }
    }

    return entries;
}

std::string rpc_whitelist_text(std::span<std::string const> const entries)
{
    return fmt::format("{}", fmt::join(entries, ","));
}

bool set_rpc_whitelist_entry(std::vector<std::string>& entries, size_t const index, std::string_view entry)
{
    entry = tr_strv_strip(entry);
    if (index >= std::size(entries) || std::empty(entry) || entry.find_first_of(Separators) != std::string_view::npos) {
        return false;
    }

    for (size_t i = 0; i < std::size(entries); ++i) {
        if (i != index && entries[i] == entry) {
            return false;
        }
    }

    entries[index] = entry;
    return true;
}

} // namespace tr::app
