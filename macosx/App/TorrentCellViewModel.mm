// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCellViewModel.h"
#import "GroupsController.h"
#import "NSImageAdditions.h"
#import "Torrent.h"

@implementation TorrentCellViewModel

- (instancetype)initWithTorrent:(Torrent*)torrent
                      isMinimal:(BOOL)isMinimal
                    sortByGroup:(BOOL)sortByGroup
      displaySmallStatusRegular:(BOOL)displaySmallStatusRegular
             isOptionKeyPressed:(BOOL)isOptionKeyPressed
                  hoveredButton:(TorrentCellHoveredButton)hoveredButton
{
    if (self = [super init]) {
        _torrent = torrent;
        _isMinimal = isMinimal;
        _title = [torrent.name copy];
        _priority = torrent.priority;
        _hasErrorOrWarning = torrent.anyErrorOrWarning;

        if (torrent.active) {
            _controlActionType = TorrentControlActionTypePause;
        } else if (isOptionKeyPressed) {
            _controlActionType = TorrentControlActionTypeStartNow;
        } else if (torrent.waitingToStart) {
            _controlActionType = TorrentControlActionTypePause;
        } else {
            _controlActionType = TorrentControlActionTypeStart;
        }

        _isIconHidden = isMinimal && (hoveredButton == TorrentCellHoveredButtonAction);

        if (isMinimal && _hasErrorOrWarning) {
            _icon = [NSImage re_multicolorSymbolNamed:@"exclamationmark.triangle.fill"];
        } else {
            _icon = torrent.icon;
        }

        if (isMinimal) {
            _progressText = nil;
            _statusText = displaySmallStatusRegular ? [torrent.shortStatusString copy] : [torrent.remainingTimeString copy];
        } else {
            _progressText = [torrent.progressString copy];
            NSString* hoverText = [self.class hoverStatusTextForTorrent:torrent hoveredButton:hoveredButton
                                                     isOptionKeyPressed:isOptionKeyPressed];
            _statusText = hoverText ? [hoverText copy] : [torrent.statusString copy];
        }

        NSInteger const groupValue = torrent.groupValue;
        if (groupValue != -1 && !sortByGroup) {
            NSColor* groupColor = [GroupsController.groups colorForIndex:groupValue];
            _groupIndicatorImage = [NSImage discIconWithColor:groupColor insetFactor:0];
        }
    }
    return self;
}

+ (nullable NSString*)hoverStatusTextForTorrent:(Torrent*)torrent
                                  hoveredButton:(TorrentCellHoveredButton)hoveredButton
                             isOptionKeyPressed:(BOOL)isOptionKeyPressed
{
    switch (hoveredButton) {
    case TorrentCellHoveredButtonNone:
        return nil;
    case TorrentCellHoveredButtonReveal:
        return NSLocalizedString(@"Show the data file in Finder", "Torrent cell -> button info");
    case TorrentCellHoveredButtonAction:
        return NSLocalizedString(@"Change torrent settings", "Torrent Table -> tooltip");
    case TorrentCellHoveredButtonControl:
        if (torrent.active) {
            return NSLocalizedString(@"Pause torrent", "Torrent Table -> tooltip");
        }
        if (isOptionKeyPressed) {
            return NSLocalizedString(@"Bypass the queue and start now", "Torrent cell -> button info");
        }
        if (torrent.waitingToStart) {
            return NSLocalizedString(@"Stop waiting to start", "Torrent cell -> button info");
        }
        return NSLocalizedString(@"Start torrent", "Torrent cell -> button info");
    }
}

@end
