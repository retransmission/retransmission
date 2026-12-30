// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/tracker-status.h"

#include "libtransmission/string-utils.h" // tr_strv_strip()
#include "libtransmission/types.h" // tr_tracker_state

#include "libtransmission-app/duration.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{
namespace
{

using Phrase = TrackerStatusLine::Phrase;

void add_announce_lines(TrackerStat const& tracker, time_t const now, TrackerStatusLines& lines)
{
    // an inactive tracker shows its last announce only if it was an error,
    // which may be why nothing is scheduled; a success is stale, such as a
    // stopped torrent's, and a timeout's "will retry" contradicts the
    // "No updates scheduled" beside it
    auto const is_error = !tracker.last_announce_succeeded && !tracker.last_announce_timed_out;
    if (tracker.has_announced && (tracker.announce_state != TR_TRACKER_INACTIVE || is_error)) {
        if (tracker.last_announce_succeeded) {
            lines.push_back(
                { .phrase = Phrase::LastAnnounceGotPeers,
                  .seconds = seconds_between(tracker.last_announce_time, now),
                  .peer_count = tracker.last_announce_peer_count });
        } else if (tracker.last_announce_timed_out) {
            lines.push_back(
                { .phrase = Phrase::LastAnnounceTimedOut, .seconds = seconds_between(tracker.last_announce_time, now) });
        } else {
            lines.push_back(
                { .phrase = Phrase::LastAnnounceError,
                  .seconds = seconds_between(tracker.last_announce_time, now),
                  .message = tr_strv_strip(tracker.last_announce_result.sv()) });
        }
    }

    switch (tracker.announce_state) {
    case TR_TRACKER_INACTIVE:
        lines.push_back({ .phrase = Phrase::AnnounceInactive });
        break;

    case TR_TRACKER_WAITING:
        lines.push_back({ .phrase = Phrase::AnnounceWaiting, .seconds = seconds_between(now, tracker.next_announce_time) });
        break;

    case TR_TRACKER_QUEUED:
        lines.push_back({ .phrase = Phrase::AnnounceQueued });
        break;

    case TR_TRACKER_ACTIVE:
        lines.push_back(
            { .phrase = Phrase::AnnounceActive, .seconds = seconds_between(tracker.last_announce_start_time, now) });
        break;
    }
}

void add_scrape_lines(TrackerStat const& tracker, time_t const now, TrackerStatusLines& lines)
{
    if (tracker.has_scraped) {
        if (!tracker.last_scrape_succeeded) {
            lines.push_back(
                { .phrase = Phrase::LastScrapeError,
                  .seconds = seconds_between(tracker.last_scrape_time, now),
                  .message = tr_strv_strip(tracker.last_scrape_result.sv()) });
        } else if (tracker.seeder_count >= 0 && tracker.leecher_count >= 0) {
            lines.push_back(
                { .phrase = Phrase::LastScrapeGotCounts,
                  .seconds = seconds_between(tracker.last_scrape_time, now),
                  .seeder_count = tracker.seeder_count,
                  .leecher_count = tracker.leecher_count });
        } else {
            lines.push_back(
                { .phrase = Phrase::LastScrapeNoCounts, .seconds = seconds_between(tracker.last_scrape_time, now) });
        }
    }

    switch (tracker.scrape_state) {
    case TR_TRACKER_INACTIVE:
        break;

    case TR_TRACKER_WAITING:
        lines.push_back({ .phrase = Phrase::ScrapeWaiting, .seconds = seconds_between(now, tracker.next_scrape_time) });
        break;

    case TR_TRACKER_QUEUED:
        lines.push_back({ .phrase = Phrase::ScrapeQueued });
        break;

    case TR_TRACKER_ACTIVE:
        lines.push_back({ .phrase = Phrase::ScrapeActive, .seconds = seconds_between(tracker.last_scrape_start_time, now) });
        break;
    }
}

} // namespace

TrackerStatusLines tracker_status_lines(TrackerStat const& tracker, bool const with_scrape, time_t const now)
{
    auto lines = TrackerStatusLines{};

    if (tracker.is_backup) {
        return lines;
    }

    add_announce_lines(tracker, now, lines);

    if (with_scrape) {
        add_scrape_lines(tracker, now, lines);
    }

    return lines;
}

} // namespace tr::app
