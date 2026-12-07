// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/transfer-stats.h"

#include "libtransmission/types.h" // tr_session_stats
#include "libtransmission/values.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/torrent-list.h"

namespace tr::app
{
namespace
{

using Phrase = StatusbarStats::Phrase;
using tr::Values::Speed;
using tr::Values::Storage;

[[nodiscard]] StatusbarStats make_statusbar_stats(Phrase const phrase, tr_session_stats const& stats) noexcept
{
    return { .phrase = phrase,
             .ratio = stats.ratio,
             .downloaded = Storage{ stats.downloadedBytes, Storage::Units::Bytes },
             .uploaded = Storage{ stats.uploadedBytes, Storage::Units::Bytes } };
}

} // namespace

TransferStats transfer_stats(TorrentList const& torrents)
{
    auto stats = TransferStats{};

    for (auto const& tor : torrents.torrents()) {
        stats.speed_down += tor.download_speed();
        stats.speed_up += tor.upload_speed();
        stats.shows_speed_down = stats.shows_speed_down || tor.shows_speed_down();
        stats.shows_speed_up = stats.shows_speed_up || tor.shows_speed_up();
    }

    return stats;
}

std::array<Speed, 5U> speed_width_samples() noexcept
{
    // up to 999.9 TB/s, each unit above bytes shows at most four digits and a point, as in "999.9";
    // bytes show whole, as in "999"
    auto constexpr Widest = 999.9;

    return { Speed{ Widest, Speed::Units::Byps },
             Speed{ Widest, Speed::Units::KByps },
             Speed{ Widest, Speed::Units::MByps },
             Speed{ Widest, Speed::Units::GByps },
             Speed{ Widest, Speed::Units::TByps } };
}

StatusbarStats statusbar_stats(
    StatsMode const mode,
    tr_session_stats const& session,
    tr_session_stats const& cumulative) noexcept
{
    switch (mode) {
    case StatsMode::SessionRatio:
        return make_statusbar_stats(Phrase::Ratio, session);

    case StatsMode::SessionTransfer:
        return make_statusbar_stats(Phrase::Transfer, session);

    case StatsMode::TotalRatio:
        return make_statusbar_stats(Phrase::Ratio, cumulative);

    case StatsMode::TotalTransfer:
        return make_statusbar_stats(Phrase::Transfer, cumulative);
    }

    return statusbar_stats(DefaultStatsMode, session, cumulative);
}

} // namespace tr::app
