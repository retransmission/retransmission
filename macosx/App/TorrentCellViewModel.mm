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
                hoverStatusText:(nullable NSString*)hoverStatusText
{
    if (self = [super init]) {
        _torrent = torrent;
        _isMinimal = isMinimal;
        _title = [torrent.name copy];
        _priority = torrent.priority;
        _hasErrorOrWarning = torrent.anyErrorOrWarning;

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
            _statusText = hoverStatusText ? [hoverStatusText copy] : [torrent.statusString copy];
        }

        NSInteger const groupValue = torrent.groupValue;
        if (groupValue != -1 && !sortByGroup) {
            NSColor* groupColor = [GroupsController.groups colorForIndex:groupValue];
            _groupIndicatorImage = [NSImage discIconWithColor:groupColor insetFactor:0];
        }
    }
    return self;
}

@end
