#!/bin/bash
set -euo pipefail

keychain="$RUNNER_TEMP/signing.keychain-db"
pass=$(openssl rand -hex 32)
umask 077
trap 'security delete-keychain "$keychain"; rm -f "$RUNNER_TEMP/signing.p12"' EXIT
security create-keychain -p "$pass" "$keychain"
security unlock-keychain -p "$pass" "$keychain"
printf '%s' "$CERTIFICATE" | base64 -D > "$RUNNER_TEMP/signing.p12"
security import "$RUNNER_TEMP/signing.p12" -k "$keychain" -P "$PASSWORD" -T /usr/bin/codesign
security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$pass" "$keychain"

identity=$(security find-identity -v -p codesigning "$keychain" | awk '/"Developer ID Application: / {print $2}')
if [[ ! $identity =~ ^[[:xdigit:]]{40}$ ]]; then
    echo "Expected exactly one valid Developer ID Application identity" >&2
    exit 1
fi

if [[ $1 == *.dmg ]]; then
    codesign --timestamp --keychain "$keychain" --sign "$identity" "$1"
    exit
fi

app=$1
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
