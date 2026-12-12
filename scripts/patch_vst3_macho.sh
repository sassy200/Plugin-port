#!/usr/bin/env bash
set -e

SRC_DIR="$1"
DEST_DIR="$2"
STUB_RPATH="@rpath/AppKitStub.framework/AppKitStub"

mkdir -p "$DEST_DIR"

if [ ! -d "$SRC_DIR" ]; then
  echo "No PluginsToBundle directory found at $SRC_DIR, skipping."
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
        echo "--> Patching Mach-O binary: $(basename "$BIN")"

        if lipo -info "$BIN" | grep -q "Architectures in the fat file"; then
          lipo -thin arm64 "$BIN" -output "${BIN}.arm64"
          mv "${BIN}.arm64" "$BIN"
        fi

        if otool -L "$BIN" | grep -q "AppKit.framework"; then
          install_name_tool -change /System/Library/Frameworks/AppKit.framework/Versions/C/AppKit "$STUB_RPATH" "$BIN" 2>/dev/null || true
          install_name_tool -change /System/Library/Frameworks/AppKit.framework/AppKit "$STUB_RPATH" "$BIN" 2>/dev/null || true
        fi
        if otool -L "$BIN" | grep -q "Cocoa.framework"; then
          install_name_tool -change /System/Library/Frameworks/Cocoa.framework/Versions/A/Cocoa "$STUB_RPATH" "$BIN" 2>/dev/null || true
          install_name_tool -change /System/Library/Frameworks/Cocoa.framework/Cocoa "$STUB_RPATH" "$BIN" 2>/dev/null || true
        fi

        install_name_tool -add_rpath "@executable_path/Frameworks" "$BIN" 2>/dev/null || true
        install_name_tool -add_rpath "@loader_path/../../../../Frameworks" "$BIN" 2>/dev/null || true

        vtool -set-build-version ios 15.0 15.0 -replace -output "${BIN}.patched" "$BIN"
        mv "${BIN}.patched" "$BIN"
        chmod +x "$BIN"

        codesign -f -s - "$BIN"
      fi
    done
  fi
done
