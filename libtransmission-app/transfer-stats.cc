// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/transfer-stats.h"

#include <array>
#include <iterator> // std::size()
#include <string>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/quark.h"
#include "libtransmission/types.h" // tr_session_stats
#include "libtransmission/values.h"

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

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

TorrentFieldSet transfer_stats_fields() noexcept
{
    return Torrent::shows_speed_fields() | Torrent::fields<TR_KEY_rate_download, TR_KEY_rate_upload>();
}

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

std::string speed_down_text(Speed const speed)
{
    return fmt::format("{:s} ▾", speed.to_string());
}

std::string speed_up_text(Speed const speed)
{
    return fmt::format("{:s} ▴", speed.to_string());
}

std::string speeds_text(Speed const down, Speed const up)
{
    return fmt::format("{:s}   {:s}", speed_down_text(down), speed_up_text(up));
}

std::vector<std::string> speed_label_width_samples()
{
    // up to 999.9 TB/s, each unit above bytes shows at most four digits and a point, as in "999.9";
    // bytes show whole, as in "999"
    auto constexpr Widest = 999.9;
    auto constexpr AllUnits = std::array{ Speed::Units::Byps,
                                          Speed::Units::KByps,
                                          Speed::Units::MByps,
                                          Speed::Units::GByps,
                                          Speed::Units::TByps };

    auto samples = std::vector<std::string>{};
    samples.reserve(std::size(AllUnits) * 2U);
    for (auto const units : AllUnits) {
        auto const speed = Speed{ Widest, units };
        samples.emplace_back(speed_down_text(speed));
        samples.emplace_back(speed_up_text(speed));
    }

    return samples;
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
