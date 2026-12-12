#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "MachOUserLoader.h"

class EmulatedVST3PluginFormat : public juce::AudioPluginFormat
{
public:
    EmulatedVST3PluginFormat() = default;
    ~EmulatedVST3PluginFormat() override = default;

    juce::String getName() const override { return "VST3-Emulated"; }
    bool fileMightContainThisPluginType (const juce::String& fileOrIdentifier) override;
    void findAllTypesForFile (juce::OwnedArray<juce::PluginDescription>& results, const juce::String& fileOrIdentifier) override;
    bool doesPluginStillExist (const juce::PluginDescription& desc) override;
    juce::String getNameOfPluginFromIdentifier (const juce::String& fileOrIdentifier) override;
    bool pluginNeedsRescanning (const juce::PluginDescription&) override { return false; }
    juce::StringArray searchPathsForPlugins (const juce::FileSearchPath&, bool, bool) override { return {}; }
    juce::FileSearchPath getDefaultLocationsToSearch() override { return {}; }
    bool canScanForPlugins() const override { return false; }
    bool isTrivialToScan() const override { return false; }

protected:
    void createPluginInstance (const juce::PluginDescription& desc,
                               double initialSampleRate,
                               int initialBufferSize,
                               PluginCreationCallback callback) override;
    bool requiresUnblockedMessageThreadDuringCreation (const juce::PluginDescription&) const override { return false; }
};
