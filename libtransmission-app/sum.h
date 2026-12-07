// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <functional> // std::invoke()
#include <iterator> // std::indirect_result_t
#include <ranges>
#include <type_traits> // std::remove_cvref_t

namespace tr::app
{

// The total of what `getter` yields for each item in `items`, in the type
// `getter` returns. `items` holds pointers, as a selection of torrents does,
// and `getter` takes what they point to.
template<typename Items, typename Getter>
    requires std::ranges::input_range<Items const>
[[nodiscard]] constexpr auto sum(Items const& items, Getter const& getter)
{
    auto total = std::remove_cvref_t<std::indirect_result_t<Getter const&, std::ranges::range_value_t<Items const>>>{};
    for (auto const& item : items) {
        total += std::invoke(getter, *item);
    }
    return total;
}

} // namespace tr::app
