# 1. General help #
New to Retransmission?
  * Try the help in Retransmission's "Help" menu.
  * simplehelp.net has an introduction for [Transmission on Macs](https://www.simplehelp.net/2008/07/17/how-to-use-transmission-as-your-bittorrent-client-os-x/).
  * Jun Azua has an introduction for [Transmission GUI on Linux](https://www.junauza.com/2009/01/how-to-use-bittorrent-in-linux.html).
  * Running Retransmission [without a GUI](./Headless-Usage.md)
  * Using Retransmission [from a web browser](./Web-Interface.md)

Want to learn more?
  * Visit our [forums](https://forum.retransmission.org/)
  * Visit our [IRC](https://en.wikipedia.org/wiki/IRC) channel: [#transmission on Libera.Chat](https://web.libera.chat/#transmission)
  * Follow us on [Twitter](https://twitter.com/transmissionbt)

Want to contribute?

Much of this documentation is out-of-date or could be improved. Pull requests are greatly appreciated!
# 2. FAQ #
* Q: Can I download a torrent's pieces in order?

  A: Yes, since Transmission 4.1.0. Use the [configuration option](./Editing-Configuration-Files.md) "sequential_download": true to enable it for newly added torrents. For a single torrent, use `retransmission-remote --sequential-download` or the `sequential_download` argument of the [RPC](rpc-spec.md) `torrent_set` method.
* [Why are my speeds so slow?](./Why-Are-My-Speeds-So-Slow.md)
* [Why is my port closed?](./Why-is-my-port-closed.md)
* Q: How can I prevent the fragmentation of my downloaded files? 

  A: Use the [configuration option](./Editing-Configuration-Files.md) "preallocation": 2. On Linux and macOS, the default of 1 already avoids most fragmentation.
# 3. More documentation #
 * [Configuration files](./Configuration-Files.md)
 * [Editing configuration files](./Editing-Configuration-Files.md)
 * [Environment variables](Environment-Variables.md)
 * [Extending Retransmission using scripts](./Scripts.md)
 * [Blocklists](./Blocklists.md)
 * [How to build Retransmission](Building-Transmission.md)
 * [How to sign releases](Signing-Releases.md)
 * [RPC protocol specification](rpc-spec.md)
 * [Retransmission's Peer ID and User-Agent headers](Peer-ID-and-User-Agent.md)
 * [Peer status text explained](Peer-Status-Text.md)
 * [Securing Transmission's RPC interface with an open-source reverse proxy (External Link)](https://www.pomerium.com/docs/guides/transmission)

# 3. Report a problem / request a feature #
  * [Check](https://github.com/retransmission/retransmission/issues) whether the problem has already been reported.
  * If you do not see a ticket matching your problem or feature, then [add a new ticket](https://github.com/retransmission/retransmission/issues/new).
  * If you _do_ see an existing ticket, please add a comment there. The more users are interested in a ticket, the higher its priority.

# 4. For contributors #
Retransmission is a volunteer project and welcomes help.
Please contact us if you are interested in supporting Retransmission in any of the following ways:

  * Code contribution
  * Testing
  * [Language translations](Translating.md)
  * Bug and request management
  * Documentation and Wiki editing
  * [Donations](https://retransmission.org/donate)
  * If you want to alert us of a security vulnerability, please email security@retransmission.org. Please note that general support questions belong on the forum, and will be ignored if sent to this email address.
