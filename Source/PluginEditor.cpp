#include "PluginEditor.h"

OpenVSTHostEditor::OpenVSTHostEditor (OpenVSTHostProcessor& p)
    : AudioProcessorEditor (&p), audioProcessor (p)
{
    addAndMakeVisible (pluginSelector);
    pluginSelector.setTextWhenNothingSelected ("Select a VST3 Plugin...");
    pluginSelector.onChange = [this]
    {
        int idx = pluginSelector.getSelectedItemIndex();
        if (idx >= 0)
        {
            audioProcessor.loadPluginByIndex (idx);
            statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
            rebuildHostedEditor();
        }
    };

    addAndMakeVisible (scanButton);
    scanButton.onClick = [this]
    {
        audioProcessor.scanAvailablePlugins();
        refreshPluginDropdown();
        statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    };

    addAndMakeVisible (importZipButton);
    importZipButton.onClick = [this] { importZipBundle(); };

    addAndMakeVisible (statusLabel);
    statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    statusLabel.setJustificationType (juce::Justification::centredLeft);

    audioProcessor.onPluginLoaded = [this]
    {
        juce::MessageManager::callAsync ([this] { rebuildHostedEditor(); });
    };

    refreshPluginDropdown();
    rebuildHostedEditor();

    setSize (420, 600);
}

OpenVSTHostEditor::~OpenVSTHostEditor()
{
    audioProcessor.onPluginLoaded = nullptr;
    hostedPluginEditor.reset();
}

void OpenVSTHostEditor::refreshPluginDropdown()
{
    pluginSelector.clear (juce::dontSendNotification);
    auto names = audioProcessor.getDiscoveredPluginNames();
    for (int i = 0; i < names.size(); ++i)
        pluginSelector.addItem (names[i], i + 1);
}

void OpenVSTHostEditor::rebuildHostedEditor()
{
    hostedPluginEditor.reset();

    if (auto* plugin = audioProcessor.getHostedPlugin())
    {
        // Use JUCE's touch-friendly GenericAudioProcessorEditor to avoid macOS AppKit crashes
        hostedPluginEditor = std::make_unique<juce::GenericAudioProcessorEditor> (*plugin);
        addAndMakeVisible (hostedPluginEditor.get());
        resized();
    }
}

void OpenVSTHostEditor::importZipBundle()
{
    fileChooser = std::make_unique<juce::FileChooser> ("Select zipped .vst3 bundle", juce::File(), "*.zip");
    auto flags = juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles;

    fileChooser->launchAsync (flags, [this] (const juce::FileChooser& fc)
    {
        auto file = fc.getResult();
        if (! file.existsAsFile())
            return;

        juce::ZipFile zip (file);
        auto targetDir = audioProcessor.getSharedPluginDirectory();
        auto result = zip.uncompressTo (targetDir, true);

        if (result.wasOk())
        {
            audioProcessor.scanAvailablePlugins();
            refreshPluginDropdown();
            statusLabel.setText ("Extracted to: " + targetDir.getFileName(), juce::dontSendNotification);
        }
        else
        {
            statusLabel.setText ("Zip error: " + result.getErrorMessage(), juce::dontSendNotification);
        }
    });
}

void OpenVSTHostEditor::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff18181b));
}

void OpenVSTHostEditor::resized()
{
    auto area = getLocalBounds().reduced (10);

    auto topBar = area.removeFromTop (36);
    importZipButton.setBounds (topBar.removeFromRight (95));
    topBar.removeFromRight (6);
    scanButton.setBounds (topBar.removeFromRight (65));
    topBar.removeFromRight (6);
    pluginSelector.setBounds (topBar);

    area.removeFromTop (6);
    statusLabel.setBounds (area.removeFromTop (24));
    area.removeFromTop (8);

    if (hostedPluginEditor != nullptr)
        hostedPluginEditor->setBounds (area);
}
