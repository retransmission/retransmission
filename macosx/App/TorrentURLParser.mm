// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

#import "TorrentURLParser.h"

@implementation TorrentURLParser

+ (BOOL)isMagnet:(NSString*)address
{
    return [address rangeOfString:@"magnet:" options:(NSAnchoredSearch | NSCaseInsensitiveSearch)].location != NSNotFound;
}

+ (NSURL*)downloadURLFromString:(NSString*)urlString
{
    if ([urlString rangeOfString:@"://"].location == NSNotFound) {
        if ([urlString rangeOfString:@"."].location == NSNotFound) {
            NSRange const slash = [urlString rangeOfString:@"/"];
            NSString* host = slash.location == NSNotFound ? urlString : [urlString substringToIndex:slash.location];
            NSString* path = slash.location == NSNotFound ? @"" : [urlString substringFromIndex:NSMaxRange(slash)];
            urlString = [NSString stringWithFormat:@"http://www.%@.com/%@", host, path];
        } else {
            urlString = [@"http://" stringByAppendingString:urlString];
        }
    }
    return [NSURL URLWithString:urlString];
}

+ (NSArray<NSString*>*)addressesFromPasteboard:(NSPasteboard*)pasteboard
{
    NSMutableArray<NSString*>* addresses = [NSMutableArray array];
    NSArray<NSURL*>* urls = [pasteboard readObjectsForClasses:@[ NSURL.class ] options:nil];
    if (urls.count > 0) {
        for (NSURL* url in urls) {
            [addresses addObject:url.absoluteString];
        }
        return addresses;
    }

    NSArray<NSString*>* strings = [pasteboard readObjectsForClasses:@[ NSString.class ] options:nil];
    if (strings.count == 0) {
        return addresses;
    }

    NSDataDetector* linkDetector = [NSDataDetector dataDetectorWithTypes:NSTextCheckingTypeLink error:nil];
    // NSDataDetector misses magnets. Split on whitespace to tolerate unescaped display names.
    NSRegularExpression* magnetDetector = [NSRegularExpression regularExpressionWithPattern:@"magnet:?([^\\p{Z}\\v])+" options:kNilOptions
                                                                                      error:nil];
    for (NSString* string in strings) {
        NSRange const range = NSMakeRange(0, string.length);
        for (NSTextCheckingResult* match in [linkDetector matchesInString:string options:0 range:range]) {
            [addresses addObject:match.URL.absoluteString];
        }
        for (NSTextCheckingResult* match in [magnetDetector matchesInString:string options:0 range:range]) {
            [addresses addObject:[string substringWithRange:match.range]];
        }
    }
    return addresses;
}

@end
