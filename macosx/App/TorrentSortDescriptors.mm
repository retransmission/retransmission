// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentSortDescriptors.h"

SortType const SortTypeDate = @"Date";
SortType const SortTypeName = @"Name";
SortType const SortTypeState = @"State";
SortType const SortTypeProgress = @"Progress";
SortType const SortTypeTracker = @"Tracker";
SortType const SortTypeOrder = @"Order";
SortType const SortTypeActivity = @"Activity";
SortType const SortTypeSize = @"Size";
SortType const SortTypeETA = @"ETA";

NSArray<NSSortDescriptor*>* TorrentSortDescriptors(SortType sortType, BOOL reverse, BOOL includeQueueOrder)
{
    BOOL const asc = !reverse;
    NSSortDescriptor* nameDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"name" ascending:asc
                                                                      selector:@selector(localizedStandardCompare:)];

    if ([sortType isEqualToString:SortTypeState]) {
        NSSortDescriptor* stateDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"stateSortKey" ascending:!asc];
        NSSortDescriptor* progressDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"progressSortKey" ascending:!asc];
        NSSortDescriptor* ratioDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"ratioSortKey" ascending:!asc];

        return @[ stateDescriptor, progressDescriptor, ratioDescriptor, nameDescriptor ];
    } else if ([sortType isEqualToString:SortTypeProgress] || [sortType isEqualToString:SortTypeETA]) {
        NSSortDescriptor* progressDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"progressSortKey" ascending:asc];
        NSSortDescriptor* ratioProgressDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"progressStopRatioSortKey" ascending:asc];
        NSSortDescriptor* ratioDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"ratioSortKey" ascending:asc];

        if ([sortType isEqualToString:SortTypeETA]) {
            NSSortDescriptor* etaDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"eta" ascending:asc];
            return @[ etaDescriptor, progressDescriptor, ratioProgressDescriptor, ratioDescriptor, nameDescriptor ];
        }

        return @[ progressDescriptor, ratioProgressDescriptor, ratioDescriptor, nameDescriptor ];
    } else if ([sortType isEqualToString:SortTypeTracker]) {
        NSSortDescriptor* trackerDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"trackerSortKey" ascending:asc
                                                                             selector:@selector(localizedCaseInsensitiveCompare:)];

        return @[ trackerDescriptor, nameDescriptor ];
    } else if ([sortType isEqualToString:SortTypeActivity]) {
        NSSortDescriptor* rateDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"totalRate" ascending:asc];
        NSSortDescriptor* activityDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"dateActivityOrAdd" ascending:asc];

        return @[ rateDescriptor, activityDescriptor, nameDescriptor ];
    } else if ([sortType isEqualToString:SortTypeDate]) {
        NSSortDescriptor* dateDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"dateAdded" ascending:asc];

        return @[ dateDescriptor, nameDescriptor ];
    } else if ([sortType isEqualToString:SortTypeSize]) {
        NSSortDescriptor* sizeDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"totalSizeSelected" ascending:asc];

        return @[ sizeDescriptor, nameDescriptor ];
    } else if ([sortType isEqualToString:SortTypeName]) {
        return @[ nameDescriptor ];
    } else {
        NSCAssert1([sortType isEqualToString:SortTypeOrder], @"Unknown sort type received: %@", sortType);

        if (!includeQueueOrder) {
            return nil;
        }

        NSSortDescriptor* orderDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"queuePosition" ascending:asc];

        return @[ orderDescriptor ];
    }
}
