It is not always possible to set all configurations from the GUI, especially for the daemon or the web interface. This guide will try to give an overview of how and what you can change. For the location of these files, look at the [Configuration Files](Configuration-Files.md) page.

Note: The client _should_ be closed before making changes, otherwise settings will be reverted to their previous state.

Some of Retransmission's behavior can also be customized via environment variables.

# GTK / Daemon / CLI

> [!IMPORTANT]
> Transmisson 4.1.0 started a transition to convert all configuration strings to snake_case.
>
> The old kebab-case strings are still the default in Transmission 4, but are deprecated and will be removed in the future.
> The new snake_case strings will become the default in Transmission 5, but you can adopt them now by starting Retransmission
> with environment variable `TR_SAVE_VERSION_FORMAT=5` (this will be the default in Transmission 5).
>
> You can start Retransmission with `TR_SAVE_VERSION_FORMAT=4` (the default in Transmission 4) to fall back to the old format if needed.
>
> For documentation of the old configurations, please consult documentation from previous versions.
> https://github.com/retransmission/retransmission/blob/4.0.6/docs/Editing-Configuration-Files.md

### Overview
GTK, CLI and daemon (both on a Mac and Linux) use a [JSON](https://www.json.org/) formatted file, mainly because of its human readability.
(Consult the [JSON website](https://www.json.org/) for detailed information)

### Reload Settings
You can make the daemon reload the settings file by sending it the `SIGHUP` signal.
Or simply run:
```console
$ killall -HUP retransmission-daemon
```

If the file is missing, or can't be read or parsed, e.g. because of a typo, the daemon logs an error and keeps its current settings.

### Formatting
Here is a sample of the three basic types: respectively Boolean, Number and String:

```json
{
    "rpc_enabled": true,
    "peer_port": 51413,
    "rpc_whitelist": "127.0.0.1,192.168.*.*"
}
```

### Options
#### IP Announce

 * **announce_ip:** String (default = "") Alternative IP address to announce to the tracker.
 * **announce_ip_enabled:** Boolean (default = false) When enabled `announce_ip` value is used instead of the client's address visible to the tracker for announcement requests.

#### Bandwidth

 * **alt_speed_enabled:** Boolean (default = false, aka 'Turtle Mode')
   _Note: Clicking the "Turtle" in the GUI when the [scheduler](#Scheduling) is enabled, will only temporarily remove the scheduled limit until the next cycle._
 * **alt_speed_up:** Number (kB/s, default = 50)
 * **alt_speed_down:** Number (kB/s, default = 50)
 * **speed_limit_down:** Number (kB/s, default = 100)
 * **speed_limit_down_enabled:** Boolean (default = false)
 * **speed_limit_up:** Number (kB/s, default = 100)
 * **speed_limit_up_enabled:** Boolean (default = false)
 * **upload_slots_per_torrent:** Number (default = 8): how many interested peers each torrent uploads to at once, plus one picked at random. A finished torrent uploads to more when its peers download fast enough.

#### [Blocklists](./Blocklists.md)

 * **blocklist_url:** String (default = http://www.example.com/blocklist)
 * **blocklist_enabled:** Boolean (default = false)

#### [Files and Locations](./Configuration-Files.md)

 * **download_dir:** String (default = [default locations](Configuration-Files.md#Locations))
 * **incomplete_dir:** String (default = [default locations](Configuration-Files.md#Locations)) Directory to keep files in until torrent is complete.
 * **incomplete_dir_enabled:** Boolean (default = false) When enabled, new torrents will download the files to `incomplete_dir`. When complete, the files will be moved to `download_dir`.
 * **preallocation:** Number (0 = Off, 1 = Fast, 2 = Full, default = 1) How new files are created. Off lets each file grow as data arrives. Fast makes each file its final size without writing data. On Linux and macOS it also reserves the disk space if the filesystem can do that without writing, so a full disk is reported right away and the file fragments less. On other systems the file takes up disk space only as data arrives, except on filesystems without sparse files, such as FAT and exFAT. Full reserves all of the disk space up front, which reduces fragmentation. Where the filesystem can't do that, it writes zeros to the whole file, which is slow on large files.
 * **recent_download_paths:** String[] (default = [`download_dir`]) List of recently-used download directories, most recent first, offered by the GUI clients' destination folder pickers. Retransmission keeps up to 6 entries.
 * **recent_relocate_paths:** String[] (default = [`download_dir`]) Same as `recent_download_paths`, but for the dialogs that move a torrent's local data to a new location.
 * **rename_partial_files:** Boolean (default = true) Postfix partially downloaded files with ".part".
 * **start_added_torrents:** Boolean (default = true) Start torrents as soon as they are added.
 * **trash_original_torrent_files:** Boolean (default = false) Delete torrent files after adding them. The daemon applies this to its watch directory. The GTK and Qt clients apply it to every torrent file they add, and move it to the trash when one is available.
 * **umask:** String (default = "022") Sets Retransmission's file mode creation mask. See [the umask(2) manpage](https://man7.org/linux/man-pages/man2/umask.2.html) for more information.
 * **watch_dir:** String
 * **watch_dir_enabled:** Boolean (default = false) Watch a directory for torrent files and add them to Retransmission.
   _Note: When `watch_dir_enabled` is true, only the retransmission-daemon, retransmission-gtk, and retransmission-qt applications will monitor `watch_dir` for new .torrent files and automatically load them._
 * **watch_dir_force_generic**: Boolean (default = false) Force to use a watch directory implementation that does not rely on OS-specific mechanisms. Useful when your watch directory is on a network location, such as CIFS or NFS.
   _Note: retransmission-daemon only._

#### Misc
 * **cache_size_mib:** Number (default = 4) **DEPRECATED** and has no effect: Retransmission's memory cache has been removed. The key is kept only for backwards compatibility and will be removed in the future.
 * **default_trackers:** String (default = "") A list of double-newline separated tracker announce URLs. These are used for all torrents in addition to the per torrent trackers specified in the torrent file. If a tracker is only meant to be a backup, it should be separated from its main tracker by a single newline character. If a tracker should be used additionally to another tracker it should be separated by two newlines. (e.g. "udp://tracker.example.invalid:1337/announce\n\nudp://tracker.another-example.invalid:6969/announce\nhttps://backup-tracker.another-example.invalid:443/announce\n\nudp://tracker.yet-another-example.invalid:1337/announce", in this case tracker.example.invalid, tracker.another-example.invalid and tracker.yet-another-example.invalid would be used as trackers and backup-tracker.another-example.invalid as backup in case tracker.another-example.invalid is unreachable.
 * **dht_enabled:** Boolean (default = true) Enable [Distributed Hash Table (DHT)](https://wiki.theory.org/BitTorrentSpecification#Distributed_Hash_Table).
 * **disk_io_threads:** Number (default = 4) Number of background threads for reading and writing torrent data and checking pieces. With them, a slow disk doesn't stall the network or the UI, and downloads settle at the disk's speed with bounded buffering. 0 does that work on Retransmission's main network thread instead. Changes take effect after a restart. Values above 64 are treated as 64.
 * **disk_write_batch_mib:** Number (default = 16) When `disk_io_threads` is above 0, workers hold downloaded data until this many MiB are waiting for the disk or `disk_write_batch_ms` has passed, so that blocks arriving one at a time share a disk write. Held data counts against `disk_write_budget_mib`. A batch can use at most half that budget or 32 MiB, whichever is smaller, with room for one block left over. A worker then writes adjacent data together, up to 16 MiB whatever this setting. That takes one write call on most systems; on Windows each call writes at most 1 MiB. A batch can be larger than the cache of already-written blocks (see `disk_write_budget_mib`). Only its newest pieces then stay in the cache, and the others are read back to be checked. 0 disables the hold. Updates at runtime.
 * **disk_write_batch_ms:** Number (default = 1000) When `disk_io_threads` is above 0, the longest, in milliseconds, that workers hold downloaded data before writing it (see `disk_write_batch_mib`). 0 ends the hold at the first block. Values above 5000 are treated as 5000. Updates at runtime.
 * **disk_write_budget_mib:** Number (default = 0) When `disk_io_threads` is above 0, the most memory, in MiB, that downloaded data may occupy while it waits for the disk: blocks requested from peers but not yet received, plus blocks received but not yet written, including those gathered into a batch (see `disk_write_batch_mib`). When the disk can't keep up with the swarm, downloads slow to the disk's speed instead of buffering without limit. Requests in flight count against the budget too, so it also caps the data in transit from peers: throughput cannot exceed the budget divided by the request round-trip time. 0 sizes it for the machine: 1/16 of its memory, or of its Linux container's memory limit if that is lower, from 1 to 64 MiB. Set a size if that holds back a fast link: 64 keeps up with a gigabit. The separate cache of already-written blocks for piece hashing is sized at half the effective budget, capped at 8 MiB. Both limits follow a change to this setting at runtime. Pieces larger than the cache must be read back from disk. These limits exclude worker buffers, hashes in progress, and other process memory.
 * **encryption:** String ("allowed" = Prefer unencrypted connections, "preferred" = Prefer encrypted connections, "required" = Require encrypted connections; default = "preferred") [Encryption](https://wiki.vuze.com/w/Message_Stream_Encryption) preference. Encryption may help get around some ISP filtering, but at the cost of slightly higher CPU use.
 * **ip_endpoints_ipv4** String[] (default = ["https://ipv4.retransmission.org"]) A list of IP query endpoints to be tried in order, and the first valid result will be cached as the client's global IPv4 address. Specifying an empty array disables IP query for IPv4, but Retransmission might not be able to announce your IPv4 address via legacy BEP-7 `&ipv4=` query parameter.
 * **ip_endpoints_ipv6** String[] (default = ["https://ipv6.retransmission.org"]) Same as `ip_endpoints_ipv4`, but for IPv6.
 * **lpd_enabled:** Boolean (default = true) Enable [Local Peer Discovery (LPD)](https://en.wikipedia.org/wiki/Local_Peer_Discovery).
 * **message_level:** Number (0 = None, 1 = Critical, 2 = Error, 3 = Warn, 4 = Info, 5 = Debug, 6 = Trace; default = 4) Set verbosity of Retransmission's log messages.
 * **pex_enabled:** Boolean (default = true) Enable [Peer Exchange (PEX)](https://en.wikipedia.org/wiki/Peer_exchange).
 * **pidfile:** String Path to file in which daemon PID will be stored (_retransmission-daemon only_)
 * **proxy_url:** String? (default = null) Proxy for HTTP(S) requests (for example, requests to tracker). Format `[scheme]://[host]:[port]`, where `scheme` is one of: `http`, `https`, `socks4`, `socks4h`, `socks5`, `socks5h`. If null, Retransmission respects the CURL environment variables. If empty string, no proxy is used. For more information see [curl proxy documentation](https://curl.se/libcurl/c/CURLOPT_PROXY.html)
 * **scrape_paused_torrents_enabled:** Boolean (default = true)
 * **script_torrent_added_enabled:** Boolean (default = false) Run a script when a torrent is added to Retransmission. Environmental variables are passed in as detailed on the [Scripts](./Scripts.md) page.
 * **script_torrent_added_filename:** String (default = "") Path to script.
 * **script_torrent_done_enabled:** Boolean (default = false) Run a script when a torrent is done downloading. Environmental variables are passed in as detailed on the [Scripts](./Scripts.md) page.
 * **script_torrent_done_filename:** String (default = "") Path to script.
 * **script_torrent_done_seeding_enabled:** Boolean (default = false) Run a script when a torrent is done seeding. Environmental variables are passed in as detailed on the [Scripts](./Scripts.md) page.
 * **script_torrent_done_seeding_filename:** String (default = "") Path to script.
 * **start_paused**: Boolean (default = false) Pause the torrents when daemon starts. _Note: retransmission-daemon only._
 * **tcp_enabled:** Boolean (default = true) **DEPRECATED**, use `preferred_transports` instead. Leave it at default and let Retransmission manage this value to minimize accidents.
 * **torrent_added_verify_mode:** String ("fast", "full", default: "fast") Whether newly-added torrents' local data should be fully verified when added, or wait and verify them on-demand later. See [#2626](https://github.com/transmission/transmission/pull/2626) for more discussion.
 * **torrent_complete_verify_enabled**: Boolean (default = false) Whether to verify the torrent once it finishes downloading.
 * **utp_enabled:** Boolean (default = true) ***DEPRECATED***, use `preferred_transports` instead. Leave it at default and let Retransmission manage this value to minimize accidents.
 * **preferred_transports:** String[] ("utp" = [Micro Transport Protocol (µTP)](https://en.wikipedia.org/wiki/Micro_Transport_Protocol), "tcp" = TCP; default = ["utp", "tcp"]) List your preference of transport protocols in the order of preferred-first. Omitting the transport protocol from the list will disable it.
   _Note: Never disable TCP when you also disable µTP, because then your client would not be able to communicate. Disabling TCP might also break webseeds._
 * **sleep_per_seconds_during_verify:** Number (default = 100) Controls the duration in milliseconds for which the verification process will pause to reduce disk I/O pressure.

#### Peers
 * **bind_address_ipv4:** String (default = "") Where to listen for peer connections. When no valid IPv4 address is provided, Retransmission will bind to "0.0.0.0".
 * **bind_address_ipv6:** String (default = "") Where to listen for peer connections. When no valid IPv6 address is provided, Retransmission will try to bind to your default global IPv6 address. If that didn't work, then Retransmission will bind to "::".
 * **bind_interface:** String (default = "") Network interface name to route peer, tracker, DHT, LPD, and port-mapping traffic through, such as `utun4`. Only macOS supports this; on other platforms, naming an interface blocks all of that traffic. Empty means normal OS routing; `blocked` refuses all traffic. If a configured interface is unavailable, Retransmission fails closed instead of falling back to the default route. Note that DNS lookups for HTTP trackers, UDP trackers, webseeds, and DHT bootstrap nodes are made by the system resolver and are not bound to the interface.
 * **peer_congestion_algorithm:** String. This is documented on https://www.pps.jussieu.fr/~jch/software/bittorrent/tcp-congestion-control.html.
 * **peer_limit_global:** Number (default = 200)
 * **peer_limit_per_torrent:** Number (default = 50)
 * **peer_socket_diffserv:** String (default = "le") Set the [DiffServ](https://en.wikipedia.org/wiki/Differentiated_services) parameter for outgoing packets. Allowed values are lowercase DSCP names. See `DiffServKeys` in `libtransmission/converters.cc` for the exact list of possible values.
 * **reqq:** Number (default = 2000) The number of outstanding block requests a peer is allowed to queue in the client. The higher this number, the higher the max possible upload speed towards each peer.
 * **sequential_download** Boolean (default = false) Enable sequential download by default when adding torrents.

#### Peer Port
 * **peer_port:** Number (default = 51413)
 * **peer_port_random_high:** Number (default = 65535)
 * **peer_port_random_low:** Number (default = 49152)
 * **peer_port_random_on_start:** Boolean (default = false)
 * **port_forwarding_enabled:** Boolean (default = true) Enable [UPnP](https://en.wikipedia.org/wiki/Universal_Plug_and_Play) or [NAT-PMP](https://en.wikipedia.org/wiki/NAT_Port_Mapping_Protocol).

#### Queuing
 * **download_queue_enabled:** Boolean (default = true) When true, Retransmission will only download `download_queue_size` non-stalled torrents at once.
 * **download_queue_size:** Number (default = 5) See `download_queue_enabled`.
 * **queue_stalled_enabled:** Boolean (default = true) When true, torrents that have not shared data for `queue_stalled_minutes` are treated as 'stalled' and are not counted against the `download_queue_size` and `seed_queue_size` limits.
 * **queue_stalled_minutes:** Number (default = 30) See `queue_stalled_enabled`.
 * **seed_queue_enabled:** Boolean (default = false) When true. Retransmission will only seed `seed_queue_size` non-stalled torrents at once.
 * **seed_queue_size:** Number (default = 10) See `seed_queue_enabled`.

#### [RPC](rpc-spec.md)
 * **anti_brute_force_enabled:** Boolean (default = false) Enable per-address brute-force protection for the RPC server when `rpc_authentication_required` is enabled. Turning either setting off, or changing `rpc_username` or `rpc_password`, clears all recorded lockouts, failures, and trusted addresses, including on a settings reload (`SIGHUP`). Behind a reverse proxy every client shares the proxy's address (Retransmission never trusts `X-Forwarded-For`), so rate limiting belongs at the proxy instead. See `anti_brute_force_threshold` below.
 * **anti_brute_force_threshold:** Number (default = 100, 0 is treated as 1) Failed authentication attempts from one address (IPv6 addresses are grouped by `/64`, and IPv4-mapped IPv6 counts as IPv4) before that address is locked out for 15 minutes (HTTP 403). Requests without credentials are not counted. A successful login, or 15 minutes without a failure, clears that address's failure count. If total failures across all addresses reach twice this threshold within 10 minutes of the first one, addresses that have not logged in while protection is enabled are locked out for 10 minutes.
 * **rpc_authentication_required:** Boolean (default = false)
 * **rpc_bind_address:** String (default = "0.0.0.0") Where to listen for RPC connections
 * **rpc_enabled:** Boolean (default = true \[retransmission-daemon\], false \[others\])
 * **rpc_host_whitelist:** String (Comma-delimited list of domain names. Wildcards allowed using '\*'. Example: "*.foo.org,example.com", Default: "", Always allowed: "localhost", "localhost.", all the IP addresses. Added in v2.93)
 * **rpc_host_whitelist_enabled:** Boolean (default = true. Added in v2.93)
 * **rpc_max_request_body_size:** Number (default = 16777216, 16 MiB) Respond with HTTP 413 if the request body is larger than this number in bytes.
 * **rpc_password:** String. You can enter this in as plaintext when Retransmission is not running, and then Retransmission will salt the value on startup and re-save the salted version as a security measure. **Note:** Retransmission treats passwords starting with the character `{` as salted, so when you first create your password, the plaintext password you enter must not begin with `{`.
 * **rpc_port:** Number (default = 9091)
 * **rpc_socket_mode:** String UNIX filesystem mode for the RPC UNIX socket (default: 0750; used when `rpc_bind_address` is a UNIX socket)
 * **rpc_url:** String (default = /transmission/. Added in v2.2)
 * **rpc_username:** String
 * **rpc_whitelist:** String (Comma-delimited list of IP addresses. Wildcards allowed using '\*'. Example: "127.0.0.\*,192.168.\*.\*", Default:  "127.0.0.1,::1")
 * **rpc_whitelist_enabled:** Boolean (default = true)

#### Scheduling
 * **alt_speed_time_enabled:** Boolean (default = false)
   _Note: When enabled, this will toggle the `alt_speed_enabled` setting._
 * **alt_speed_time_begin:** Number (default = 540, in minutes from midnight, 9am)
 * **alt_speed_time_end:** Number (default = 1020, in minutes from midnight, 5pm)
 * **alt_speed_time_day:** Number/bitfield (default = 127, all days)
   * Start with 0, then for each day you want the scheduler enabled, add:
     * **Sunday**: 1 (binary: `0000001`)
     * **Monday**: 2 (binary: `0000010`)
     * **Tuesday**: 4 (binary: `0000100`)
     * **Wednesday**: 8 (binary: `0001000`)
     * **Thursday**: 16 (binary: `0010000`)
     * **Friday**: 32 (binary: `0100000`)
     * **Saturday**: 64 (binary: `1000000`)
   * Examples:
     * **Weekdays**: 62 (binary: `0111110`)
     * **Weekends**: 65 (binary: `1000001`)
     * **All Days**: 127 (binary: `1111111`)
 * **idle_seeding_limit:** Number (default = 30) Stop seeding after being idle for _N_ minutes.
 * **idle_seeding_limit_enabled:** Boolean (default = false)
 * **seed_ratio_limit:** Number (default = 2.0)
 * **seed_ratio_limited:**  Boolean (default = false)

### Legacy Options
Only keys that differ from above are listed here. These options have been replaced in newer versions of Retransmission.

#### 2.31 (and older)
 * **open-file-limit:** Number (default = 32)

#### 1.5x (and older)
##### Bandwidth
 * **download-limit:** Number (kB/s, default = 100)
 * **download-limit-enabled:** Boolean (default = false)
 * **upload-limit:** Number (kB/s, default = 100)
 * **upload-limit-enabled:** Boolean (default = false)

##### Peer Port
 * **peer-port-random-enabled:** Boolean (default = false)

#### 1.4x (and older)
##### Proxy
 * **proxy-authentication** String
 * **proxy-authentication-required:** Boolean (default = 0)
 * **proxy-port:** Number (default = 80)
 * **proxy-server:** String
 * **proxy-server-enabled:** Boolean (default = 0)
 * **proxy-type:** Number (0 = HTTP, 1 = SOCKS4, 2 = SOCKS5, default = 0)
 * **proxy-username:** String

##### Peers
 * **max-peers-global:** Number (default = 240)
 * **max-peers-per-torrent:** Number (default =  60)

#### 1.3x (and older)
##### [RPC](rpc-spec.md)
 * **rpc-access-control-list:** String (Comma-delimited list of IP addresses prefixed with "+" or "-". Wildcards allowed using '\*'. Example: "+127.0.0.\*,-192.168.\*.\*", Default:  "+127.0.0.1")

# macOS
### Overview
macOS has a standardized way of saving user preferences files using [XML](https://en.wikipedia.org/wiki/XML) format. These files are called [plist](https://en.wikipedia.org/wiki/Plist) (short for property list) files. Usually there is no need to modify these files directly, since Apple provided a [command-line tool](https://developer.apple.com/DOCUMENTATION/Darwin/Reference/ManPages/man1/defaults.1.html) to reliably change settings. You do need to restart Retransmission before these have effect.

In short:
 * To set a key: `defaults write org.retransmission.retransmission <key> <value>`
 * To reset a key: `defaults delete org.retransmission.retransmission <key>`

### Options
 * **BindInterface:** String, see `bind_interface` above.
 * **PeerSocketTOS:** Number (Default = 0)
 * **RPCHostWhitelist:** String, see `rpc_host_whitelist` above.
 * **RPCUseHostWhitelist:** Boolean, see `rpc_host_whitelist_enabled` above.
