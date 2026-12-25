// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <vector>

#include <sigslot/signal.hpp>

#include <libtransmission/quark.h>

#include "libtransmission-app/prefs.h"

// A concrete `tr::app::Prefs` that records the keys its change signal reports,
// so tests can assert exactly when (and whether) change notifications fire.
class TestPrefs final : public tr::app::Prefs
{
public:
    using tr::app::Prefs::Prefs;

    [[nodiscard]] std::vector<tr_quark> const& changed_keys() const noexcept
    {
        return changed_keys_;
    }

    void clear_changed() noexcept
    {
        changed_keys_.clear();
    }

private:
    std::vector<tr_quark> changed_keys_;
    sigslot::scoped_connection changed_connection_ = observe_changes(
        [this](tr_quark const key) { changed_keys_.push_back(key); });
};
