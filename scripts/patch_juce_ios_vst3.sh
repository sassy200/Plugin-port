#!/usr/bin/env bash
set -e

JUCE_DIR="$1"
VST3_FILE="$JUCE_DIR/modules/juce_audio_processors/format_types/juce_VST3PluginFormat.mm"
HEADERS_FILE="$JUCE_DIR/modules/juce_audio_processors/format_types/juce_VST3Headers.h"

echo "Patching JUCE VST3 host for iOS..."

# Allow VST3 hosting compilation on iOS
python3 - <<EOF
with open("$VST3_FILE", "r") as f:
    code = f.read()

# Enable macOS-style CFBundle loading on iOS while guarding out NSView/AppKit
code = code.replace("#if JUCE_MAC", "#if JUCE_MAC || JUCE_IOS")
code = code.replace("#if ! JUCE_MAC", "#if ! (JUCE_MAC || JUCE_IOS)")

# Strip AppKit NSView embedding on iOS (we use GenericAudioProcessorEditor instead)
appkit_guard = """
#if JUCE_IOS
struct NSView;
#endif
"""
code = appkit_guard + code

with open("$VST3_FILE", "w") as f:
    f.write(code)
EOF

echo "JUCE iOS VST3 patch applied."
