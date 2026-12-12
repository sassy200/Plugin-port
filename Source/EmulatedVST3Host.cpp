#include "EmulatedVST3Host.h"
#include <cstring>

namespace
{
// Minimal Steinberg VST3 ABI structs matching standard C++ COM vtable layout
struct VST3PClassInfo
{
    char cid[16];
    int32_t cardinality;
    char category[32];
    char name[64];
};

struct VST3AudioBusBuffers
{
    int32_t numChannels;
    uint32_t pad;
    uint64_t silenceFlags;
    uint64_t channelBuffers32; // float**
};

struct VST3ProcessData
{
    int32_t processMode;
    int32_t symbolicSampleSize;
    int32_t numSamples;
    int32_t numInputs;
    int32_t numOutputs;
    uint32_t pad;
    uint64_t inputs;  // VST3AudioBusBuffers*
    uint64_t outputs; // VST3AudioBusBuffers*
    uint64_t inputParameterChanges;
    uint64_t outputParameterChanges;
    uint64_t inputEvents;
    uint64_t outputEvents;
    uint64_t processContext;
};

struct VST3ProcessSetup
{
    int32_t processMode;
    int32_t symbolicSampleSize;
    int32_t maxSamplesPerBlock;
    uint32_t pad;
    double sampleRate;
};

// Standard VST3 IIDs
static const uint8_t kIComponentIID[16]     = { 0xE8,0x31,0xFF,0x31, 0xF2,0xD5, 0x43,0x01, 0x92,0x8E, 0xBB,0xEE,0x25,0x69,0x78,0x02 };
static const uint8_t kIAudioProcessorIID[16]= { 0x42,0x04,0x3F,0x99, 0xB7,0xDA, 0x45,0x3C, 0xA5,0x69, 0xE7,0x9D,0x9A,0xAE,0x62,0x9B };

uint64_t getVtableSlot (uint64_t comObj, size_t slot)
{
    if (comObj == 0) return 0;
    uint64_t vtable = *reinterpret_cast<const uint64_t*> (comObj);
    if (vtable == 0) return 0;
    return reinterpret_cast<const uint64_t*> (vtable)[slot];
}

juce::File findMachOExecutableInVST3 (const juce::File& vst3Bundle)
{
    auto macosDir = vst3Bundle.getChildFile ("Contents").getChildFile ("MacOS");
    if (! macosDir.isDirectory())
        return {};
    for (const auto& entry : juce::RangedDirectoryIterator (macosDir, false, "*", juce::File::findFiles))
        return entry.getFile();
    return {};
}
} // namespace

