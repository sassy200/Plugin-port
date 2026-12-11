#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <mach-o/loader.h>
#include <mach-o/fat.h>
#include <libkern/OSByteOrder.h>

OpenVSTHostProcessor::OpenVSTHostProcessor()
    : AudioProcessor (BusesProperties()
                      .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                      .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    formatManager.addDefaultFormats();
    patchAllImportedVST3Binaries();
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
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::mono()
        || layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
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
        for (auto i = getTotalNumInputChannels(); i < getTotalNumOutputChannels(); ++i)
            buffer.clear (i, 0, buffer.getNumSamples());
    }
}

bool OpenVSTHostProcessor::patchMachOBinaryToiOS (const juce::File& binaryFile) const
{
    if (! binaryFile.existsAsFile())
        return false;

    juce::MemoryBlock data;
    if (! binaryFile.loadFileAsData (data) || data.getSize() < sizeof (mach_header_64))
        return false;

    auto* base = static_cast<uint8_t*> (data.getData());
    uint32_t magic = *reinterpret_cast<uint32_t*> (base);
    uint64_t sliceOffset = 0;
    uint64_t sliceSize = data.getSize();

    // Handle Universal (Fat) macOS binaries by locating the arm64 slice
    if (magic == FAT_CIGAM || magic == FAT_MAGIC)
    {
        bool swap = (magic == FAT_CIGAM);
        auto* fatHeader = reinterpret_cast<fat_header*> (base);
        uint32_t nfat = swap ? OSSwapInt32 (fatHeader->nfat_arch) : fatHeader->nfat_arch;
        auto* archs = reinterpret_cast<fat_arch*> (base + sizeof (fat_header));

        bool foundArm64 = false;
        for (uint32_t i = 0; i < nfat; ++i)
        {
            cpu_type_t cpu = swap ? OSSwapInt32 (archs[i].cputype) : archs[i].cputype;
            if (cpu == CPU_TYPE_ARM64)
            {
                sliceOffset = swap ? OSSwapInt32 (archs[i].offset) : archs[i].offset;
                sliceSize = swap ? OSSwapInt32 (archs[i].size) : archs[i].size;
                foundArm64 = true;
                break;
            }
        }
        if (! foundArm64 || sliceOffset + sliceSize > data.getSize())
            return false;
    }

    auto* slicePtr = base + sliceOffset;
    auto* header = reinterpret_cast<mach_header_64*> (slicePtr);
    if (header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64)
        return false;

    bool modified = false;
    uint8_t* cmdPtr = slicePtr + sizeof (mach_header_64);

    for (uint32_t i = 0; i < header->ncmds; ++i)
    {
        auto* lc = reinterpret_cast<load_command*> (cmdPtr);
        if (lc->cmd == LC_BUILD_VERSION)
        {
            auto* bv = reinterpret_cast<build_version_command*> (cmdPtr);
            if (bv->platform == PLATFORM_MACOS)
            {
                bv->platform = PLATFORM_IOS;
                bv->minos = (15 << 16); // iOS 15.0
                bv->sdk = (15 << 16);
                modified = true;
            }
        }
        cmdPtr += lc->cmdsize;
    }

    if (modified)
    {
        // Write standalone arm64 slice back cleanly so iOS dyld loads it directly
        return binaryFile.replaceWithData (slicePtr, (size_t) sliceSize);
    }

    return false;
}

int OpenVSTHostProcessor::patchAllImportedVST3Binaries()
{
    int patchedCount = 0;
    auto sharedDir = getSharedPluginDirectory();

    for (const auto& entry : juce::RangedDirectoryIterator (sharedDir, true, "*.vst3", juce::File::findDirectories))
    {
        auto macosDir = entry.getFile().getChildFile ("Contents").getChildFile ("MacOS");
        if (macosDir.isDirectory())
        {
            for (const auto& binEntry : juce::RangedDirectoryIterator (macosDir, false, "*", juce::File::findFiles))
            {
                if (patchMachOBinaryToiOS (binEntry.getFile()))
                    ++patchedCount;
            }
        }
    }

    return patchedCount;
}

juce::String OpenVSTHostProcessor::detectAppGroupIdFromProvisioning() const
{
    auto appBundle = juce::File::getSpecialLocation (juce::File::currentApplicationFile);
    auto provisionFile = appBundle.getChildFile ("embedded.mobileprovision");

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

    auto docsDir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("ImportedVST3");
    docsDir.createDirectory();
    return docsDir;
}

void OpenVSTHostProcessor::scanAvailablePlugins()
{
    knownPluginList.clear();

    auto appBundle = juce::File::getSpecialLocation (juce::File::currentApplicationFile);
    auto bundledDir = appBundle.getChildFile ("BundledVST3");

    if (! bundledDir.isDirectory())
        bundledDir = appBundle.getParentDirectory().getParentDirectory().getChildFile ("BundledVST3");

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
