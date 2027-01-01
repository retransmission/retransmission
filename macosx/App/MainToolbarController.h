// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Torrent;

@protocol MainToolbarControllerDelegate<NSSharingServicePickerToolbarItemDelegate, NSToolbarItemValidation>

@property(nonatomic, readonly) NSArray<Torrent*>* mainToolbarAllTorrents;
@property(nonatomic, readonly) NSArray<Torrent*>* selectedTorrents;
@property(nonatomic, readonly) BOOL mainToolbarHasSelection;
@property(nonatomic, readonly) BOOL mainToolbarInfoVisible;
@property(nonatomic, readonly) BOOL mainToolbarFilterBarVisible;
@property(nonatomic, readonly) BOOL mainToolbarQuickLookVisible;
@property(nonatomic, readonly) BOOL mainToolbarSpeedLimitEnabled;

- (void)createFile:(id)sender;
- (void)openShowSheet:(id)sender;
- (void)openURLShowSheet:(id)sender;
- (void)removeNoDelete:(id)sender;
- (void)showInfo:(id)sender;
- (void)toggleFilterBar:(id)sender;
- (void)toggleQuickLook:(id)sender;
- (void)stopAllTorrents:(id)sender;
- (void)resumeAllTorrents:(id)sender;
- (void)stopSelectedTorrents:(id)sender;
- (void)resumeSelectedTorrents:(id)sender;

- (void)showGlobalPopover:(id)sender;
- (void)toggleSpeedLimit:(id)sender;
- (void)clearCompleted:(id)sender;

@end

@interface MainToolbarController : NSObject<NSToolbarItemValidation>

@property(nonatomic, readonly) NSToolbar* toolbar;

- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithDelegate:(id<MainToolbarControllerDelegate>)delegate NS_DESIGNATED_INITIALIZER;

- (void)validate;

@end
