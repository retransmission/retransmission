#!/bin/bash
set -euo pipefail

app=$1
keychain=$2
identity=$(security find-identity -v -p codesigning "$keychain" | awk '/"Developer ID Application: / {print $2}')
if [[ ! $identity =~ ^[[:xdigit:]]{40}$ ]]; then
    echo "Expected exactly one valid Developer ID Application identity" >&2
    exit 1
fi

sign() {
    codesign --force --timestamp --options runtime --keychain "$keychain" --sign "$identity" "$@"
}

# Each bundle seals the signatures of the code inside it.
framework="$app/Contents/Frameworks/Sparkle.framework"
sparkle="$framework/Versions/Current"
sign "$sparkle/Autoupdate"
sign "$sparkle/Updater.app"
sign "$sparkle/XPCServices/Downloader.xpc"
sign "$sparkle/XPCServices/Installer.xpc"
sign "$framework"
sign --entitlements macosx/QuickLookExtension/QuickLookExtension.entitlements "$app/Contents/PlugIns/QuickLookExtension.appex"
sign --entitlements macosx/App/Transmission.entitlements "$app"
codesign --verify --deep --strict --verbose=2 "$app"
