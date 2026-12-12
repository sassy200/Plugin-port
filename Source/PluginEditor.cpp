#include "PluginEditor.h"
#include "AppKitShim.h"

namespace
{
struct ZipPickerContext
{
    juce::Component::SafePointer<OpenVSTHostEditor> editor;
};

void onZipPicked (const char* localFilePath, void* userData)
{
    std::unique_ptr<ZipPickerContext> ctx (static_cast<ZipPickerContext*> (userData));
    if (ctx == nullptr || ctx->editor == nullptr)
        return;

    juce::String pathStr = (localFilePath != nullptr) ? juce::String::fromUTF8 (localFilePath) : juce::String();
    juce::MessageManager::callAsync ([safeEditor = ctx->editor, pathStr]()
    {
        if (safeEditor != nullptr)
            safeEditor->handlePickedZipPath (pathStr);
    });
}
}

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

    addAndMakeVisible (genericToggle);
    genericToggle.setButtonText ("Generic UI");
    genericToggle.setToggleState (false, juce::dontSendNotification);
    genericToggle.onClick = [this] { rebuildHostedEditor(); };

    addAndMakeVisible (statusLabel);
    statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    statusLabel.setJustificationType (juce::Justification::topLeft);
    statusLabel.setMinimumHorizontalScale (1.0f);

    juce::Component::SafePointer<OpenVSTHostEditor> safeThis (this);
    audioProcessor.onPluginLoaded = [safeThis]
    {
        juce::MessageManager::callAsync ([safeThis]
        {
            if (safeThis != nullptr)
                safeThis->rebuildHostedEditor();
        });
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
        if (auto* editor = plugin->createEditor())
        {
            hostedPluginEditor.reset (editor);
            addAndMakeVisible (hostedPluginEditor.get());

            auto targetW = juce::jlimit (400, 1100, editor->getWidth());
            auto targetH = juce::jlimit (300, 800, editor->getHeight());
            setSize (targetW + 24, targetH + 130);
        }
        else
        {
            hostedPluginEditor = std::make_unique<juce::GenericAudioProcessorEditor> (*plugin);
            addAndMakeVisible (hostedPluginEditor.get());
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
    auto* peer = getPeer();
    void* nativeHandle = (peer != nullptr) ? peer->getNativeHandle() : nullptr;

    if (nativeHandle == nullptr)
    {
        statusLabel.setText ("Cannot present picker: view peer not attached.", juce::dontSendNotification);
        return;
    }

    statusLabel.setText ("Opening Files picker...", juce::dontSendNotification);
    auto* ctx = new ZipPickerContext { juce::Component::SafePointer<OpenVSTHostEditor> (this) };
    PresentiOSZipDocumentPicker (nativeHandle, onZipPicked, ctx);
}

void OpenVSTHostEditor::handlePickedZipPath (const juce::String& localZipPath)
{
    if (localZipPath.isEmpty())
    {
        statusLabel.setText ("Import cancelled.", juce::dontSendNotification);
        return;
    }

    juce::File zipFile (localZipPath);
    if (! zipFile.existsAsFile())
    {
        statusLabel.setText ("Picked zip file is inaccessible.", juce::dontSendNotification);
        return;
    }

    if (zipFile.hasFileExtension ("dmg;pkg"))
    {
        statusLabel.setText ("DMG/PKG can't be opened here. Install it on a Mac, then zip the .vst3 folder.",
                             juce::dontSendNotification);
        return;
    }

    juce::ZipFile zip (zipFile);
    if (zip.getNumEntries() == 0)
    {
        statusLabel.setText ("Not a readable ZIP: " + zipFile.getFileName(), juce::dontSendNotification);
        return;
    }

    // Look inside the zip BEFORE extracting, so we can explain problems clearly
    bool hasVst3Bundle = false;
    bool hasVst3SingleFile = false;
    bool hasDmg = false;
    bool hasPkg = false;
    juce::StringArray sampleNames;

    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        if (auto* entry = zip.getEntry (i))
        {
            const auto name = entry->filename;

            if (name.containsIgnoreCase (".vst3/"))
                hasVst3Bundle = true;
            else if (name.endsWithIgnoreCase (".vst3"))
                hasVst3SingleFile = true;

            if (name.endsWithIgnoreCase (".dmg"))
                hasDmg = true;
            if (name.endsWithIgnoreCase (".pkg"))
                hasPkg = true;

            if (sampleNames.size() < 4 && ! name.startsWith ("__MACOSX"))
                sampleNames.add (name);
        }
    }

    if (! hasVst3Bundle)
    {
        juce::String msg;

        if (hasDmg)
            msg = "This zip only contains a .dmg disk image, not a plugin. On a Mac, open the .dmg, "
                  "run the installer, then zip the installed .vst3 folder "
                  "(/Library/Audio/Plug-Ins/VST3/) and import that zip.";
        else if (hasPkg)
            msg = "This zip only contains a .pkg installer, not a plugin. Install it on a Mac, "
                  "then zip the installed .vst3 folder and import that zip.";
        else if (hasVst3SingleFile)
            msg = "This .vst3 is a single file (Windows style). A Mac plugin is a folder: "
                  "Name.vst3/Contents/MacOS/...";
        else
            msg = "No .vst3 folder found in this zip. It contains: " + sampleNames.joinIntoString (", ");

        statusLabel.setText (msg, juce::dontSendNotification);
        return;
    }

    auto targetDir = audioProcessor.getSharedPluginDirectory();
    auto result = zip.uncompressTo (targetDir, true);

    if (result.wasOk())
    {
        audioProcessor.scanAvailablePlugins();
        refreshPluginDropdown();
        statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    }
    else
    {
        statusLabel.setText ("Zip error: " + result.getErrorMessage(), juce::dontSendNotification);
    }
}

void OpenVSTHostEditor::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff18181b));
}

void OpenVSTHostEditor::resized()
{
    auto area = getLocalBounds().reduced (10);
    auto topBar = area.removeFromTop (36);

    genericToggle.setBounds (topBar.removeFromRight (85));
    topBar.removeFromRight (6);
    importZipButton.setBounds (topBar.removeFromRight (95));
    topBar.removeFromRight (6);
    scanButton.setBounds (topBar.removeFromRight (65));
    topBar.removeFromRight (6);
    pluginSelector.setBounds (topBar);

    area.removeFromTop (6);
    statusLabel.setBounds (area.removeFromTop (80));
    area.removeFromTop (8);

    if (hostedPluginEditor != nullptr)
        hostedPluginEditor->setBounds (area);
}
