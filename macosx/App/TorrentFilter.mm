// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <atomic>

#import "TorrentFilter.h"
#import "Torrent.h"

FilterType const FilterTypeNone = @"None";
FilterType const FilterTypeActive = @"Active";
FilterType const FilterTypeDownload = @"Download";
FilterType const FilterTypeSeed = @"Seed";
FilterType const FilterTypePause = @"Pause";
FilterType const FilterTypeError = @"Error";

FilterSearchType const FilterSearchTypeName = @"Name";
FilterSearchType const FilterSearchTypeTracker = @"Tracker";

NSInteger const kGroupFilterAllTag = -2;

@interface TorrentFilterResult ()
@property(nonatomic) NSArray<Torrent*>* torrents;
@property(nonatomic) BOOL filtering;
@property(nonatomic) NSUInteger active;
@property(nonatomic) NSUInteger downloading;
@property(nonatomic) NSUInteger seeding;
@property(nonatomic) NSUInteger paused;
@property(nonatomic) NSUInteger error;
@end

@implementation TorrentFilterResult
@end

static BOOL matchesSearch(Torrent* torrent, NSArray<NSString*>* terms, BOOL searchTrackers)
{
    if (terms.count == 0) {
        return YES;
    }
    NSStringCompareOptions const options = NSCaseInsensitiveSearch | NSDiacriticInsensitiveSearch;
    NSArray<NSString*>* trackers = searchTrackers ? torrent.allTrackersFlat : nil;
    for (NSString* term in terms) {
        if (!searchTrackers) {
            if ([torrent.name rangeOfString:term options:options].location == NSNotFound) {
                return NO;
            }
            continue;
        }

        // Each term may match a different tracker.
        BOOL found = NO;
        for (NSString* tracker in trackers) {
            if ([tracker rangeOfString:term options:options].location != NSNotFound) {
                found = YES;
                break;
            }
        }
        if (!found) {
            return NO;
        }
    }
    return YES;
}

TorrentFilterResult* FilterTorrents(NSArray<Torrent*>* torrents, FilterType type, NSInteger group, FilterSearchType searchType, NSArray<NSString*>* terms)
{
    BOOL const active = [type isEqualToString:FilterTypeActive];
    BOOL const downloading = [type isEqualToString:FilterTypeDownload];
    BOOL const seeding = [type isEqualToString:FilterTypeSeed];
    BOOL const paused = [type isEqualToString:FilterTypePause];
    BOOL const error = [type isEqualToString:FilterTypeError];
    BOOL const byStatus = active || downloading || seeding || paused || error;
    BOOL const byGroup = group != kGroupFilterAllTag;
    BOOL const searchTrackers = [searchType isEqualToString:FilterSearchTypeTracker];

    struct Counts {
        std::atomic<NSUInteger> active{ 0 }, downloading{ 0 }, seeding{ 0 }, paused{ 0 }, error{ 0 };
    };
    Counts counts;
    auto* const totals = &counts;
    auto const matches = ^BOOL(Torrent* torrent, NSUInteger, BOOL*) {
        // The filter bar counts the entire list, including rows hidden by group or search.
        BOOL matchesStatus;
        if (torrent.active && !torrent.checkingWaiting) {
            BOOL const transmitting = torrent.transmitting;
            if (transmitting) {
                totals->active.fetch_add(1, std::memory_order_relaxed);
            }
            if (torrent.seeding) {
                totals->seeding.fetch_add(1, std::memory_order_relaxed);
                matchesStatus = seeding;
            } else {
                totals->downloading.fetch_add(1, std::memory_order_relaxed);
                matchesStatus = downloading;
            }
            matchesStatus = matchesStatus || (active && transmitting);
        } else if (torrent.error) {
            totals->error.fetch_add(1, std::memory_order_relaxed);
            matchesStatus = error;
        } else {
            totals->paused.fetch_add(1, std::memory_order_relaxed);
            matchesStatus = paused;
        }
        return (!byStatus || matchesStatus) && (!byGroup || torrent.groupValue == group) && matchesSearch(torrent, terms, searchTrackers);
    };
    NSIndexSet* indexes = [torrents indexesOfObjectsWithOptions:NSEnumerationConcurrent passingTest:matches];

    TorrentFilterResult* result = [TorrentFilterResult new];
    result.torrents = [torrents objectsAtIndexes:indexes];
    result.filtering = byStatus || byGroup || terms.count > 0;
    result.active = counts.active.load();
    result.downloading = counts.downloading.load();
    result.seeding = counts.seeding.load();
    result.paused = counts.paused.load();
    result.error = counts.error.load();
    return result;
}
