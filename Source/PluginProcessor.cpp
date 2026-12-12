#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "EmulatedVST3Host.h"
#include "MachOUserLoader.h"
#include <mach-o/loader.h>
#include <mach-o/fat.h>
#include <libkern/OSByteOrder.h>

namespace
{
// Picks the detailed version when the loader has error reporting (the fixed source)
template <typename Loader>
auto loaderDetail (Loader& l, int) -> decltype (l.getLastError())
{
    return l.getLastError() + " | Missing imports: " + l.getUnresolvedImports().joinIntoString (", ");
}

template <typename Loader>
juce::String loaderDetail (Loader&, long)
{
    return "(old loader: the source fixes are NOT in this build)";
}

// Repeats the emulated load step by step to find where it stops
juce::String diagnoseBundle (const juce::File& bundle)
{
    auto binaries = bundle.getChildFile ("Contents").getChildFile ("MacOS")
                          .findChildFiles (juce::File::findFiles, false);
    if (binaries.isEmpty())
        return "No binary in Contents/MacOS";

    auto loader = std::make_unique<MachOUserLoader>();
    juce::String error;
    if (! loader->loadBinary (binaries.getFirst(), error))
        return "Load failed: " + error;

    if (auto entry = loader->findExportedSymbol ("bundleEntry"))
        loader->callGuestFunction (entry, 0);

    const auto getFactory = loader->findExportedSymbol ("GetPluginFactory");
    if (getFactory == 0)
        return "GetPluginFactory not found. " + loaderDetail (*loader, 0);

    if (loader->callGuestFunction (getFactory) == 0)
        return "GetPluginFactory returned nothing. " + loaderDetail (*loader, 0);

    return "Factory created, but no audio plug-in was listed. " + loaderDetail (*loader, 0);
}
}

