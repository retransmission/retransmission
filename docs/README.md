# Retransmission documentation

## Using Retransmission

- [Find configuration files](Configuration-Files.md) or [edit settings](Editing-Configuration-Files.md)
- [Read peer status flags](Peer-Status-Text.md) and [manage blocklists](Blocklists.md)
- [Troubleshoot slow transfers](Why-Are-My-Speeds-So-Slow.md) or [blocked traffic](Blocked-Traffic.md)
- [Diagnose a closed port](Why-is-my-port-closed.md) and [set up port forwarding](Port-Forwarding-Guide.md)
- [Why does Retransmission download parts of files I skipped?](Transmission-is-Downloading-Files-I-Asked-It-To-Not-Download.md)

### Can I download pieces in order?

Set `"sequential_download": true` in the [configuration file](Editing-Configuration-Files.md)
for newly added torrents. For a single torrent, use `retransmission-remote`
with `--sequential-download` or set `sequential_download` through the
[`torrent_set` RPC method](rpc-spec.md).

### How can I reduce file fragmentation?

The default [preallocation setting](Editing-Configuration-Files.md) of `1`
already reserves space on supported Linux and macOS filesystems.
Set `"preallocation": 2` to reserve all space up front. This can take
longer for large files.

## Running a server

- [Run the daemon without a GUI](Headless-Usage.md)
- [Control Retransmission from a browser](Web-Interface.md)
- [Configure environment variables](Environment-Variables.md)
- [Automate Retransmission with scripts](Scripts.md)

## Developing Retransmission

- [Start contributing](../CONTRIBUTING.md) and [explore the architecture](Transmission-Architecture.md)
- [Build from source](Building-Transmission.md) or [test a pull request](Testing-Transmission.md)
- [Work on the web client](../web/README.md)
- [Profile transfer performance](../tools/profiling/README.md)
- [Translate the interface](Translating.md)

## Integrating with Retransmission

- [RPC protocol specification](rpc-spec.md)
- [Peer ID and User-Agent headers](Peer-ID-and-User-Agent.md)
- [Torrent resume file format](Transmission-Resume-Files.md)

## Maintaining Retransmission

- [Sign Windows releases](Signing-Releases.md)
- [Manage CI caches](../.github/CACHE_POLICY.md)
- [Browse release notes](../news/)
- Historical Transmission references for [older releases](Previous-Releases.md) and [release notes](Release-Notes.md)

## Getting help and reporting problems

Ask for help on the [forum](https://forum.retransmission.org/) or in
[#transmission on Libera.Chat](https://web.libera.chat/#transmission).

[Search existing issues](https://github.com/retransmission/retransmission/issues)
before [reporting a bug](Bug-Submission.md) or
[requesting a feature](https://github.com/retransmission/retransmission/issues/new/choose).
If an issue already exists, add your findings there.

Report security vulnerabilities privately to [security@retransmission.org](mailto:security@retransmission.org).

You can also support the project with a [donation](https://retransmission.org/donate).
