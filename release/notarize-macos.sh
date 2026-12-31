#!/bin/bash
set -euo pipefail

key="$RUNNER_TEMP/AuthKey.p8"
trap 'rm -f "$key"' EXIT
(umask 077 && printf '%s\n' "$API_KEY" > "$key")
auth=(--key "$key" --key-id "$KEY_ID" --issuer "$ISSUER")
result="$RUNNER_TEMP/result.json"

case $1 in
    submit)
        xcrun notarytool submit "$2" "${auth[@]}" --no-wait --output-format json | tee "$result"
        id=$(plutil -extract id raw "$result")
        echo "submission_id=$id" >> "$GITHUB_OUTPUT"
        echo "Apple submission ID: $id" >> "$GITHUB_STEP_SUMMARY"
        ;;
    check)
        id=${2:?Missing Apple submission ID}
        # A timeout can leave wait without a JSON response. Apple keeps processing the submission.
        if ! xcrun notarytool wait "$id" "${auth[@]}" --timeout 5m --output-format json | tee "$result" || [[ ! -s $result ]]; then
            xcrun notarytool info "$id" "${auth[@]}" --output-format json | tee "$result"
        fi
        status=$(plutil -extract status raw "$result")
        echo "Apple submission $id — $status" >> "$GITHUB_STEP_SUMMARY"
        case $status in
            Accepted) ;;
            "In Progress")
                echo "::error::Apple is still processing $id. Choose Re-run failed jobs later to check again."
                exit 1
                ;;
            *)
                xcrun notarytool log "$id" "${auth[@]}"
                exit 1
                ;;
        esac
        ;;
    *) exit 2 ;;
esac