OpenVSTHostProcessor::OpenVSTHostProcessor()
    : AudioProcessor (BusesProperties()
                      .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                      .withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    formatManager.addDefaultFormats();
    formatManager.addFormat (new EmulatedVST3PluginFormat());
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

bool OpenVSTHostProcessor::validateMachOBinaryForiOS (const juce::File& binaryFile, juce::String& outReason) const
{
    if (! binaryFile.existsAsFile())
    {
        outReason = "Executable missing";
        return false;
    }

    juce::MemoryBlock data;
    if (! binaryFile.loadFileAsData (data) || data.getSize() < sizeof (mach_header_64))
    {
        outReason = "Invalid Mach-O header";
        return false;
    }

    const auto* base = static_cast<const uint8_t*> (data.getData());
    uint32_t magic = *reinterpret_cast<const uint32_t*> (base);
    uint64_t sliceOffset = 0;
    uint64_t sliceSize = data.getSize();

    if (magic == FAT_CIGAM || magic == FAT_MAGIC)
    {
        bool swap = (magic == FAT_CIGAM);
        const auto* fatHeader = reinterpret_cast<const fat_header*> (base);
        uint32_t nfat = swap ? OSSwapInt32 (fatHeader->nfat_arch) : fatHeader->nfat_arch;
        const auto* archs = reinterpret_cast<const fat_arch*> (base + sizeof (fat_header));
        bool foundArm64 = false;

        for (uint32_t i = 0; i < nfat && (sizeof (fat_header) + (i + 1) * sizeof (fat_arch)) <= data.getSize(); ++i)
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
        {
            outReason = "No arm64 slice";
            return false;
        }
    }

    const auto* slicePtr = base + sliceOffset;
    const auto* header = reinterpret_cast<const mach_header_64*> (slicePtr);
    if (header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64)
    {
        outReason = "Not arm64 Mach-O";
        return false;
    }

    bool hasIosPlatform = false;
    bool hasCodeSignature = false;
    const uint8_t* cmdPtr = slicePtr + sizeof (mach_header_64);

    for (uint32_t i = 0; i < header->ncmds; ++i)
    {
        if (cmdPtr + sizeof (load_command) > slicePtr + sliceSize)
            break;

        const auto* lc = reinterpret_cast<const load_command*> (cmdPtr);
        if (lc->cmdsize < sizeof (load_command) || cmdPtr + lc->cmdsize > slicePtr + sliceSize)
            break;

        if (lc->cmd == LC_BUILD_VERSION && lc->cmdsize >= sizeof (build_version_command))
        {
            const auto* bv = reinterpret_cast<const build_version_command*> (cmdPtr);
            if (bv->platform == PLATFORM_IOS)
                hasIosPlatform = true;
            else if (bv->platform == PLATFORM_MACOS)
            {
                outReason = "macOS Mach-O (routed to Unicorn TCI)";
                return false;
            }
        }
        else if (lc->cmd == LC_VERSION_MIN_IPHONEOS)
        {
            hasIosPlatform = true;
        }
        else if (lc->cmd == LC_CODE_SIGNATURE)
        {
            hasCodeSignature = true;
        }
        else if (lc->cmd == LC_LOAD_DYLIB && lc->cmdsize >= sizeof (dylib_command))
        {
            const auto* dc = reinterpret_cast<const dylib_command*> (cmdPtr);
            uint32_t nameOffset = dc->dylib.name.offset;
            if (nameOffset < lc->cmdsize)
            {
                const char* dylibStr = reinterpret_cast<const char*> (cmdPtr + nameOffset);
                juce::String dylibName (dylibStr, (size_t) (lc->cmdsize - nameOffset));
                if (dylibName.contains ("/System/Library/Frameworks/AppKit.framework")
                    || dylibName.contains ("/System/Library/Frameworks/Cocoa.framework"))
                {
                    outReason = "Links desktop AppKit/Cocoa (routed to Unicorn TCI)";
                    return false;
                }
            }
        }

        cmdPtr += lc->cmdsize;
    }

    if (! hasIosPlatform)
    {
        outReason = "Missing iOS LC_BUILD_VERSION";
        return false;
    }

    if (! hasCodeSignature)
    {
        outReason = "Unsigned binary (routed to Unicorn TCI)";
        return false;
    }

    return true;
}

bool OpenVSTHostProcessor::validateVST3BundleForiOS (const juce::File& vst3Bundle, juce::String& outReason) const
{
    auto macosDir = vst3Bundle.getChildFile ("Contents").getChildFile ("MacOS");
    if (! macosDir.isDirectory())
    {
        outReason = "Missing Contents/MacOS directory";
        return false;
    }

    bool checkedAny = false;
    for (const auto& binEntry : juce::RangedDirectoryIterator (macosDir, false, "*", juce::File::findFiles))
    {
        checkedAny = true;
        if (! validateMachOBinaryForiOS (binEntry.getFile(), outReason))
            return false;
    }

    if (! checkedAny)
    {
        outReason = "No binary inside Contents/MacOS";
        return false;
    }

    return true;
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
    juce::Array<juce::File> searchDirs;

    auto appBundle = juce::File::getSpecialLocation (juce::File::currentApplicationFile);

    auto directBundled = appBundle.getChildFile ("BundledVST3");
    if (directBundled.isDirectory())
        searchDirs.addIfNotAlreadyThere (directBundled);

    auto parentApp = appBundle.getParentDirectory().getParentDirectory();
    if (parentApp.isDirectory())
    {
        auto parentBundled = parentApp.getChildFile ("BundledVST3");
        if (parentBundled.isDirectory())
            searchDirs.addIfNotAlreadyThere (parentBundled);
    }

    auto sharedDir = getSharedPluginDirectory();
    if (sharedDir.isDirectory())
        searchDirs.addIfNotAlreadyThere (sharedDir);

    auto docsDir = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("ImportedVST3");
    if (docsDir.isDirectory())
        searchDirs.addIfNotAlreadyThere (docsDir);

    int nativeCount = 0;
    int emulatedCount = 0;
    int bundleCount = 0;
    juce::String report;
    juce::String firstProblem;

    for (const auto& dir : searchDirs)
    {
        report << "Searched: " << dir.getFullPathName() << "\n";

        for (const auto& entry : juce::RangedDirectoryIterator (dir, true, "*.vst3", juce::File::findDirectories))
        {
            ++bundleCount;
            const int countBefore = nativeCount + emulatedCount;
            juce::String reason;
            bool isNativePatched = validateVST3BundleForiOS (entry.getFile(), reason);

            for (int i = 0; i < formatManager.getNumFormats(); ++i)
            {
                auto* format = formatManager.getFormat (i);
                bool isEmulatedFmt = (format->getName() == "VST3-Emulated");

                // Pre-patched signed bundles -> native dlopen; unpatched Files imports -> Unicorn TCI emulator
                if ((isNativePatched && ! isEmulatedFmt) || (! isNativePatched && isEmulatedFmt))
                {
                    juce::OwnedArray<juce::PluginDescription> foundTypes;
                    format->findAllTypesForFile (foundTypes, entry.getFile().getFullPathName());
                    for (auto* desc : foundTypes)
                    {
                        knownPluginList.addType (*desc);
                        if (isEmulatedFmt)
                            ++emulatedCount;
                        else
                            ++nativeCount;
                    }
                }
            }

            report << "Bundle: " << entry.getFile().getFileName() << " (" << reason << ")\n";

            if (nativeCount + emulatedCount == countBefore)
            {
                auto problem = isNativePatched ? juce::String ("Native iOS bundles are not supported yet")
                                               : diagnoseBundle (entry.getFile());
                report << "  " << problem << "\n";
                if (firstProblem.isEmpty())
                    firstProblem = problem;
            }
        }
    }

    statusMessage = "Found " + juce::String (knownPluginList.getNumTypes())
                    + " VST3(s) (" + juce::String (nativeCount) + " native, "
                    + juce::String (emulatedCount) + " emulated).";

    if (bundleCount == 0)
        statusMessage << " No .vst3 folder on disk.";
    else if (firstProblem.isNotEmpty())
        statusMessage << " " << firstProblem;

    // Full text, readable in the Files app
    juce::File::getSpecialLocation (juce::File::userDocumentsDirectory)
        .getChildFile ("scan-report.txt")
        .replaceWithText (statusMessage + "\n\n" + report);
}

juce::StringArray OpenVSTHostProcessor::getDiscoveredPluginNames() const
{
    juce::StringArray names;
    for (const auto& desc : knownPluginList.getTypes())
        names.add (desc.name + " [" + desc.pluginFormatName + "]");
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
        statusMessage = "Loaded (" + types[index].pluginFormatName + "): " + types[index].name;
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
