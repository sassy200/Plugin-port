#pragma once
#include "PluginProcessor.h"

class OpenVSTHostEditor : public juce::AudioProcessorEditor
{
public:
    explicit OpenVSTHostEditor (OpenVSTHostProcessor&);
    ~OpenVSTHostEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;
    void refreshPluginDropdown();
    void rebuildHostedEditor();
    void handlePickedZipPath (const juce::String& localZipPath);

private:
    OpenVSTHostProcessor& audioProcessor;

    juce::ComboBox pluginSelector;
    juce::TextButton scanButton { "Scan" };
    juce::TextButton importZipButton { "Import Zip" };
    juce::ToggleButton genericToggle { "Generic UI" };
    juce::Label statusLabel;

    std::unique_ptr<juce::AudioProcessorEditor> hostedPluginEditor;
    std::unique_ptr<juce::UIViewComponent> nativeHostViewComponent;

    void importZipBundle();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (OpenVSTHostEditor)
};