class EmulatedVST3Instance : public juce::AudioPluginInstance
{
public:
    EmulatedVST3Instance (std::unique_ptr<MachOUserLoader> ldr,
                          const juce::PluginDescription& desc,
                          uint64_t compPtr,
                          uint64_t procPtr)
        : AudioPluginInstance (BusesProperties()
                               .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                               .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          loader (std::move (ldr)),
          pluginDesc (desc),
          componentObj (compPtr),
          processorObj (procPtr)
    {
    }

    ~EmulatedVST3Instance() override
    {
        if (loader && componentObj)
            loader->callGuestFunction (getVtableSlot (componentObj, 4), componentObj); // terminate()
    }

    const juce::String getName() const override { return pluginDesc.name; }
    void fillInPluginDescription (juce::PluginDescription& d) const override { d = pluginDesc; }

    void prepareToPlay (double sampleRate, int samplesPerBlock) override
    {
        if (! loader || ! processorObj || ! componentObj)
            return;

        uint64_t setupAddr = loader->guestAlloc (sizeof (VST3ProcessSetup));
        auto* setup = reinterpret_cast<VST3ProcessSetup*> (setupAddr);
        setup->processMode = 0; // kRealtime
        setup->symbolicSampleSize = 0; // kSample32
        setup->maxSamplesPerBlock = samplesPerBlock;
        setup->sampleRate = sampleRate;

        loader->callGuestFunction (getVtableSlot (processorObj, 7), processorObj, setupAddr); // setupProcessing
        loader->callGuestFunction (getVtableSlot (componentObj, 10), componentObj, 1);        // setActive(true)
        loader->callGuestFunction (getVtableSlot (processorObj, 8), processorObj, 1);        // setProcessing(true)
    }

    void releaseResources() override
    {
        if (loader && processorObj && componentObj)
        {
            loader->callGuestFunction (getVtableSlot (processorObj, 8), processorObj, 0);
            loader->callGuestFunction (getVtableSlot (componentObj, 10), componentObj, 0);
        }
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        if (! loader || ! processorObj)
            return;

        const int numSamples = buffer.getNumSamples();
        const int numCh = juce::jmin (2, buffer.getNumChannels());
        const size_t chBytes = static_cast<size_t> (numSamples) * sizeof (float);
        const size_t totalBytes = sizeof (VST3ProcessData) + 2 * sizeof (VST3AudioBusBuffers)
                                  + 4 * sizeof (uint64_t) + 4 * chBytes + 64;

        uint8_t* ex = loader->getExchangeBuffer (totalBytes);
        if (ex == nullptr)
            return;

        std::memset (ex, 0, totalBytes);
        uint64_t exBase = reinterpret_cast<uint64_t> (ex);

        auto* pd = reinterpret_cast<VST3ProcessData*> (ex);
        auto* inBus = reinterpret_cast<VST3AudioBusBuffers*> (ex + sizeof (VST3ProcessData));
        auto* outBus = reinterpret_cast<VST3AudioBusBuffers*> (ex + sizeof (VST3ProcessData) + sizeof (VST3AudioBusBuffers));
        auto* inPtrs = reinterpret_cast<uint64_t*> (ex + sizeof (VST3ProcessData) + 2 * sizeof (VST3AudioBusBuffers));
        auto* outPtrs = inPtrs + 2;
        auto* inSamples = reinterpret_cast<float*> (outPtrs + 2);
        auto* outSamples = inSamples + (2 * numSamples);

        for (int c = 0; c < numCh; ++c)
        {
            inPtrs[c] = reinterpret_cast<uint64_t> (inSamples + c * numSamples);
            outPtrs[c] = reinterpret_cast<uint64_t> (outSamples + c * numSamples);
            std::memcpy (inSamples + c * numSamples, buffer.getReadPointer (c), chBytes);
        }

        inBus->numChannels = numCh;
        inBus->channelBuffers32 = reinterpret_cast<uint64_t> (inPtrs);
        outBus->numChannels = numCh;
        outBus->channelBuffers32 = reinterpret_cast<uint64_t> (outPtrs);

        pd->processMode = 0;
        pd->symbolicSampleSize = 0;
        pd->numSamples = numSamples;
        pd->numInputs = 1;
        pd->numOutputs = 1;
        pd->inputs = exBase + sizeof (VST3ProcessData);
        pd->outputs = exBase + sizeof (VST3ProcessData) + sizeof (VST3AudioBusBuffers);

        loader->callGuestFunction (getVtableSlot (processorObj, 9), processorObj, exBase); // IAudioProcessor::process

        for (int c = 0; c < numCh; ++c)
            std::memcpy (buffer.getWritePointer (c), outSamples + c * numSamples, chBytes);
    }

    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override { return new juce::GenericAudioProcessorEditor (*this); }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return "Default"; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override {}
    void setStateInformation (const void*, int) override {}

private:
    std::unique_ptr<MachOUserLoader> loader;
    juce::PluginDescription pluginDesc;
    uint64_t componentObj = 0;
    uint64_t processorObj = 0;
};

bool EmulatedVST3PluginFormat::fileMightContainThisPluginType (const juce::String& fileOrIdentifier)
{
    juce::File f (fileOrIdentifier);
    return f.isDirectory() && f.hasFileExtension ("vst3");
}

void EmulatedVST3PluginFormat::findAllTypesForFile (juce::OwnedArray<juce::PluginDescription>& results, const juce::String& fileOrIdentifier)
{
    juce::File bundle (fileOrIdentifier);
    auto bin = findMachOExecutableInVST3 (bundle);
    if (! bin.existsAsFile())
        return;

    MachOUserLoader loader;
    juce::String err;
    if (! loader.loadBinary (bin, err))
        return;

    uint64_t bundleEntry = loader.findExportedSymbol ("bundleEntry");
    if (bundleEntry != 0)
        loader.callGuestFunction (bundleEntry, 0);

    uint64_t getFactory = loader.findExportedSymbol ("GetPluginFactory");
    if (getFactory == 0)
        return;

    uint64_t factory = loader.callGuestFunction (getFactory);
    if (factory == 0)
        return;

    int32_t count = static_cast<int32_t> (loader.callGuestFunction (getVtableSlot (factory, 4), factory));
    uint64_t classInfoBuf = loader.guestAlloc (sizeof (VST3PClassInfo));

    for (int32_t i = 0; i < count; ++i)
    {
        if (loader.callGuestFunction (getVtableSlot (factory, 5), factory, static_cast<uint64_t> (i), classInfoBuf) == 0)
        {
            const auto* info = reinterpret_cast<const VST3PClassInfo*> (classInfoBuf);
            if (std::strncmp (info->category, "Audio Module Class", 18) == 0)
            {
                auto* desc = new juce::PluginDescription();
                desc->name = juce::String (info->name);
                desc->pluginFormatName = getName();
                desc->fileOrIdentifier = bundle.getFullPathName();
                desc->uniqueId = static_cast<int> (juce::String::toHexString (info->cid, 16).hashCode());
                desc->numInputChannels = 2;
                desc->numOutputChannels = 2;
                results.add (desc);
            }
        }
    }
}

bool EmulatedVST3PluginFormat::doesPluginStillExist (const juce::PluginDescription& desc)
{
    return juce::File (desc.fileOrIdentifier).isDirectory();
}

juce::String EmulatedVST3PluginFormat::getNameOfPluginFromIdentifier (const juce::String& fileOrIdentifier)
{
    return juce::File (fileOrIdentifier).getFileNameWithoutExtension();
}

void EmulatedVST3PluginFormat::createPluginInstance (const juce::PluginDescription& desc,
                                                     double, int,
                                                     PluginCreationCallback callback)
{
    auto bin = findMachOExecutableInVST3 (juce::File (desc.fileOrIdentifier));
    auto loader = std::make_unique<MachOUserLoader>();
    juce::String err;

    if (! loader->loadBinary (bin, err))
    {
        callback (nullptr, "Emulation load failed: " + err);
        return;
    }

    if (uint64_t bundleEntry = loader->findExportedSymbol ("bundleEntry"))
        loader->callGuestFunction (bundleEntry, 0);

    uint64_t getFactory = loader->findExportedSymbol ("GetPluginFactory");
    uint64_t factory = (getFactory != 0) ? loader->callGuestFunction (getFactory) : 0;
    if (factory == 0)
    {
        callback (nullptr, "GetPluginFactory returned null.");
        return;
    }

    int32_t count = static_cast<int32_t> (loader->callGuestFunction (getVtableSlot (factory, 4), factory));
    uint64_t classInfoBuf = loader->guestAlloc (sizeof (VST3PClassInfo));
    uint64_t cidAddr = loader->guestAlloc (16);
    uint64_t iidCompAddr = loader->guestAlloc (16);
    uint64_t iidProcAddr = loader->guestAlloc (16);
    uint64_t outObjPtrAddr = loader->guestAlloc (8);

    std::memcpy (reinterpret_cast<void*> (iidCompAddr), kIComponentIID, 16);
    std::memcpy (reinterpret_cast<void*> (iidProcAddr), kIAudioProcessorIID, 16);

    for (int32_t i = 0; i < count; ++i)
    {
        if (loader->callGuestFunction (getVtableSlot (factory, 5), factory, static_cast<uint64_t> (i), classInfoBuf) == 0)
        {
            const auto* info = reinterpret_cast<const VST3PClassInfo*> (classInfoBuf);
            if (juce::String (info->name) == desc.name)
            {
                std::memcpy (reinterpret_cast<void*> (cidAddr), info->cid, 16);
                loader->callGuestFunction (getVtableSlot (factory, 6), factory, cidAddr, iidCompAddr, outObjPtrAddr);
                uint64_t compObj = *reinterpret_cast<const uint64_t*> (outObjPtrAddr);
                if (compObj != 0)
                {
                    loader->callGuestFunction (getVtableSlot (compObj, 3), compObj, 0); // IPluginBase::initialize(nullptr)
                    *reinterpret_cast<uint64_t*> (outObjPtrAddr) = 0;
                    loader->callGuestFunction (getVtableSlot (compObj, 0), compObj, iidProcAddr, outObjPtrAddr); // queryInterface(IAudioProcessor)
                    uint64_t procObj = *reinterpret_cast<const uint64_t*> (outObjPtrAddr);
                    if (procObj != 0)
                    {
                        callback (std::make_unique<EmulatedVST3Instance> (std::move (loader), desc, compObj, procObj), {});
                        return;
                    }
                }
            }
        }
    }

    callback (nullptr, "Could not instantiate emulated VST3 IComponent/IAudioProcessor.");
}
