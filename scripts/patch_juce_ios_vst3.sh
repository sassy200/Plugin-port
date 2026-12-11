#!/usr/bin/env bash
set -e

JUCE_DIR="$1"
FORMAT_DIR="$JUCE_DIR/modules/juce_audio_processors/format_types"
CPP_FILE="$FORMAT_DIR/juce_VST3PluginFormat.cpp"
MODULE_CPP="$JUCE_DIR/modules/juce_audio_processors/juce_audio_processors.cpp"

echo "Patching JUCE 8 VST3 host for iOS..."

python3 - <<EOF
with open("$CPP_FILE", "r") as f:
    code = f.read()

# Enable macOS CFBundle/dlopen loading path on iOS
code = code.replace("#if JUCE_MAC", "#if JUCE_MAC || JUCE_IOS")
code = code.replace("#if ! JUCE_MAC", "#if ! (JUCE_MAC || JUCE_IOS)")

with open("$CPP_FILE", "w") as f:
    f.write(code)

# Also ensure juce_audio_processors.cpp includes the VST3 hosting implementation on iOS
with open("$MODULE_CPP", "r") as f:
    mod_code = f.read()

mod_code = mod_code.replace("#if JUCE_PLUGINHOST_VST3 && (JUCE_MAC || JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD)",
                            "#if JUCE_PLUGINHOST_VST3 && (JUCE_MAC || JUCE_IOS || JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD)")

with open("$MODULE_CPP", "w") as f:
    f.write(mod_code)
EOF

echo "JUCE 8 iOS VST3 patch applied successfully."
