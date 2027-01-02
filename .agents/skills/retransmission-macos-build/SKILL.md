---
name: retransmission-macos-build
description: Build the native Retransmission app or diagnose Xcode, CMake bridge, Quick Look, universal binary and incremental rebuild issues on macOS.
---

# Trace the native build

Use the [macOS prerequisites](../../../docs/Building-Transmission.md#on-macos).
From the repository root, use a dedicated DerivedData directory.

```sh
xcodebuild -project Retransmission.xcodeproj -scheme Retransmission -configuration Debug -derivedDataPath build/xcode build
```

For configuration failures, compare Xcode's effective settings with
[the core build script](../../../cmake/build-xcode-core.sh).
Check the selected SDK, architectures, deployment target and sanitizer flags.
Look in `TR_CORE_DIR` for `xcode-settings`, generated headers and the archive.
The Build core phase runs every time. Check actual compilation and linking
before calling a build redundant.

For changes to the build graph, reproduce the relevant part of the
[universal job](../../../.github/workflows/actions.yml). In one DerivedData
directory build Release+Asserts with ONLY_ACTIVE_ARCH=NO, Debug with YES,
then the original configuration again. Check archive reuse and verify that
a relevant source change still rebuilds it. Compare with a no-op rebuild
before cleaning anything.

For a universal product, run `lipo -archs` on both `Contents/MacOS/Retransmission`
and `Contents/PlugIns/QuickLookExtension.appex/Contents/MacOS/QuickLookExtension`
inside the app. Expect arm64 and x86_64. Report the Xcode version and
configuration. Separate build verification from observed GUI behavior.
