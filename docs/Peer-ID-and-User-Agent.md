## Peer-ID

Retransmission's peer-ids follow Azureus' style with code `RE`. The peer-id prefix is `-RE????-`, where `????` are four bytes encoding the client's version. Earlier versions inherited Transmission's `TR` code and changed encoding over time.

### Current scheme

Retransmission peer-ids are formatted `-REXYZR-` where `X`, `Y`, `Z` are [base62](https://en.wikipedia.org/wiki/Base62) major, minor, patch version numbers, and `R` is one of `0` (stable release), `B` (beta release), or `Z` (dev build). For example:

* `-RE42aZ-` &mdash; 4.2.36 Dev
* `-RE420B-` &mdash; 4.2.0 Beta
* `-RE4A00-` &mdash; 4.10.0

Transmission uses the same version encoding with prefix `-TR`. The suffix scheme was changed after Transmission 3.00 for consistency with other clients.

### 0.80 up to 3.00

From version 0.80 up to 3.00, Transmission's peer-ids were formatted `-TRXYYR-`, where `X` was one base10 digit for the major version and `YY` were two base10 digits for the minor version. `R` was a suffix denoting a stable release (`0`), nightly build (`Z`), or prerelease beta (`X`). For example:

* `-TR133Z-` &mdash; Nightly build between 1.33 and 1.34
* `-TR133X-` &mdash; 1.34 Beta
* `-TR1330-` &mdash; 1.33

Rationale at the time: this differentiates between official and unofficial releases in a way which is easy for trackers to detect with simple string comparison. An official release (`-TR1330-`) is lexicographically smaller than its post-release unsupported versions (`-TR133Z-` and `-TR133X-`), which in turn are lexicographically smaller than the next official release (`-TR1340-`).

### Before 0.80

Before 0.80, Transmission used two base10 digits for the major version and two base10 digits for the minor version. For example:

* `-TR0072-` &mdash; 0.72
* `-TR0006-` &mdash; 0.6

## User-Agent

Retransmission's HTTP `User-Agent` header uses the semantic version format `<name>/<version>` (matching `SHORT_VERSION_STRING`). For example:

* `Retransmission/4.2.0-dev` &mdash; Dev build
* `Retransmission/4.2.0-beta.1` &mdash; Beta release
* `Retransmission/4.2.0` &mdash; Official 4.2.0 release

In the BEP 10 extension handshake, the `v` field sends the same name and version separated by a space (e.g. `Retransmission 4.2.0-dev`).
