# Developing the native macOS app

Follow the [macOS build guide](../docs/Building-Transmission.md#on-macos)
for prerequisites and the Xcode command. Open the **Retransmission** scheme
in `Retransmission.xcodeproj` at the repository root. Its app product is
`Retransmission.app`.

## Follow a UI update

[LaunchDelegate](App/main.mm) handles launch alerts and keeps
[Controller](App/Controller.mm) alive for the lifetime of the app.
Controller creates the embedded core session and closes it on quit.
[Torrent](App/Torrent.mm) wraps a core torrent handle.

For a stale row or an incorrect queue position, follow the timer path
in Controller.

1. `updateUIFromTimer` skips a tick if the previous timer request is pending.
2. `requestStats:` collects stats asynchronously on the core thread.
   It checks for shutdown before the request and again on the main queue.
   The session may have closed while the reply was in flight.
3. `statsArrived:` updates the Torrent objects and checks for queue changes.
   Include torrents in open Add windows when debugging this step. They can
   already belong to the session before appearing in the main list.

For Finder previews, start in the separate [Quick Look extension](QuickLookExtension/PreviewProvider.mm).

## Follow a build

The **Build core** phase runs [build-xcode-core.sh](../cmake/build-xcode-core.sh).
The script passes the selected SDK, architectures, deployment target and
sanitizer flags to CMake. It maps Xcode's `Release+Asserts` configuration
to `RelWithDebInfo`.

- [Project settings](Configs/Project/Project.Common.xcconfig) define
  `TR_CORE_DIR` under Xcode's configuration-specific intermediates.
  Look there for `CoreConfig.h` and `libtransmission-xcode.a`.
- [Target settings](Configs/Targets/) separate the app and extension.
- Add core sources to [the core source list](../libtransmission/CMakeLists.txt).
  [XcodeCore.cmake](../cmake/XcodeCore.cmake) describes the Xcode build products.

The build phase runs on every build. To diagnose unnecessary work,
repeat the same build with the same DerivedData and inspect the compiler
and linker invocations. Then change one source file and repeat. For a
configuration change, switch back to the original configuration and
check whether Xcode reuses its core archive.

## Check behavior

Use a separate test account with disposable downloads. The app reads
NSUserDefaults as well as the core configuration directory, so setting
`RETRANSMISSION_HOME` alone leaves preferences shared.

For a queue change, move one row and then multiple selected rows in
queue order. Check the order after a refresh and after relaunch.
If a drag fails, record whether the destination accepted the drop
and repeat on the base revision with the same data.
