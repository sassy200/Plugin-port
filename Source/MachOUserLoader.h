#pragma once

#include <juce_core/juce_core.h>
#include <unicorn/unicorn.h>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include <mutex>

class MachOUserLoader
{
public:
    MachOUserLoader();
    ~MachOUserLoader();

    bool loadBinary (const juce::File& binaryFile, juce::String& outError);
    void unload();

    uint64_t findExportedSymbol (const juce::String& name) const;
    uint64_t callGuestFunction (uint64_t funcAddr,
                                uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                                uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0);

    uint64_t guestAlloc (size_t size, size_t alignment = 16);
    void guestFree (uint64_t ptr);
    uint8_t* getExchangeBuffer (size_t requiredBytes);

    bool isLoaded() const { return loaded; }

private:
    uc_engine* uc = nullptr;
    uc_hook codeHook = 0;
    uc_hook memHook = 0;
    bool loaded = false;

    struct MappedRegion
    {
        uint8_t* hostPtr = nullptr;
        uint64_t guestAddr = 0;
        size_t size = 0;
    };
    std::vector<MappedRegion> mappedSegments;

    uint8_t* arenaPtr = nullptr;
    size_t arenaSize = 32 * 1024 * 1024; // 32 MB identity-mapped guest heap
    size_t arenaOffset = 0;

    uint8_t* stackPtr = nullptr;
    size_t stackSize = 2 * 1024 * 1024;  // 2 MB stack

    uint8_t* exchangePtr = nullptr;
    size_t exchangeSize = 2 * 1024 * 1024; // 2 MB audio/COM exchange buffer

    uint8_t* trampolinePtr = nullptr;
    static constexpr size_t trampolineRegionSize = 64 * 1024;
    static constexpr uint64_t trampolineExitOffset = 0xF000;

    uint64_t vmSlide = 0;
    uint64_t imageBase = 0;
    uint64_t minVmAddr = UINT64_MAX;

    std::unordered_map<std::string, uint64_t> exportedSymbols;
    std::unordered_map<std::string, uint64_t> importTrampolines;
    std::vector<std::string> trampolineIndexToName;
    std::vector<uint64_t> initFunctions;

    std::mutex execMutex;

    uint64_t getOrCreateTrampoline (const std::string& symbolName);
    bool parseAndMapMachO (const uint8_t* slicePtr, size_t sliceSize, juce::String& outError);
    void processChainedFixups (const uint8_t* fixupsData, size_t fixupsSize, const std::vector<uint64_t>& segGuestBases);
    void processDyldInfoBinds (const uint8_t* bindStart, size_t bindSize, const std::vector<uint64_t>& segGuestBases);
    void processDyldInfoRebases (const uint8_t* rebaseStart, size_t rebaseSize, const std::vector<uint64_t>& segGuestBases);

    static void onCodeHook (uc_engine* engine, uint64_t address, uint32_t size, void* userData);
    static bool onUnmappedMemHook (uc_engine* engine, uc_mem_type type, uint64_t address, int size, int64_t value, void* userData);

    void dispatchTrampoline (uint32_t index);
};
