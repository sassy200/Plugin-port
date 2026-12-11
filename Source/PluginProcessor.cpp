#include "PluginProcessor.h"
#include "PluginEditor.h"

OpenVSTHostProcessor::OpenVSTHostProcessor()
    : AudioProcessor (BusesProperties()
                      .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                      .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    formatManager.addDefaultFormats();
    scanAvailablePlugins();
}

OpenVSTHostProcessor::~OpenVSTHostProcessor()
{
    const juce::ScopedLock sl (pluginLock);
    hostedPlugin.reset();
}

void OpenVSTHostProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    currentBlockSize = samplesPerBlock;

    const juce::ScopedLock sl (pluginLock);
    if (hostedPlugin != nullptr)
        hostedPlugin->prepareToPlay (sampleRate, samplesPerBlock);
}

void OpenVSTHostProcessor::releaseResources()
{
    const juce::ScopedLock sl (pluginLock);
    if (hostedPlugin != nullptr)
        hostedPlugin->releaseResources();
}

bool OpenVSTHostProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::mono()
     && layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
        return false;

    return true;
}

void OpenVSTHostProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;

    const juce::ScopedTryLock sl (pluginLock);
    if (sl.isLocked() && hostedPlugin != nullptr)
    {
        hostedPlugin->processBlock (buffer, midiMessages);
    }
    else
    {
        // Pass audio through cleanly if no plugin is loaded yet
        for (auto i = getTotalNumInputChannels(); i < getTotalNumOutputChannels(); ++i)
            buffer.clear (i, 0, buffer.getNumSamples());
    }
}

juce::String OpenVSTHostProcessor::detectAppGroupIdFromProvisioning() const
{
    auto appBundle = juce::File::getSpecialLocation (juce::File::currentApplicationFile);
    auto provisionFile = appBundle.getChildFile ("embedded.mobileprovision");

    // If running inside .appex (AUv3), check parent .app bundle
    if (! provisionFile.existsAsFile())
        provisionFile = appBundle.getParentDirectory().getParentDirectory().getChildFile ("embedded.mobileprovision");

    if (provisionFile.existsAsFile())
    {
        auto content = provisionFile.loadFileAsString();
        auto keyPos = content.indexOf ("com.apple.security.application-groups");
        if (keyPos >= 0)
        {
            auto groupStart = content.indexOf (keyPos, "group.");
            if (groupStart >= 0)
            {
                auto groupEnd = content.indexOf (groupStart, "</string>");
                if (groupEnd > groupStart)
                    return content.substring (groupStart, groupEnd).trim();
            }
        }
    }

    return "group.com.openaudio.openvsthost";
}

juce::File OpenVSTHostProcessor::getSharedPluginDirectory() const
{
    auto groupId = detectAppGroupIdFromProvisioning();
    auto groupContainer = juce::File::getContainerForSecurityApplicationGroupIdentifier (groupId);

    if (groupContainer.isDirectory())
    {
        auto sharedDir = groupContainer.getChildFile ("ImportedVST3");
        sharedDir.createDirectory();
        return sharedDir;
    }

    // Fallback to local Documents folder if sideloader stripped App Groups
    auto docsDir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("ImportedVST3");
    docsDir.createDirectory();
    return docsDir;
}

void OpenVSTHostProcessor::scanAvailablePlugins()
{
    knownPluginList.clear();

    // 1. Scan bundled plugins inside the .app (signed by SideStore/AltStore)
    auto appBundle = juce::File::getSpecialLocation (juce::File::currentApplicationFile);
    auto bundledDir = appBundle.getChildFile ("BundledVST3");

    // If running inside AUv3 (.appex), look inside main .app/BundledVST3
    if (! bundledDir.isDirectory())
        bundledDir = appBundle.getParentDirectory().getParentDirectory().getChildFile ("BundledVST3");

    // 2. Scan shared App Group / Documents folder
    auto sharedDir = getSharedPluginDirectory();

    juce::FileSearchPath searchPath;
    if (bundledDir.isDirectory())
        searchPath.add (bundledDir);
    if (sharedDir.isDirectory())
        searchPath.add (sharedDir);

    for (int i = 0; i < formatManager.getNumFormats(); ++i)
    {
        auto* format = formatManager.getFormat (i);
        juce::PluginDirectoryScanner scanner (knownPluginList, *format, searchPath, true, juce::File());
        juce::String pluginBeingScanned;
        while (scanner.scanNextFile (true, pluginBeingScanned)) {}
    }

    statusMessage = "Found " + juce::String (knownPluginList.getNumTypes()) + " VST3 plugin(s).";
}

juce::StringArray OpenVSTHostProcessor::getDiscoveredPluginNames() const
{
    juce::StringArray names;
    for (const auto& desc : knownPluginList.getTypes())
        names.add (desc.name + " (" + desc.manufacturerName + ")");
    return names;
}

void OpenVSTHostProcessor::loadPluginByIndex (int index)
{
    auto types = knownPluginList.getTypes();
    if (! juce::isPositiveAndBelow (index, types.size()))
        return;

    juce::String errorMessage;
    auto instance = formatManager.createPluginInstance (types[index], currentSampleRate, currentBlockSize, errorMessage);

    if (instance != nullptr)
    {
        instance->prepareToPlay (currentSampleRate, currentBlockSize);
        {
            const juce::ScopedLock sl (pluginLock);
            hostedPlugin = std::move (instance);
        }
        statusMessage = "Loaded: " + types[index].name;
        if (onPluginLoaded)
            onPluginLoaded();
    }
    else
    {
        statusMessage = "Load failed: " + errorMessage;
    }
}

void OpenVSTHostProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    const juce::ScopedLock sl (pluginLock);
    if (hostedPlugin != nullptr)
        hostedPlugin->getStateInformation (destData);
}

void OpenVSTHostProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    const juce::ScopedLock sl (pluginLock);
    if (hostedPlugin != nullptr)
        hostedPlugin->setStateInformation (data, sizeInBytes);
}

juce::AudioProcessorEditor* OpenVSTHostProcessor::createEditor()
{
    return new OpenVSTHostEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new OpenVSTHostProcessor();
}
