#include "PluginEditor.h"
#include "AppKitShim.h"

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
        audioProcessor.patchAllImportedVST3Binaries();
        audioProcessor.scanAvailablePlugins();
        refreshPluginDropdown();
        statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    };

    addAndMakeVisible (importZipButton);
    importZipButton.onClick = [this] { importZipBundle(); };

    addAndMakeVisible (genericToggle);
    genericToggle.setToggleState (false, juce::dontSendNotification);
    genericToggle.onClick = [this] { rebuildHostedEditor(); };

    addAndMakeVisible (statusLabel);
    statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    statusLabel.setJustificationType (juce::Justification::centredLeft);

    audioProcessor.onPluginLoaded = [this]
    {
        juce::MessageManager::callAsync ([this] { rebuildHostedEditor(); });
    };

    refreshPluginDropdown();
    rebuildHostedEditor();

    setSize (760, 560);
}

OpenVSTHostEditor::~OpenVSTHostEditor()
{
    audioProcessor.onPluginLoaded = nullptr;
    hostedPluginEditor.reset();
    nativeHostViewComponent.reset();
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
    nativeHostViewComponent.reset();

    auto* plugin = audioProcessor.getHostedPlugin();
    if (plugin == nullptr)
        return;

    if (! genericToggle.getToggleState() && plugin->hasEditor())
    {
        // Mount real desktop plugin GUI via our AppKit -> UIKit shim
        void* nsViewPtr = nullptr;
        UIView* hostUIView = CreateDesktopPluginHostView (CGRectMake (0, 0, 740, 480), &nsViewPtr);

        nativeHostViewComponent = std::make_unique<juce::UIViewComponent>();
        nativeHostViewComponent->setView (hostUIView);
        addAndMakeVisible (nativeHostViewComponent.get());

        if (auto* editor = plugin->createEditor())
        {
            hostedPluginEditor.reset (editor);
            hostedPluginEditor->addToDesktop (0, nsViewPtr);
            hostedPluginEditor->setVisible (true);
            setSize (juce::jmax (500, hostedPluginEditor->getWidth() + 20),
                     juce::jmax (400, hostedPluginEditor->getHeight() + 86));
        }
    }
    else
    {
        hostedPluginEditor = std::make_unique<juce::GenericAudioProcessorEditor> (*plugin);
        addAndMakeVisible (hostedPluginEditor.get());
    }

    resized();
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
            int patched = audioProcessor.patchAllImportedVST3Binaries();
            audioProcessor.scanAvailablePlugins();
            refreshPluginDropdown();
            statusLabel.setText ("Imported & patched " + juce::String (patched) + " VST3(s).", juce::dontSendNotification);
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
    genericToggle.setBounds (topBar.removeFromRight (75));
    topBar.removeFromRight (6);
    importZipButton.setBounds (topBar.removeFromRight (95));
    topBar.removeFromRight (6);
    scanButton.setBounds (topBar.removeFromRight (65));
    topBar.removeFromRight (6);
    pluginSelector.setBounds (topBar);

    area.removeFromTop (6);
    statusLabel.setBounds (area.removeFromTop (24));
    area.removeFromTop (8);

    if (nativeHostViewComponent != nullptr)
        nativeHostViewComponent->setBounds (area);
    else if (hostedPluginEditor != nullptr)
        hostedPluginEditor->setBounds (area);
}
