#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_utils/juce_audio_utils.h>

class OpenVSTHostProcessor : public juce::AudioProcessor
{
public:
    OpenVSTHostProcessor();
    ~OpenVSTHostProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return "Default"; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    void scanAvailablePlugins();
    void loadPluginByIndex (int index);
    juce::StringArray getDiscoveredPluginNames() const;
    juce::AudioPluginInstance* getHostedPlugin() const { return hostedPlugin.get(); }
    juce::String getStatusMessage() const { return statusMessage; }
    juce::File getSharedPluginDirectory() const;

    std::function<void()> onPluginLoaded;

private:
    juce::AudioPluginFormatManager formatManager;
    juce::KnownPluginList knownPluginList;
    std::unique_ptr<juce::AudioPluginInstance> hostedPlugin;

    juce::String statusMessage { "Ready. Import a patched .zip or select a bundled VST3." };
    juce::CriticalSection pluginLock;
    double currentSampleRate = 44100.0;
    int currentBlockSize = 512;

    juce::String detectAppGroupIdFromProvisioning() const;
    bool validateVST3BundleForiOS (const juce::File& vst3Bundle, juce::String& outReason) const;
    bool validateMachOBinaryForiOS (const juce::File& binaryFile, juce::String& outReason) const;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (OpenVSTHostProcessor)
};
