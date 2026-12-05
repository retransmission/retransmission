// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint> // uint8_t
#include <string>
#include <vector>

#include "libtransmission/types.h" // tr_session_stats
#include "libtransmission/values.h"

#include "libtransmission-app/display-modes.h"

namespace tr::app
{

class TorrentList;

// Every torrent's speeds added up, and whether any torrent shows them.
struct TransferStats {
    tr::Values::Speed speed_down;
    tr::Values::Speed speed_up;
    bool shows_speed_down = false; // whether any torrent `shows_speed_down()`
    bool shows_speed_up = false; // whether any torrent `shows_speed_up()`
};

[[nodiscard]] TransferStats transfer_stats(TorrentList const& torrents);

// What a tray icon's tooltip says. Each client maps it to its own text.
enum class TrayTip : uint8_t {
    NetworkError, // the session's last reply was a network error
    Speeds, // `speed_down` and `speed_up`
    SpeedUp, // `speed_up` alone
    Idle,
};

// The speeds show as they do in the statusbar.
[[nodiscard]] constexpr TrayTip tray_tip(TransferStats const& stats, bool const network_error) noexcept
{
    if (network_error) {
        return TrayTip::NetworkError;
    }

    if (stats.shows_speed_down) {
        return TrayTip::Speeds;
    }

    return stats.shows_speed_up ? TrayTip::SpeedUp : TrayTip::Idle;
}

// A speed and its direction's arrow, as the statusbar, the tray and torrent rows show it, e.g. "5.20 MB/s ▾".
// The arrows are symbols, not words, so the text needs no translation.
[[nodiscard]] std::string speed_down_text(tr::Values::Speed speed);
[[nodiscard]] std::string speed_up_text(tr::Values::Speed speed);

// Both speeds, download first, e.g. "5.20 MB/s ▾   1.10 MB/s ▴".
[[nodiscard]] std::string speeds_text(tr::Values::Speed down, tr::Values::Speed up);

// For each speed unit, from B/s to TB/s, the widest `speed_down_text()` and the widest `speed_up_text()`, up to 999.9 TB/s.
// A client sizes both statusbar speed labels to fit the widest of these texts, so the labels keep their width as speeds change.
[[nodiscard]] std::vector<std::string> speed_label_width_samples();

// What the statusbar's statistics label shows in one `StatsMode`.
// Each client maps `phrase` to its own sentence, filled from the fields that phrase names.
struct StatusbarStats {
    enum class Phrase : uint8_t {
        Ratio, // `ratio`
        Transfer, // `downloaded` and `uploaded`
    };

    Phrase phrase = {};
    tr::Values::Ratio ratio;
    tr::Values::Storage downloaded;
    tr::Values::Storage uploaded;

    [[nodiscard]] constexpr bool operator==(StatusbarStats const&) const noexcept = default;
};

// From `session` in the Session modes, from `cumulative` in the Total ones.
[[nodiscard]] StatusbarStats statusbar_stats(
    StatsMode mode,
    tr_session_stats const& session,
    tr_session_stats const& cumulative) noexcept;

} // namespace tr::app
