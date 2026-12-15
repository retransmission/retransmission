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

// A statusbar limit menu: an off item ("Unlimited", "Seed Forever"), an on item that keeps
// the current limit, and stock items that set it and turn it on.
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

    [[nodiscard]] std::string limit_text(Prefs const& prefs) const;

    [[nodiscard]] bool is_limited(Prefs const& prefs) const;

    void set_limited(Prefs& prefs, bool limited) const;

    // the stock items' text, in ascending order of their limits
    [[nodiscard]] std::vector<std::string> stock_texts() const;

    // ignores a bad `index`; sets the limit before turning it on, so the old value never applies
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
