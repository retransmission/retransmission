// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;

typedef NSString* FilterType NS_TYPED_EXTENSIBLE_ENUM;

extern FilterType const FilterTypeNone;
extern FilterType const FilterTypeActive;
extern FilterType const FilterTypeDownload;
extern FilterType const FilterTypeSeed;
extern FilterType const FilterTypePause;
extern FilterType const FilterTypeError;

typedef NSString* FilterSearchType NS_TYPED_EXTENSIBLE_ENUM;

extern FilterSearchType const FilterSearchTypeName;
extern FilterSearchType const FilterSearchTypeTracker;

extern NSInteger const kGroupFilterAllTag;

@interface TorrentFilterResult : NSObject
@property(nonatomic, readonly) NSArray<Torrent*>* torrents;
@property(nonatomic, readonly) BOOL filtering;
@property(nonatomic, readonly) NSUInteger active;
@property(nonatomic, readonly) NSUInteger downloading;
@property(nonatomic, readonly) NSUInteger seeding;
@property(nonatomic, readonly) NSUInteger paused;
@property(nonatomic, readonly) NSUInteger error;
@end

TorrentFilterResult* FilterTorrents(NSArray<Torrent*>* torrents, FilterType type, NSInteger group, FilterSearchType searchType, NSArray<NSString*>* terms);
