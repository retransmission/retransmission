// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <limits>
#include <vector>

#include "libtransmission/tr-assert.h"

// An unordered list whose items each remember where they are in it,
// so that an item joins or leaves in constant time.
// `index` names the member where an item keeps its position in that list.

namespace tr
{
// The position of an item that is in no list.
inline constexpr auto NoListIndex = std::numeric_limits<size_t>::max();

template<typename T>
void indexed_list_add(std::vector<T*>& list, T& item, size_t T::* const index)
{
    if (item.*index == NoListIndex) {
        list.push_back(&item);
        item.*index = std::size(list) - 1U;
    }
}

// The last item fills the gap.
template<typename T>
void indexed_list_remove(std::vector<T*>& list, T& item, size_t T::* const index) noexcept
{
    auto const pos = item.*index;
    if (pos == NoListIndex) {
        return;
    }

    TR_ASSERT(pos < std::size(list));
    TR_ASSERT(list[pos] == &item);
    auto* const last = list.back();
    list[pos] = last;
    last->*index = pos;
    list.pop_back();
    item.*index = NoListIndex;
}

template<typename T>
void indexed_list_set(std::vector<T*>& list, T& item, size_t T::* const index, bool const want)
{
    if (want) {
        indexed_list_add(list, item, index);
    } else {
        indexed_list_remove(list, item, index);
    }
}
} // namespace tr
