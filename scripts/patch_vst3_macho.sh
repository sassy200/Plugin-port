#!/usr/bin/env bash
set -e

SRC_DIR="$1"
DEST_DIR="$2"

mkdir -p "$DEST_DIR"

if [ ! -d "$SRC_DIR" ]; then
  echo "No PluginsToBundle directory found, skipping."
  exit 0
fi

find "$SRC_DIR" -maxdepth 2 -name "*.vst3" | while read -r VST_BUNDLE; do
  NAME=$(basename "$VST_BUNDLE")
  echo "Processing $NAME for iOS..."
  cp -R "$VST_BUNDLE" "$DEST_DIR/$NAME"

  MACOS_BIN_DIR="$DEST_DIR/$NAME/Contents/MacOS"
  if [ -d "$MACOS_BIN_DIR" ]; then
    for BIN in "$MACOS_BIN_DIR"/*; do
      if [ -f "$BIN" ]; then
        echo "Patching Mach-O build version on $BIN -> iOS 15.0"
        # Extract arm64 slice if universal binary
        if lipo -info "$BIN" | grep -q "Architectures in the fat file"; then
          lipo -thin arm64 "$BIN" -output "${BIN}.arm64"
          mv "${BIN}.arm64" "$BIN"
        fi
        # Rewrite LC_BUILD_VERSION from macOS to iOS
        vtool -set-build-version ios 15.0 15.0 -replace -output "${BIN}.patched" "$BIN"
        mv "${BIN}.patched" "$BIN"
        chmod +x "$BIN"
      fi
    done
  fi
done
