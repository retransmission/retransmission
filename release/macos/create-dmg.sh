#!/bin/bash
set -euo pipefail

tools=$(dirname "$0")
app=$1
output=$2

npm ci --prefix "$tools" --no-audit --no-fund
# Only the release workflow signs the finished image.
"$tools/node_modules/.bin/create-dmg" "$app" "$RUNNER_TEMP" --no-code-sign --no-version-in-filename
mv "$RUNNER_TEMP/Retransmission.dmg" "$output"
