#!/usr/bin/env bash
# Diff the device list from go-ios and c11-ios. Read-only, safe to run while
# the stand holds the phone.
set -euo pipefail
cd "$(dirname "$0")/.."

GO_IOS_BIN="${GO_IOS_BIN:-go-ios}"
LIST_BIN="${LIST_BIN:-build/c11-ios-list}"

[ -x "$LIST_BIN" ] || { echo "build first: make" >&2; exit 1; }
command -v "$GO_IOS_BIN" >/dev/null || { echo "go-ios not found: $GO_IOS_BIN" >&2; exit 1; }

# usbmuxd reports one entry per connection (USB and network); compare sets.
go_list=$("$GO_IOS_BIN" list | python3 -c 'import sys,json;print("\n".join(sorted(set(json.load(sys.stdin)["deviceList"]))))')
c_list=$("$LIST_BIN" --json | python3 -c 'import sys,json;print("\n".join(sorted({d["udid"] for d in json.load(sys.stdin)})))')

if [ "$go_list" != "$c_list" ]; then
    echo "MISMATCH" >&2
    diff <(printf '%s\n' "$go_list") <(printf '%s\n' "$c_list") >&2 || true
    exit 1
fi
echo "match: $(printf '%s\n' "$c_list" | wc -l | tr -d ' ') device(s)"
