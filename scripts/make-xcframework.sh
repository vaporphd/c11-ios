#!/usr/bin/env bash
# Build a universal XCFramework from the static library.
set -euo pipefail
cd "$(dirname "$0")/.."

OUT="${1:-build/xcframework}"
rm -rf "$OUT" build/xc-*
for arch in arm64 x86_64; do
    cmake -S . -B "build/xc-$arch" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="$arch" >/dev/null
    cmake --build "build/xc-$arch" --target c11_ios >/dev/null
done

mkdir -p "$OUT/headers" "$OUT/lib"
cp include/c11_ios.h "$OUT/headers/"
lipo -create build/xc-arm64/libc11_ios.a build/xc-x86_64/libc11_ios.a \
    -output "$OUT/lib/libc11_ios.a"
echo "static library: $OUT/lib/libc11_ios.a"
