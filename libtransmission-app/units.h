// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <string>

namespace tr::app
{

// The client's translated unit names, smallest unit first, for `set_units()`.
struct UnitNames {
    std::array<std::string, 5U> speed; // B/s, kB/s, MB/s, GB/s, TB/s
    std::array<std::string, 5U> memory; // B, KiB, MiB, GiB, TiB
    std::array<std::string, 5U> storage; // B, kB, MB, GB, TB
    std::string ratio_none; // the ratio of a session or torrent that has transferred nothing
};

// Sets the `tr::Values::Config` tables that sizes, speeds and ratios format with:
// decimal speed and storage, binary memory, the names in `names`, and "∞" for an infinite ratio.
// Call it once translations are loaded, before anything formats a value.
void set_units(UnitNames const& names);

} // namespace tr::app
