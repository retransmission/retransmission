// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class NSPasteboard;

@interface TorrentURLParser : NSObject

+ (BOOL)isMagnet:(NSString*)address;
+ (NSURL*)downloadURLFromString:(NSString*)urlString;
+ (NSArray<NSString*>*)addressesFromPasteboard:(NSPasteboard*)pasteboard;

@end
