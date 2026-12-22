#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT_DIR="$ROOT_DIR/ThirdParty/Opus"
WORK_DIR="$ROOT_DIR/.opus-build"

rm -rf "$OUT_DIR" "$WORK_DIR"
mkdir -p "$OUT_DIR/include/opus" "$OUT_DIR/lib" "$WORK_DIR"

echo "Cloning xiph/opus v1.5.2..."
git clone --depth 1 --branch v1.5.2 https://github.com/xiph/opus.git "$WORK_DIR/src"

echo "Configuring libopus for iphoneos arm64..."
cmake -S "$WORK_DIR/src" -B "$WORK_DIR/build" \
  -G Xcode \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DOPUS_BUILD_PROGRAMS=OFF \
  -DOPUS_BUILD_TESTING=OFF \
  -DOPUS_BUILD_SHARED_LIBRARY=OFF \
  -DOPUS_INSTALL_PKG_CONFIG_MODULE=OFF \
  -DOPUS_INSTALL_CMAKE_CONFIG_MODULE=OFF

echo "Building libopus.a (Release, iphoneos)..."
cmake --build "$WORK_DIR/build" --config Release -- -sdk iphoneos CODE_SIGNING_ALLOWED=NO

LIB_PATH="$(find "$WORK_DIR/build" -name 'libopus.a' -print -quit)"
if [[ -z "$LIB_PATH" ]]; then
  echo "ERROR: libopus.a not found after build" >&2
  exit 1
fi

cp "$LIB_PATH" "$OUT_DIR/lib/libopus.a"
cp "$WORK_DIR/src/include/"*.h "$OUT_DIR/include/opus/"

rm -rf "$WORK_DIR"
echo "Successfully built $OUT_DIR/lib/libopus.a"
