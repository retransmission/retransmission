// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/limit-menu.h"

#include <cstddef> // size_t
#include <iterator> // std::size()
#include <string>
#include <vector>

#include "libtransmission/values.h"

#include "libtransmission-app/option-ranges.h"
#include "libtransmission-app/prefs.h"

namespace tr::app
{
namespace
{

using Speed = Values::Speed;

[[nodiscard]] Speed stock_speed(int const kbyps)
{
    return Speed{ kbyps, Speed::Units::KByps };
}

[[nodiscard]] std::string ratio_text(double const ratio)
{
    return Values::Ratio::from_double(ratio).to_string();
}

} // namespace

std::string LimitMenu::limit_text(Prefs const& prefs) const
{
    if (kind_ == Kind::Speed) {
        return prefs.get<Speed>(limit_key_).to_string();
    }

    return ratio_text(prefs.get<double>(limit_key_));
}

bool LimitMenu::is_limited(Prefs const& prefs) const
{
    return prefs.get<bool>(limited_key_);
}

void LimitMenu::set_limited(Prefs& prefs, bool const limited) const
{
    prefs.set(limited_key_, limited);
}

std::vector<std::string> LimitMenu::stock_texts() const
{
    auto texts = std::vector<std::string>{};

    if (kind_ == Kind::Speed) {
        for (auto const kbyps : StockSpeedLimits) {
            texts.emplace_back(stock_speed(kbyps).to_string());
        }
    } else {
        for (auto const ratio : StockSeedRatioLimits) {
            texts.emplace_back(ratio_text(ratio));
        }
    }

    return texts;
}

void LimitMenu::choose_stock(Prefs& prefs, size_t const index) const
{
    if (kind_ == Kind::Speed) {
        if (index >= std::size(StockSpeedLimits)) {
            return;
        }

        prefs.set(limit_key_, stock_speed(StockSpeedLimits[index]));
    } else {
        if (index >= std::size(StockSeedRatioLimits)) {
            return;
        }

        prefs.set(limit_key_, StockSeedRatioLimits[index]);
    }

    prefs.set(limited_key_, true);
}

} // namespace tr::app
