// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstdint> // uint64_t, uintptr_t
#include <random>

#include "libtransmission/siphash.h"

namespace tr
{

// Reads std::random_device instead of calling tr_rand_buffer(), which logs
// its failures: tr_log interns a tr::shared_string, whose pool gets its key
// here, so logging would re-enter this function.
siphash_key make_siphash_key() noexcept
{
    try {
        auto rd = std::random_device{};
        auto const draw = [&rd] {
            return (uint64_t{ rd() } << 32U) | rd();
        };
        return { .k0 = draw(), .k1 = draw() };
    } catch (...) {
        // With no entropy source, a guessable key is better than none.
        // Address-space randomization makes the function address vary.
        auto const now = std::chrono::steady_clock::now().time_since_epoch().count();
        return { .k0 = static_cast<uint64_t>(now), .k1 = reinterpret_cast<uintptr_t>(&make_siphash_key) };
    }
}

siphash_key process_siphash_key() noexcept
{
    static auto const key = make_siphash_key();
    return key;
}

} // namespace tr
