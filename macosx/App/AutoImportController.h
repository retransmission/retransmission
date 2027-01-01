// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@protocol AutoImportControllerDelegate;

@interface AutoImportController : NSObject

- (instancetype)initWithDefaults:(NSUserDefaults*)defaults delegate:(id<AutoImportControllerDelegate>)delegate;

- (void)start;

@end

@protocol AutoImportControllerDelegate<NSObject>

- (void)autoImportController:(AutoImportController*)controller openTorrentFile:(NSString*)path;

@end
