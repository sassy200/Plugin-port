#!/usr/bin/env bash
set -e

ROOT_DIR="$(pwd)"
SRC_DIR="$ROOT_DIR/third_party/unicorn_src"
BUILD_DIR="$ROOT_DIR/third_party/unicorn_build"
OUT_DIR="$ROOT_DIR/third_party/unicorn_ios"

if [ ! -d "$SRC_DIR" ]; then
  echo "Cloning Unicorn (TCI fork)..."
  git clone --depth 1 https://github.com/justjake/unicorn.git "$SRC_DIR"
fi

echo "Patching Unicorn CMake & qemu/configure for iOS arm64 TCI (No-JIT)..."
python3 - <<EOF
with open("$SRC_DIR/CMakeLists.txt", "r") as f:
    cm = f.read()

# Respect single arm64 architecture for iOS
cm = cm.replace('set(CMAKE_OSX_ARCHITECTURES "x86_64;arm64")', 'set(CMAKE_OSX_ARCHITECTURES "arm64")')
# Enable TCI target arch for iOS instead of only Emscripten
cm = cm.replace('elseif(EMSCRIPTEN AND UNICORN_TCG_INTERPRETER)', 'elseif(UNICORN_TCG_INTERPRETER)')

with open("$SRC_DIR/CMakeLists.txt", "w") as f:
    f.write(cm)

with open("$SRC_DIR/qemu/configure", "r") as f:
    cfg = f.read()

# Remove macOS-only IOKit from configure link test when targeting iOS SDK
cfg = cfg.replace('-framework IOKit', '')
cfg = cfg.replace('-F/System/Library/Frameworks -framework', '')

with open("$SRC_DIR/qemu/configure", "w") as f:
    f.write(cfg)
EOF

IOS_SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
export ARCHFLAGS="-arch arm64"

cmake -S "$SRC_DIR" -B "$BUILD_DIR" \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT="$IOS_SDK" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=OFF \
  -DUNICORN_ARCH=aarch64 \
  -DUNICORN_TCG_INTERPRETER=ON \
  -DUNICORN_BUILD_TESTS=OFF \
  -DUNICORN_INSTALL=OFF

cmake --build "$BUILD_DIR" --config Release -j "$(sysctl -n hw.ncpu)"

mkdir -p "$OUT_DIR/lib" "$OUT_DIR/include"
cp -R "$SRC_DIR/include/"* "$OUT_DIR/include/"
find "$BUILD_DIR" -name "*.a" -exec cp {} "$OUT_DIR/lib/" \;

echo "Unicorn TCI iOS arm64 static libraries built in $OUT_DIR"
ls -la "$OUT_DIR/lib"
