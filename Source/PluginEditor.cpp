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

struct ZipScan
{
    bool hasBundle = false;
    bool hasSingleFile = false;
    bool hasDmg = false;
    bool hasPkg = false;
    juce::StringArray sampleNames;
};

ZipScan scanZip (juce::ZipFile& zip)
{
    ZipScan s;

    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        auto* entry = zip.getEntry (i);
        if (entry == nullptr)
            continue;

        const auto name = entry->filename;
        if (name.startsWith ("__MACOSX"))
            continue;

        if (name.containsIgnoreCase (".vst3/"))
            s.hasBundle = true;
        else if (name.endsWithIgnoreCase (".vst3"))
            s.hasSingleFile = true;

        if (name.endsWithIgnoreCase (".dmg"))
            s.hasDmg = true;
        if (name.endsWithIgnoreCase (".pkg"))
            s.hasPkg = true;

        if (s.sampleNames.size() < 4)
            s.sampleNames.add (name);
    }

    return s;
}

// Extracts .vst3 bundles from a zip. If the zip only contains other zips,
// opens those too (up to 2 levels deep). Returns how many zips with bundles were extracted.
int importZipRecursive (const juce::File& zipFile, const juce::File& targetDir,
                        int depth, juce::String& problem)
{
    juce::ZipFile zip (zipFile);

    if (zip.getNumEntries() == 0)
    {
        problem = "Not a readable ZIP: " + zipFile.getFileName();
        return 0;
    }

    auto scan = scanZip (zip);

    if (scan.hasBundle)
    {
        auto result = zip.uncompressTo (targetDir, true);
        if (result.failed())
        {
            problem = "Zip error: " + result.getErrorMessage();
            return 0;
        }
        return 1;
    }

    int imported = 0;

    if (depth < 2)
    {
        for (int i = 0; i < zip.getNumEntries(); ++i)
        {
            auto* entry = zip.getEntry (i);
            if (entry == nullptr)
                continue;

            const auto name = entry->filename;
            if (name.startsWith ("__MACOSX") || ! name.endsWithIgnoreCase (".zip"))
                continue;

            std::unique_ptr<juce::InputStream> in (zip.createStreamForEntry (i));
            if (in == nullptr)
                continue;

            auto tmp = juce::File::createTempFile (".zip");
            {
                juce::FileOutputStream out (tmp);
                if (out.failedToOpen())
                    continue;
                out.writeFromInputStream (*in, -1);
                out.flush();
            }

            juce::String innerProblem;
            imported += importZipRecursive (tmp, targetDir, depth + 1, innerProblem);
            tmp.deleteFile();

            if (innerProblem.isNotEmpty() && problem.isEmpty())
                problem = innerProblem;
        }

        if (imported > 0)
        {
            problem.clear();
            return imported;
        }

        if (problem.isNotEmpty())
            return 0;
    }

    if (scan.hasDmg)
        problem = "This zip only contains a .dmg disk image, not a plugin. Extract the .vst3 from it first "
                  "(for example with the GitHub Actions workflow), then import that zip.";
    else if (scan.hasPkg)
        problem = "This zip only contains a .pkg installer, not a plugin. Extract the .vst3 from it first, "
                  "then import that zip.";
    else if (scan.hasSingleFile)
        problem = "This .vst3 is a single file (Windows style). A Mac plugin is a folder: "
                  "Name.vst3/Contents/MacOS/...";
    else
        problem = "No .vst3 folder found in this zip. It contains: " + scan.sampleNames.joinIntoString (", ");

    return 0;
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
        statusLabel.setText ("DMG/PKG can't be opened here. Extract the .vst3 first, then import that zip.",
                             juce::dontSendNotification);
        return;
    }

    juce::String problem;
    auto targetDir = audioProcessor.getSharedPluginDirectory();
    const int imported = importZipRecursive (zipFile, targetDir, 0, problem);

    if (imported > 0)
    {
        audioProcessor.scanAvailablePlugins();
        refreshPluginDropdown();
        statusLabel.setText (audioProcessor.getStatusMessage(), juce::dontSendNotification);
    }
    else
    {
        statusLabel.setText (problem.isNotEmpty() ? problem : juce::String ("Import failed."),
                             juce::dontSendNotification);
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
