// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

NS_ASSUME_NONNULL_BEGIN

typedef NSString* SortType NS_TYPED_EXTENSIBLE_ENUM;

extern SortType const SortTypeDate;
extern SortType const SortTypeName;
extern SortType const SortTypeState;
extern SortType const SortTypeProgress;
extern SortType const SortTypeTracker;
extern SortType const SortTypeOrder;
extern SortType const SortTypeActivity;
extern SortType const SortTypeSize;
extern SortType const SortTypeETA;

// Returns nil when sortType is SortTypeOrder and includeQueueOrder is NO.
NSArray<NSSortDescriptor*>* _Nullable TorrentSortDescriptors(SortType sortType, BOOL reverse, BOOL includeQueueOrder);

NS_ASSUME_NONNULL_END
