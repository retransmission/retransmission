// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/transmission.h>

#import "SessionSettings.h"

int minutesSinceMidnight(NSDate* date)
{
    NSCalendar* calendar = NSCalendar.currentCalendar;
    NSDateComponents* components = [calendar components:NSCalendarUnitHour | NSCalendarUnitMinute fromDate:date];
    return static_cast<int>(components.hour * 60 + components.minute);
}

tr::Settings sessionSettingsFromDefaults(NSUserDefaults* defaults)
{
    auto settings = tr::Settings{};

    BOOL const usesSpeedLimitSched = [defaults boolForKey:@"SpeedLimitAuto"];
    if (!usesSpeedLimitSched) {
        settings.insert_or_assign(TR_KEY_alt_speed_enabled, static_cast<bool>([defaults boolForKey:@"SpeedLimit"]));
    }

    settings.insert_or_assign(TR_KEY_alt_speed_up, [defaults integerForKey:@"SpeedLimitUploadLimit"]);
    settings.insert_or_assign(TR_KEY_alt_speed_down, [defaults integerForKey:@"SpeedLimitDownloadLimit"]);

    settings.insert_or_assign(TR_KEY_alt_speed_time_enabled, static_cast<bool>([defaults boolForKey:@"SpeedLimitAuto"]));
    settings.insert_or_assign(TR_KEY_alt_speed_time_begin, minutesSinceMidnight([defaults objectForKey:@"SpeedLimitAutoOnDate"]));
    settings.insert_or_assign(TR_KEY_alt_speed_time_end, minutesSinceMidnight([defaults objectForKey:@"SpeedLimitAutoOffDate"]));
    settings.insert_or_assign(TR_KEY_alt_speed_time_day, [defaults integerForKey:@"SpeedLimitAutoDay"]);

    settings.insert_or_assign(TR_KEY_speed_limit_down, [defaults integerForKey:@"DownloadLimit"]);
    settings.insert_or_assign(TR_KEY_speed_limit_down_enabled, static_cast<bool>([defaults boolForKey:@"CheckDownload"]));
    settings.insert_or_assign(TR_KEY_speed_limit_up, [defaults integerForKey:@"UploadLimit"]);
    settings.insert_or_assign(TR_KEY_speed_limit_up_enabled, static_cast<bool>([defaults boolForKey:@"CheckUpload"]));

    //hidden prefs
    if ([defaults objectForKey:@"BindAddressIPv4"]) {
        settings.insert_or_assign(TR_KEY_bind_address_ipv4, [defaults stringForKey:@"BindAddressIPv4"].UTF8String);
    }
    if ([defaults objectForKey:@"BindAddressIPv6"]) {
        settings.insert_or_assign(TR_KEY_bind_address_ipv6, [defaults stringForKey:@"BindAddressIPv6"].UTF8String);
    }

    settings.insert_or_assign(TR_KEY_blocklist_enabled, static_cast<bool>([defaults boolForKey:@"BlocklistNew"]));
    if ([defaults objectForKey:@"BlocklistURL"]) {
        settings.insert_or_assign(TR_KEY_blocklist_url, [defaults stringForKey:@"BlocklistURL"].UTF8String);
    }
    settings.insert_or_assign(TR_KEY_blocklist_updates_enabled, static_cast<bool>([defaults boolForKey:@"BlocklistAutoUpdate"]));
    settings.insert_or_assign(TR_KEY_dht_enabled, static_cast<bool>([defaults boolForKey:@"DHTGlobal"]));
    settings.insert_or_assign(TR_KEY_download_dir, [defaults stringForKey:@"DownloadFolder"].stringByExpandingTildeInPath.UTF8String);
    settings.insert_or_assign(TR_KEY_download_queue_enabled, static_cast<bool>([defaults boolForKey:@"Queue"]));
    settings.insert_or_assign(TR_KEY_download_queue_size, [defaults integerForKey:@"QueueDownloadNumber"]);
    settings.insert_or_assign(TR_KEY_idle_seeding_limit, [defaults integerForKey:@"IdleLimitMinutes"]);
    settings.insert_or_assign(TR_KEY_idle_seeding_limit_enabled, static_cast<bool>([defaults boolForKey:@"IdleLimitCheck"]));
    settings.insert_or_assign(
        TR_KEY_incomplete_dir,
        [defaults stringForKey:@"IncompleteDownloadFolder"].stringByExpandingTildeInPath.UTF8String);
    settings.insert_or_assign(TR_KEY_incomplete_dir_enabled, static_cast<bool>([defaults boolForKey:@"UseIncompleteDownloadFolder"]));
    settings.insert_or_assign(TR_KEY_torrent_complete_verify_enabled, static_cast<bool>([defaults boolForKey:@"VerifyDataOnCompletion"]));
    settings.insert_or_assign(TR_KEY_lpd_enabled, static_cast<bool>([defaults boolForKey:@"LocalPeerDiscoveryGlobal"]));
    settings.insert_or_assign(TR_KEY_message_level, TR_LOG_DEBUG);
    settings.insert_or_assign(TR_KEY_peer_limit_global, [defaults integerForKey:@"PeersTotal"]);
    settings.insert_or_assign(TR_KEY_peer_limit_per_torrent, [defaults integerForKey:@"PeersTorrent"]);

    NSInteger bindPort = [defaults integerForKey:@"BindPort"];
    if (bindPort <= 0 || bindPort > 65535) {
        // First launch, we avoid a default port to be less likely blocked on such port and to have more chances of success when connecting to swarms.
        // Ideally, we should be setting port 0, then reading the port number assigned by the system and save that value. But that would be best handled by libtransmission itself.
        // For now, we randomize the port as a Dynamic/Private/Ephemeral Port from 49152-65535
        // https://datatracker.ietf.org/doc/html/rfc6335#section-6
        uint16_t defaultPort = 49152 + arc4random_uniform(65536 - 49152);
        [defaults setInteger:defaultPort forKey:@"BindPort"];
    }

    bool const randomPort = [defaults boolForKey:@"RandomPort"];
    settings.insert_or_assign(TR_KEY_peer_port_random_on_start, randomPort);
    if (!randomPort) {
        settings.insert_or_assign(TR_KEY_peer_port, [defaults integerForKey:@"BindPort"]);
    }

    //hidden pref
    if ([defaults objectForKey:@"PeerSocketTOS"]) {
        settings.insert_or_assign(TR_KEY_peer_socket_diffserv, [defaults stringForKey:@"PeerSocketTOS"].UTF8String);
    }

    settings.insert_or_assign(TR_KEY_pex_enabled, static_cast<bool>([defaults boolForKey:@"PEXGlobal"]));
    settings.insert_or_assign(TR_KEY_port_forwarding_enabled, static_cast<bool>([defaults boolForKey:@"NatTraversal"]));
    settings.insert_or_assign(TR_KEY_queue_stalled_enabled, static_cast<bool>([defaults boolForKey:@"CheckStalled"]));
    settings.insert_or_assign(TR_KEY_queue_stalled_minutes, [defaults integerForKey:@"StalledMinutes"]);
    settings.insert_or_assign(TR_KEY_seed_ratio_limit, [defaults floatForKey:@"RatioLimit"]);
    settings.insert_or_assign(TR_KEY_seed_ratio_limited, static_cast<bool>([defaults boolForKey:@"RatioCheck"]));
    settings.insert_or_assign(TR_KEY_rename_partial_files, static_cast<bool>([defaults boolForKey:@"RenamePartialFiles"]));
    settings.insert_or_assign(TR_KEY_rpc_authentication_required, static_cast<bool>([defaults boolForKey:@"RPCAuthorize"]));
    settings.insert_or_assign(TR_KEY_rpc_enabled, static_cast<bool>([defaults boolForKey:@"RPC"]));
    settings.insert_or_assign(TR_KEY_rpc_port, [defaults integerForKey:@"RPCPort"]);
    settings.insert_or_assign(TR_KEY_rpc_username, [defaults stringForKey:@"RPCUsername"].UTF8String);
    settings.insert_or_assign(TR_KEY_rpc_whitelist_enabled, static_cast<bool>([defaults boolForKey:@"RPCUseWhitelist"]));
    settings.insert_or_assign(TR_KEY_rpc_host_whitelist_enabled, static_cast<bool>([defaults boolForKey:@"RPCUseHostWhitelist"]));
    settings.insert_or_assign(TR_KEY_seed_queue_enabled, static_cast<bool>([defaults boolForKey:@"QueueSeed"]));
    settings.insert_or_assign(TR_KEY_seed_queue_size, [defaults integerForKey:@"QueueSeedNumber"]);
    settings.insert_or_assign(TR_KEY_start_added_torrents, static_cast<bool>([defaults boolForKey:@"AutoStartDownload"]));
    settings.insert_or_assign(TR_KEY_utp_enabled, static_cast<bool>([defaults boolForKey:@"UTPGlobal"]));

    settings.insert_or_assign(TR_KEY_script_torrent_done_enabled, static_cast<bool>([defaults boolForKey:@"DoneScriptEnabled"]));
    NSString* prefs_string = [defaults stringForKey:@"DoneScriptPath"];
    if (prefs_string != nil) {
        settings.insert_or_assign(TR_KEY_script_torrent_done_filename, prefs_string.UTF8String);
    }

    // TODO: Add to GUI
    if ([defaults objectForKey:@"RPCHostWhitelist"]) {
        settings.insert_or_assign(TR_KEY_rpc_host_whitelist, [defaults stringForKey:@"RPCHostWhitelist"].UTF8String);
    }

    return settings;
}
