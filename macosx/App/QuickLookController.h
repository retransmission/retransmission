// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import QuickLookUI;

@class InfoWindowController;
@class TorrentTableView;

@interface QuickLookController : NSObject<QLPreviewPanelDataSource, QLPreviewPanelDelegate>

- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithTableView:(TorrentTableView*)tableView
                   infoController:(InfoWindowController*)infoController NS_DESIGNATED_INITIALIZER;

@end
