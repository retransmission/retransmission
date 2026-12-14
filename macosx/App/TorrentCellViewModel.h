// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;
#include <libtransmission/types.h>

@class Torrent;

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, TorrentControlActionType) {
    TorrentControlActionTypeStart,
    TorrentControlActionTypePause,
    TorrentControlActionTypeStartNow,
};

typedef NS_ENUM(NSInteger, TorrentCellHoveredButton) {
    TorrentCellHoveredButtonNone,
    TorrentCellHoveredButtonControl,
    TorrentCellHoveredButtonReveal,
    TorrentCellHoveredButtonAction,
};

@interface TorrentCellViewModel : NSObject

@property(nonatomic, readonly) Torrent* torrent;
@property(nonatomic, readonly) BOOL isMinimal;

@property(nonatomic, readonly, copy) NSString* title;
@property(nonatomic, readonly, copy) NSString* statusText;
@property(nonatomic, readonly, copy, nullable) NSString* progressText;

@property(nonatomic, readonly, nullable) NSImage* icon;
@property(nonatomic, readonly) BOOL hasErrorOrWarning;
@property(nonatomic, readonly, nullable) NSImage* groupIndicatorImage;
@property(nonatomic, readonly) tr_priority_t priority;

@property(nonatomic, readonly) TorrentControlActionType controlActionType;
@property(nonatomic, readonly) BOOL isIconHidden;

- (instancetype)initWithTorrent:(Torrent*)torrent
                      isMinimal:(BOOL)isMinimal
                    sortByGroup:(BOOL)sortByGroup
      displaySmallStatusRegular:(BOOL)displaySmallStatusRegular
             isOptionKeyPressed:(BOOL)isOptionKeyPressed
                  hoveredButton:(TorrentCellHoveredButton)hoveredButton;

@end

NS_ASSUME_NONNULL_END
