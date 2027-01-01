A blocklist is third-party list of peer addresses to block. This can be used to block peers whose addresses are believed to belong to spyware or malware manufacturers.

## What blocklist does Retransmission use? ##
Retransmission supports the [P2P plaintext format](https://en.wikipedia.org/wiki/PeerGuardian#P2P_plaintext_format), which is used by PeerGuardian, Bluetack, Vuze, ProtoWall, and KTorrent, and the DAT format, which was originally made popular by eMule.

The Retransmission Project does not evaluate or endorse any specific blocklists. If you do not know what blocklist to use, you might [read about some third-party blocklists](https://www.google.com/search?q=blocklist+url) and evaluate them on your own.

If "Enable automatic updates" is enabled, Retransmission will periodically refresh its copy of your blocklist from the specified URL.

When you press the "Update Blocklist" button, Retransmission will download a new copy of your blocklist.

## Adding other blocklists ##
Retransmission stores blocklists in a folder named `blocklists` in its [configuration folder](Configuration-Files.md).

In that directory, files ending in ".bin" are blocklists that Retransmission has parsed into a binary format suitable for quick lookups.  When Retransmission starts, it scans this directory for files not ending in ".bin" and tries to parse them.  So to add another blocklist, all you have to do is put it in this directory and restart Retransmission. Text and gzip formats are supported.

## Using blocklists in retransmission-daemon ##
retransmission-daemon does not have an "update blocklist" button, so its users have two options. They can either copy blocklists from retransmission-gtk's directory to retransmission-daemon's directory, or they can download a blocklist by hand, uncompress it, and place it in the daemon's `blocklists` folder. In both cases, the daemon's [settings.json file](Configuration-Files.md) will need to be edited to set "blocklist_enabled" to "true".

In both cases the daemon is unaware of blocklist updates. Only when it starts it creates new .bin files.

There is a third option: add the blocklist URL in settings.json (only one blocklist is allowed), and use retransmission-remote to tell the daemon to update it periodically.

settings.json snippet:
```json
"blocklist_enabled": true,
"blocklist_url": "http://www.example.com/blocklist",
```

Manual update example:
```console
$ retransmission-remote -n admin:password --blocklist-update
localhost:9091/transmission/rpc/ responded: "success"
```
