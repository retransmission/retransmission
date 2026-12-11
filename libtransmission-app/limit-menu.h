// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint> // uint8_t
#include <string>
#include <vector>

#include "libtransmission/quark.h"

namespace tr::app
{

class Prefs;

// A statusbar menu for one of the session's limits. Its items:
// - the off item ("Unlimited", "Seed Forever") turns the limit off;
// - the on item shows the current limit, and turns it on, keeping that value;
// - each stock item sets the limit to its stock value and turns it on.
// When the menu opens, the off or on item is checked, as `is_limited()` says.
class LimitMenu
{
public:
    enum class Kind : uint8_t {
        Speed,
        SeedRatio,
    };

    constexpr LimitMenu(Kind const kind, tr_quark const limit_key, tr_quark const limited_key) noexcept
        : kind_{ kind }
        , limit_key_{ limit_key }
        , limited_key_{ limited_key }
    {
    }

    // the current limit's text, for the on item
    [[nodiscard]] std::string limit_text(Prefs const& prefs) const;

    [[nodiscard]] bool is_limited(Prefs const& prefs) const;

    // for the off and on items
    void set_limited(Prefs& prefs, bool limited) const;

    // the stock items' text, in ascending order of their limits
    [[nodiscard]] std::vector<std::string> stock_texts() const;

    // For the stock item at `index` in `stock_texts()`; ignores any other index.
    // The limit changes before it turns on, so turning it on never applies the old value.
    void choose_stock(Prefs& prefs, size_t index) const;

private:
    Kind kind_;
    tr_quark limit_key_;
    tr_quark limited_key_;
};

inline constexpr auto DownloadSpeedLimitMenu = LimitMenu{ LimitMenu::Kind::Speed,
                                                          TR_KEY_speed_limit_down,
                                                          TR_KEY_speed_limit_down_enabled };
inline constexpr auto UploadSpeedLimitMenu = LimitMenu{ LimitMenu::Kind::Speed,
                                                        TR_KEY_speed_limit_up,
                                                        TR_KEY_speed_limit_up_enabled };
inline constexpr auto SeedRatioLimitMenu = LimitMenu{ LimitMenu::Kind::SeedRatio,
                                                      TR_KEY_seed_ratio_limit,
                                                      TR_KEY_seed_ratio_limited };

} // namespace tr::app
