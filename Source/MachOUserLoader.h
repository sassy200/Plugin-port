#pragma once

#include <juce_core/juce_core.h>

#if __has_include(<unicorn/unicorn.h>)
 #include <unicorn/unicorn.h>
#else
 #include <unicorn.h>
#endif

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

    // Diagnostics: first error that happened, and imports the guest called that we don't implement
    juce::String getLastError() const { return lastError; }
    juce::StringArray getUnresolvedImports() const;

private:
    struct CallRegs
    {
        uint64_t x[8] = {};
        double d[2] = {};
        uint64_t retX0 = 0;
        double retD0 = 0.0;
        double retD1 = 0.0;
        bool writeD0 = false;
        bool writeD1 = false;
    };

    using Handler = std::function<void (CallRegs&)>;

    struct MappedSegment
    {
        uint8_t* hostPtr;
        uint64_t guestAddr;
        size_t size;
    };

    struct InitSection
    {
        uint64_t addr;
        uint64_t size;
        bool isOffsets;
    };

    struct TlsPiece
    {
        uint64_t addr;
        uint64_t size;
    };

    bool parseAndMapMachO (const uint8_t* slicePtr, size_t sliceSize, juce::String& outError);
    void processChainedFixups (const uint8_t* fixupsData, size_t fixupsSize, const std::vector<uint64_t>& segGuestBases);
    void processDyldInfoRebases (const uint8_t* start, size_t size, const std::vector<uint64_t>& segGuestBases);
    void processDyldInfoBinds (const uint8_t* start, size_t size, const std::vector<uint64_t>& segGuestBases, bool isLazy);

    uint64_t getOrCreateTrampoline (const std::string& symbolName);
    Handler makeHandler (const std::string& symbolName);
    void dispatchTrampoline (uint32_t index);

    void setError (const juce::String& message);
    void noteUnresolved (const std::string& name);

    static void onCodeHook (uc_engine* engine, uint64_t address, uint32_t size, void* userData);
    static bool onUnmappedMemHook (uc_engine* engine, uc_mem_type type, uint64_t address, int size, int64_t value, void* userData);

    // Memory layout
    static constexpr size_t arenaSize = 256ull * 1024 * 1024;
    static constexpr size_t stackSize = 8ull * 1024 * 1024;
    static constexpr size_t exchangeSize = 4ull * 1024 * 1024;
    static constexpr size_t trampolineRegionSize = 128 * 1024;
    static constexpr uint64_t trampolineExitOffset = 64 * 1024;

    uc_engine* uc = nullptr;
    uc_hook codeHook = 0;
    uc_hook memHook = 0;

    uint8_t* arenaPtr = nullptr;
    uint8_t* stackPtr = nullptr;
    uint8_t* exchangePtr = nullptr;
    uint8_t* trampolinePtr = nullptr;
    size_t arenaOffset = 0;

    std::vector<MappedSegment> mappedSegments;
    std::unordered_map<std::string, uint64_t> exportedSymbols;
    std::unordered_map<std::string, uint64_t> importTrampolines;
    std::vector<std::string> trampolineIndexToName;
    std::vector<Handler> trampolineHandlers;

    std::vector<InitSection> initSections;
    std::vector<uint64_t> initFunctions;

    std::vector<TlsPiece> tlsRegularPieces;
    uint64_t tlsStart = UINT64_MAX;
    uint64_t tlsEnd = 0;
    uint64_t tlsBlock = 0;

    uint64_t minVmAddr = UINT64_MAX;
    uint64_t imageBase = 0;
    uint64_t vmSlide = 0;

    std::unordered_map<uint64_t, uint64_t> pthreadValues;
    uint64_t nextPthreadKey = 1;

    juce::String lastError;
    std::string lastImportCalled;
    std::vector<std::string> unresolvedImports;
    std::unordered_set<std::string> unresolvedSet;
    uint64_t firstAutoMapAddr = 0;
    bool stoppedByHost = false;
    bool loaded = false;

    std::mutex execMutex;
};
