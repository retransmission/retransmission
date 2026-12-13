// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/units.h"

#include <array>
#include <string>

#include "libtransmission/values.h"

namespace tr::app
{
namespace
{

using tr::Values::Config;

template<typename UnitsEnum>
[[nodiscard]] Config::Units<UnitsEnum> make_units(Config::Base const base, std::array<std::string, 5U> const& names)
{
    return { base, names[0], names[1], names[2], names[3], names[4] };
}

} // namespace

void set_units(UnitNames const& names)
{
    Config::speed = make_units<tr::Values::SpeedUnits>(Config::Base::Kilo, names.speed);
    Config::memory = make_units<tr::Values::MemoryUnits>(Config::Base::Kibi, names.memory);
    Config::storage = make_units<tr::Values::StorageUnits>(Config::Base::Kilo, names.storage);
    Config::ratio = { .none = names.ratio_none, .infinity = "\xE2\x88\x9E" };
}

} // namespace tr::app
