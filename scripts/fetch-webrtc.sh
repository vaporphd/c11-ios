#!/bin/sh
# Downloads the macOS slice of the prebuilt WebRTC framework into build/webrtc.
# The binary is not committed (build/ is ignored). BSD licence, see the
# framework's LICENSE inside the archive.
set -eu

VERSION=${WEBRTC_VERSION:-138.0.0}
DEST=${1:-build/webrtc}
TAG="M$(echo "$VERSION" | cut -d. -f1)"
URL="https://github.com/stasel/WebRTC/releases/download/${VERSION}/WebRTC-${TAG}.xcframework.zip"

if [ -d "$DEST/WebRTC.framework" ]; then
    echo "webrtc: $DEST/WebRTC.framework already present"
    exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
echo "webrtc: downloading $URL"
curl -fL --retry 3 -o "$tmp/webrtc.zip" "$URL"
unzip -q "$tmp/webrtc.zip" -d "$tmp"
mkdir -p "$DEST"
cp -R "$tmp/WebRTC.xcframework/macos-x86_64_arm64/WebRTC.framework" "$DEST/"
echo "webrtc: installed $DEST/WebRTC.framework"
