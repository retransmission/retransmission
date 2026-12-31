// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@protocol MenuActions<NSMenuDelegate>
- (void)openShowSheet:(id)sender;
- (void)openWithOptionsShowSheet:(id)sender;
- (void)openURLShowSheet:(id)sender;
- (void)createFile:(id)sender;

- (void)resumeSelectedTorrents:(id)sender;
- (void)resumeAllTorrents:(id)sender;
- (void)resumeSelectedTorrentsNoWait:(id)sender;
- (void)resumeWaitingTorrents:(id)sender;
- (void)stopSelectedTorrents:(id)sender;
- (void)stopAllTorrents:(id)sender;

- (void)removeNoDelete:(id)sender;
- (void)removeDeleteData:(id)sender;
- (void)clearCompleted:(id)sender;
- (void)moveDataFilesSelected:(id)sender;
- (void)copyTorrentFiles:(id)sender;
- (void)copyMagnetLinks:(id)sender;
- (void)revealFile:(id)sender;
- (void)renameSelected:(id)sender;
- (void)announceSelectedTorrents:(id)sender;
- (void)verifySelectedTorrents:(id)sender;

- (void)showPreferenceWindow:(id)sender;
- (void)showAboutWindow:(id)sender;
- (void)showInfo:(id)sender;
- (void)selectNextInfoTab:(NSMenuItem*)sender;
- (void)selectPreviousInfoTab:(NSMenuItem*)sender;
- (void)showMessageWindow:(id)sender;
- (void)showStatsWindow:(id)sender;

- (void)setSort:(NSMenuItem*)sender;
- (void)setSortByGroup:(id)sender;
- (void)setSortAscending:(id)sender;
- (void)setSortDescending:(id)sender;
- (void)selectNextFilter:(id)sender;
- (void)selectPreviousFilter:(id)sender;

- (void)toggleSpeedLimit:(id)sender;
- (void)toggleSmallView:(id)sender;
- (void)togglePiecesBar:(id)sender;
- (void)toggleAvailabilityBar:(id)sender;
- (void)toggleStatusBar:(id)sender;
- (void)toggleFilterBar:(id)sender;
- (void)showMainWindow:(id)sender;
- (void)toggleQuickLook:(id)sender;

- (void)linkHomepage:(id)sender;
- (void)linkForums:(id)sender;
- (void)linkGitHub:(id)sender;
- (void)linkDonate:(id)sender;
- (void)linkHelp:(id)sender;
@end
