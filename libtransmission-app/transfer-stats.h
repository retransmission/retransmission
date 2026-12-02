// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <cstddef> // size_t
#include <cstdint> // uint8_t

#include "libtransmission/types.h" // tr_session_stats
#include "libtransmission/values.h"

#include "libtransmission-app/display-modes.h"

namespace tr::app
{

class TorrentList;

// Every torrent's speeds added up, and how many peers they come from.
struct TransferStats {
    tr::Values::Speed speed_down;
    tr::Values::Speed speed_up;
    size_t peers_sending = 0; // peers and webseeds that we download from
    size_t peers_receiving = 0; // peers that we upload to

    // The download speed shows while anything downloads.
    [[nodiscard]] constexpr bool shows_speed_down() const noexcept
    {
        return peers_sending != 0U;
    }

    // The upload speed shows while anything downloads or uploads.
    [[nodiscard]] constexpr bool shows_speed_up() const noexcept
    {
        return peers_sending != 0U || peers_receiving != 0U;
    }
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

    if (stats.shows_speed_down()) {
        return TrayTip::Speeds;
    }

    return stats.shows_speed_up() ? TrayTip::SpeedUp : TrayTip::Idle;
}

// For each speed unit, from B/s to TB/s, the speed whose `to_string()` is widest, up to 999.9 TB/s.
// A client sizes its statusbar speed labels to fit the widest of these texts, so the labels keep their width as speeds change.
[[nodiscard]] std::array<tr::Values::Speed, 5U> speed_width_samples() noexcept;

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
