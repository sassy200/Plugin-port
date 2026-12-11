#pragma once
#include "PluginProcessor.h"

class OpenVSTHostEditor : public juce::AudioProcessorEditor
{
public:
    explicit OpenVSTHostEditor (OpenVSTHostProcessor&);
    ~OpenVSTHostEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

private:
    OpenVSTHostProcessor& audioProcessor;

    juce::ComboBox pluginSelector;
    juce::TextButton scanButton { "Scan" };
    juce::TextButton importZipButton { "Import .zip" };
    juce::ToggleButton genericToggle { "Sliders" };
    juce::Label statusLabel;

    std::unique_ptr<juce::AudioProcessorEditor> hostedPluginEditor;
    std::unique_ptr<juce::UIViewComponent> nativeHostViewComponent;
    std::unique_ptr<juce::FileChooser> fileChooser;

    void refreshPluginDropdown();
    void rebuildHostedEditor();
    void importZipBundle();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (OpenVSTHostEditor)
};
