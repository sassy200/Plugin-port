#include "MachOUserLoader.h"
#include <mach-o/loader.h>
#include <mach-o/fat.h>
#include <mach-o/nlist.h>
#include <libkern/OSByteOrder.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>

namespace
{
// If the app CRASHES right after loading a plugin, try removing UC_PROT_EXEC here.
// Without EXEC, Unicorn cannot fetch instructions (UC_ERR_FETCH_PROT).
constexpr uint32_t kGuestCodePerms = UC_PROT_READ | UC_PROT_WRITE | UC_PROT_EXEC;
constexpr uint32_t kGuestDataPerms = UC_PROT_READ | UC_PROT_WRITE;

constexpr uint32_t kSectInitFuncOffsets = 0x16; // S_INIT_FUNC_OFFSETS

constexpr uint64_t alignUp (uint64_t val, uint64_t align)
{
    return (val + align - 1) & ~(align - 1);
}

juce::String hexStr (uint64_t v)
{
    return "0x" + juce::String::toHexString (static_cast<juce::int64> (v));
}

float lowFloat (double d)
{
    float f;
    std::memcpy (&f, &d, 4);
    return f;
}

double packFloat (float f)
{
    double d = 0.0;
    std::memcpy (&d, &f, 4);
    return d;
}

// Self-contained Apple dyld chained fixup structs (works on all Xcode SDKs)
struct LocalChainedFixupsHeader
{
    uint32_t fixups_version;
    uint32_t starts_offset;
    uint32_t imports_offset;
    uint32_t symbols_offset;
    uint32_t imports_count;
    uint32_t imports_format;
    uint32_t symbols_format;
};

struct LocalChainedStartsInImage
{
    uint32_t seg_count;
    uint32_t seg_info_offset[1];
};

struct LocalChainedStartsInSegment
{
    uint32_t size;
    uint16_t page_size;
    uint16_t pointer_format;
    uint64_t segment_offset;
    uint32_t max_valid_pointer;
    uint16_t page_count;
    uint16_t page_start[1];
};

enum
{
    LOCAL_DYLD_CHAINED_PTR_ARM64E = 1,
    LOCAL_DYLD_CHAINED_PTR_64 = 2,
    LOCAL_DYLD_CHAINED_PTR_64_OFFSET = 6
};

uint64_t readULEB128 (const uint8_t*& p, const uint8_t* end)
{
    uint64_t result = 0;
    int bit = 0;
    while (p < end)
    {
        uint8_t byte = *p++;
        result |= uint64_t (byte & 0x7f) << bit;
        if ((byte & 0x80) == 0)
            break;
        bit += 7;
    }
    return result;
}

int64_t readSLEB128 (const uint8_t*& p, const uint8_t* end)
{
    int64_t result = 0;
    int bit = 0;
    uint8_t byte = 0;
    while (p < end)
    {
        byte = *p++;
        result |= int64_t (byte & 0x7f) << bit;
        bit += 7;
        if ((byte & 0x80) == 0)
            break;
    }
    if ((byte & 0x40) != 0 && bit < 64)
        result |= -(1LL << bit);
    return result;
}

// ---- math imports (double and float versions) ----
struct MathEntry
{
    double (*d1) (double) = nullptr;
    double (*d2) (double, double) = nullptr;
    float (*f1) (float) = nullptr;
    float (*f2) (float, float) = nullptr;
};

const std::unordered_map<std::string, MathEntry>& mathTable()
{
    static const std::unordered_map<std::string, MathEntry> table = []
    {
        std::unordered_map<std::string, MathEntry> m;

        auto add1 = [&m] (const char* n, double (*d) (double), float (*f) (float))
        {
            MathEntry a; a.d1 = d; m[std::string ("_") + n] = a;
            MathEntry b; b.f1 = f; m[std::string ("_") + n + "f"] = b;
        };

        auto add2 = [&m] (const char* n, double (*d) (double, double), float (*f) (float, float))
        {
            MathEntry a; a.d2 = d; m[std::string ("_") + n] = a;
            MathEntry b; b.f2 = f; m[std::string ("_") + n + "f"] = b;
        };

#define VST_M1(fn) add1 (#fn, [] (double v) { return std::fn (v); }, [] (float v) { return std::fn (v); });
#define VST_M2(fn) add2 (#fn, [] (double a, double b) { return std::fn (a, b); }, [] (float a, float b) { return std::fn (a, b); });
        VST_M1 (sin) VST_M1 (cos) VST_M1 (tan) VST_M1 (asin) VST_M1 (acos) VST_M1 (atan)
        VST_M1 (sinh) VST_M1 (cosh) VST_M1 (tanh) VST_M1 (asinh) VST_M1 (acosh) VST_M1 (atanh)
        VST_M1 (exp) VST_M1 (exp2) VST_M1 (expm1) VST_M1 (log) VST_M1 (log2) VST_M1 (log10) VST_M1 (log1p)
        VST_M1 (sqrt) VST_M1 (cbrt) VST_M1 (floor) VST_M1 (ceil) VST_M1 (fabs) VST_M1 (round) VST_M1 (trunc)
        VST_M2 (pow) VST_M2 (atan2) VST_M2 (fmod) VST_M2 (hypot) VST_M2 (copysign) VST_M2 (fmin) VST_M2 (fmax)
#undef VST_M1
#undef VST_M2

        MathEntry e10d; e10d.d1 = [] (double v) { return std::pow (10.0, v); };
        m["___exp10"] = e10d;
        MathEntry e10f; e10f.f1 = [] (float v) { return std::pow (10.0f, v); };
        m["___exp10f"] = e10f;

        return m;
    }();

    return table;
}
} // namespace

MachOUserLoader::MachOUserLoader() = default;

MachOUserLoader::~MachOUserLoader()
{
    unload();
}

void MachOUserLoader::setError (const juce::String& message)
{
    if (lastError.isEmpty())
        lastError = message;
}

void MachOUserLoader::noteUnresolved (const std::string& name)
{
    if (unresolvedSet.insert (name).second)
        unresolvedImports.push_back (name);
}

juce::StringArray MachOUserLoader::getUnresolvedImports() const
{
    juce::StringArray out;
    constexpr size_t maxShown = 30;

    for (size_t i = 0; i < unresolvedImports.size(); ++i)
    {
        if (i >= maxShown)
        {
            out.add ("... +" + juce::String (static_cast<int> (unresolvedImports.size() - maxShown)) + " more");
            break;
        }
        out.add (juce::String (unresolvedImports[i]));
    }
    return out;
}

void MachOUserLoader::unload()
{
    if (uc != nullptr)
    {
        if (codeHook != 0) uc_hook_del (uc, codeHook);
        if (memHook != 0) uc_hook_del (uc, memHook);
        uc_close (uc);
        uc = nullptr;
    }
    codeHook = 0;
    memHook = 0;

    for (const auto& seg : mappedSegments)
    {
        if (seg.hostPtr != nullptr)
            munmap (seg.hostPtr, seg.size);
    }
    mappedSegments.clear();

    if (arenaPtr)      { munmap (arenaPtr, arenaSize); arenaPtr = nullptr; }
    if (stackPtr)      { munmap (stackPtr, stackSize); stackPtr = nullptr; }
    if (exchangePtr)   { munmap (exchangePtr, exchangeSize); exchangePtr = nullptr; }
    if (trampolinePtr) { munmap (trampolinePtr, trampolineRegionSize); trampolinePtr = nullptr; }

    exportedSymbols.clear();
    importTrampolines.clear();
    trampolineIndexToName.clear();
    trampolineHandlers.clear();
    initSections.clear();
    initFunctions.clear();
    tlsRegularPieces.clear();
    pthreadValues.clear();
    tlsStart = UINT64_MAX;
    tlsEnd = 0;
    tlsBlock = 0;
    minVmAddr = UINT64_MAX;
    imageBase = 0;
    vmSlide = 0;
    arenaOffset = 0;
    nextPthreadKey = 1;
    loaded = false;
    // NOTE: lastError / unresolvedImports are kept on purpose so they can be read after a failure.
}

bool MachOUserLoader::loadBinary (const juce::File& binaryFile, juce::String& outError)
{
    unload();
    lastError.clear();
    lastImportCalled.clear();
    unresolvedImports.clear();
    unresolvedSet.clear();
    firstAutoMapAddr = 0;
    stoppedByHost = false;

    auto fail = [this, &outError] (const juce::String& msg)
    {
        outError = msg;
        setError (msg);
        unload();
        return false;
    };

    if (! binaryFile.existsAsFile())
        return fail ("Mach-O binary does not exist.");

    juce::MemoryBlock fileData;
    if (! binaryFile.loadFileAsData (fileData) || fileData.getSize() < sizeof (mach_header_64))
        return fail ("Failed to read Mach-O file.");

    const auto* base = static_cast<const uint8_t*> (fileData.getData());
    uint32_t magic = *reinterpret_cast<const uint32_t*> (base);
    uint64_t sliceOffset = 0;
    uint64_t sliceSize = fileData.getSize();

    if (magic == FAT_CIGAM || magic == FAT_MAGIC)
    {
        bool swap = (magic == FAT_CIGAM);
        const auto* fatHeader = reinterpret_cast<const fat_header*> (base);
        uint32_t nfat = swap ? OSSwapInt32 (fatHeader->nfat_arch) : fatHeader->nfat_arch;
        const auto* archs = reinterpret_cast<const fat_arch*> (base + sizeof (fat_header));
        bool foundArm64 = false;

        for (uint32_t i = 0; i < nfat && (sizeof (fat_header) + (i + 1) * sizeof (fat_arch)) <= fileData.getSize(); ++i)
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

        if (! foundArm64 || sliceOffset + sliceSize > fileData.getSize())
            return fail ("No Apple Silicon (arm64) slice found in VST3 binary.");
    }

    uc_err err = uc_open (UC_ARCH_ARM64, UC_MODE_ARM, &uc);
    if (err != UC_ERR_OK)
        return fail ("Unicorn init failed: " + juce::String (uc_strerror (err)));

    auto mapRegion = [this] (size_t sz, uint8_t*& outHostPtr, uint32_t perms) -> bool
    {
        void* p = mmap (nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return false;
        outHostPtr = static_cast<uint8_t*> (p);
        uc_err e = uc_mem_map_ptr (uc, reinterpret_cast<uint64_t> (outHostPtr), sz, perms, outHostPtr);
        return e == UC_ERR_OK;
    };

    if (! mapRegion (arenaSize, arenaPtr, kGuestDataPerms)
        || ! mapRegion (stackSize, stackPtr, kGuestDataPerms)
        || ! mapRegion (exchangeSize, exchangePtr, kGuestDataPerms)
        || ! mapRegion (trampolineRegionSize, trampolinePtr, kGuestCodePerms))
        return fail ("Failed to map Unicorn memory regions.");

    // Fill trampoline region with ARM64 RET (0xd65f03c0) instructions
    auto* trampWords = reinterpret_cast<uint32_t*> (trampolinePtr);
    for (size_t i = 0; i < trampolineRegionSize / 4; ++i)
        trampWords[i] = 0xd65f03c0;

    uint64_t spTop = reinterpret_cast<uint64_t> (stackPtr) + stackSize - 64;
    uc_reg_write (uc, UC_ARM64_REG_SP, &spTop);

    // Enable FP/NEON
    uint64_t cpacr = (3ULL << 20);
    uc_reg_write (uc, UC_ARM64_REG_CPACR_EL1, &cpacr);

    juce::String parseError;
    if (! parseAndMapMachO (base + sliceOffset, static_cast<size_t> (sliceSize), parseError))
        return fail (parseError);

    uint64_t trampStart = reinterpret_cast<uint64_t> (trampolinePtr);
    uint64_t trampEnd = trampStart + trampolineExitOffset - 1;
    uc_hook_add (uc, &codeHook, UC_HOOK_CODE, (void*) onCodeHook, this, trampStart, trampEnd);
    uc_hook_add (uc, &memHook, UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED, (void*) onUnmappedMemHook, this, 1, 0);

    loaded = true;

    // Run C++ static initializers; failures are recorded in lastError
    for (uint64_t initFn : initFunctions)
    {
        if (initFn != 0)
            callGuestFunction (initFn, 0, 0, 0, 0);
    }

    return true;
}

bool MachOUserLoader::parseAndMapMachO (const uint8_t* slicePtr, size_t sliceSize, juce::String& outError)
{
    const auto* header = reinterpret_cast<const mach_header_64*> (slicePtr);
    if (header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64)
    {
        outError = "Not a valid 64-bit arm64 Mach-O binary.";
        return false;
    }

    std::vector<const segment_command_64*> segCmds;
    const symtab_command* symtabCmd = nullptr;
    const dyld_info_command* dyldInfoCmd = nullptr;
    const linkedit_data_command* chainedFixupsCmd = nullptr;

    const uint8_t* cmdPtr = slicePtr + sizeof (mach_header_64);
    for (uint32_t i = 0; i < header->ncmds; ++i)
    {
        if (cmdPtr + sizeof (load_command) > slicePtr + sliceSize)
            break;
        const auto* lc = reinterpret_cast<const load_command*> (cmdPtr);
        if (lc->cmdsize < sizeof (load_command) || cmdPtr + lc->cmdsize > slicePtr + sliceSize)
            break;

        if (lc->cmd == LC_SEGMENT_64)
        {
            const auto* seg = reinterpret_cast<const segment_command_64*> (cmdPtr);
            segCmds.push_back (seg);
            if (std::strcmp (seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0)
            {
                if (seg->vmaddr < minVmAddr)
                    minVmAddr = seg->vmaddr;
            }
        }
        else if (lc->cmd == LC_SYMTAB)
            symtabCmd = reinterpret_cast<const symtab_command*> (cmdPtr);
        else if (lc->cmd == LC_DYLD_INFO || lc->cmd == LC_DYLD_INFO_ONLY)
            dyldInfoCmd = reinterpret_cast<const dyld_info_command*> (cmdPtr);
        else if (lc->cmd == LC_DYLD_CHAINED_FIXUPS)
            chainedFixupsCmd = reinterpret_cast<const linkedit_data_command*> (cmdPtr);

        cmdPtr += lc->cmdsize;
    }

    if (minVmAddr == UINT64_MAX)
    {
        outError = "No loadable Mach-O segments found.";
        return false;
    }

    uint64_t maxVmEnd = 0;
    for (const auto* seg : segCmds)
    {
        if (std::strcmp (seg->segname, "__PAGEZERO") == 0 || seg->vmsize == 0)
            continue;
        maxVmEnd = std::max (maxVmEnd, seg->vmaddr + seg->vmsize);
    }

    size_t totalImageSize = static_cast<size_t> (alignUp (maxVmEnd - minVmAddr, 16384));
    void* imageMem = mmap (nullptr, totalImageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (imageMem == MAP_FAILED)
    {
        outError = "Out of memory mapping Mach-O image.";
        return false;
    }

    imageBase = reinterpret_cast<uint64_t> (imageMem);
    vmSlide = imageBase - minVmAddr;

    uc_err err = uc_mem_map_ptr (uc, imageBase, totalImageSize, kGuestCodePerms, imageMem);
    if (err != UC_ERR_OK)
    {
        munmap (imageMem, totalImageSize);
        outError = "Unicorn failed to map Mach-O image: " + juce::String (uc_strerror (err));
        return false;
    }
    mappedSegments.push_back ({ static_cast<uint8_t*> (imageMem), imageBase, totalImageSize });

    std::vector<uint64_t> segGuestBases;
    for (const auto* seg : segCmds)
    {
        if (std::strcmp (seg->segname, "__PAGEZERO") == 0 || seg->vmsize == 0)
        {
            segGuestBases.push_back (0);
            continue;
        }

        uint64_t dstGuest = seg->vmaddr + vmSlide;
        segGuestBases.push_back (dstGuest);

        if (seg->filesize > 0 && seg->fileoff + seg->filesize <= sliceSize)
            std::memcpy (reinterpret_cast<void*> (dstGuest), slicePtr + seg->fileoff, static_cast<size_t> (seg->filesize));

        // Remember interesting sections (init functions, thread-locals). Read them AFTER fixups.
        const auto* sects = reinterpret_cast<const section_64*> (reinterpret_cast<const uint8_t*> (seg) + sizeof (segment_command_64));
        for (uint32_t s = 0; s < seg->nsects; ++s)
        {
            const uint32_t type = sects[s].flags & SECTION_TYPE;

            if (type == S_MOD_INIT_FUNC_POINTERS)
                initSections.push_back ({ sects[s].addr, sects[s].size, false });
            else if (type == kSectInitFuncOffsets)
                initSections.push_back ({ sects[s].addr, sects[s].size, true });
            else if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL)
            {
                tlsStart = std::min<uint64_t> (tlsStart, sects[s].addr);
                tlsEnd = std::max<uint64_t> (tlsEnd, sects[s].addr + sects[s].size);
                if (type == S_THREAD_LOCAL_REGULAR)
                    tlsRegularPieces.push_back ({ sects[s].addr, sects[s].size });
            }
        }
    }

    // Export symbol table
    if (symtabCmd != nullptr && symtabCmd->stroff + symtabCmd->strsize <= sliceSize)
    {
        const auto* syms = reinterpret_cast<const nlist_64*> (slicePtr + symtabCmd->symoff);
        const char* strtab = reinterpret_cast<const char*> (slicePtr + symtabCmd->stroff);

        for (uint32_t i = 0; i < symtabCmd->nsyms; ++i)
        {
            uint32_t strx = syms[i].n_un.n_strx;
            if (strx == 0 || strx >= symtabCmd->strsize)
                continue;
            if ((syms[i].n_type & N_TYPE) == N_SECT && (syms[i].n_type & N_EXT))
            {
                std::string name (strtab + strx);
                exportedSymbols[name] = syms[i].n_value + vmSlide;
            }
        }
    }

    // Apply Chained Fixups or classic Dyld Info rebases/binds
    if (chainedFixupsCmd != nullptr && chainedFixupsCmd->dataoff + chainedFixupsCmd->datasize <= sliceSize)
    {
        processChainedFixups (slicePtr + chainedFixupsCmd->dataoff, chainedFixupsCmd->datasize, segGuestBases);
    }
    else if (dyldInfoCmd != nullptr)
    {
        if (dyldInfoCmd->rebase_size > 0 && dyldInfoCmd->rebase_off + dyldInfoCmd->rebase_size <= sliceSize)
            processDyldInfoRebases (slicePtr + dyldInfoCmd->rebase_off, dyldInfoCmd->rebase_size, segGuestBases);
        if (dyldInfoCmd->bind_size > 0 && dyldInfoCmd->bind_off + dyldInfoCmd->bind_size <= sliceSize)
            processDyldInfoBinds (slicePtr + dyldInfoCmd->bind_off, dyldInfoCmd->bind_size, segGuestBases, false);
        if (dyldInfoCmd->lazy_bind_size > 0 && dyldInfoCmd->lazy_bind_off + dyldInfoCmd->lazy_bind_size <= sliceSize)
            processDyldInfoBinds (slicePtr + dyldInfoCmd->lazy_bind_off, dyldInfoCmd->lazy_bind_size, segGuestBases, true);
    }

    // Read static initializers now that pointers are fixed up
    for (const auto& sec : initSections)
    {
        if (sec.isOffsets)
        {
            const auto* offs = reinterpret_cast<const uint32_t*> (sec.addr + vmSlide);
            for (size_t k = 0; k < sec.size / sizeof (uint32_t); ++k)
                initFunctions.push_back (imageBase + offs[k]);
        }
        else
        {
            const auto* ptrs = reinterpret_cast<const uint64_t*> (sec.addr + vmSlide);
            for (size_t k = 0; k < sec.size / sizeof (uint64_t); ++k)
                if (ptrs[k] != 0)
                    initFunctions.push_back (ptrs[k]);
        }
    }

    // Build the thread-local storage block (single "thread")
    if (tlsEnd > tlsStart && tlsStart != UINT64_MAX)
    {
        tlsBlock = guestAlloc (static_cast<size_t> (tlsEnd - tlsStart) + 64, 64);
        if (tlsBlock != 0)
        {
            for (const auto& piece : tlsRegularPieces)
                std::memcpy (reinterpret_cast<void*> (tlsBlock + (piece.addr - tlsStart)),
                             reinterpret_cast<const void*> (piece.addr + vmSlide),
                             static_cast<size_t> (piece.size));
        }
    }

    return true;
}

void MachOUserLoader::processChainedFixups (const uint8_t* fixupsData, size_t fixupsSize, const std::vector<uint64_t>& segGuestBases)
{
    if (fixupsSize < sizeof (LocalChainedFixupsHeader))
        return;

    const auto* hdr = reinterpret_cast<const LocalChainedFixupsHeader*> (fixupsData);
    const char* symPool = reinterpret_cast<const char*> (fixupsData + hdr->symbols_offset);
    const auto* startsInImg = reinterpret_cast<const LocalChainedStartsInImage*> (fixupsData + hdr->starts_offset);

    auto importName = [&] (uint32_t ordinal) -> std::string
    {
        if (ordinal >= hdr->imports_count)
            return {};

        const uint8_t* importsBase = fixupsData + hdr->imports_offset;
        uint32_t nameOff = 0;

        if (hdr->imports_format == 1)       // DYLD_CHAINED_IMPORT
            nameOff = reinterpret_cast<const uint32_t*> (importsBase)[ordinal] >> 9;
        else if (hdr->imports_format == 2)  // DYLD_CHAINED_IMPORT_ADDEND
            nameOff = reinterpret_cast<const uint32_t*> (importsBase)[ordinal * 2] >> 9;
        else if (hdr->imports_format == 3)  // DYLD_CHAINED_IMPORT_ADDEND64
            nameOff = static_cast<uint32_t> (reinterpret_cast<const uint64_t*> (importsBase)[ordinal * 2] >> 32);
        else
            return {};

        return std::string (symPool + nameOff);
    };

    for (uint32_t segIdx = 0; segIdx < startsInImg->seg_count; ++segIdx)
    {
        uint32_t segOffset = startsInImg->seg_info_offset[segIdx];
        if (segOffset == 0 || segIdx >= segGuestBases.size() || segGuestBases[segIdx] == 0)
            continue;

        const auto* segInfo = reinterpret_cast<const LocalChainedStartsInSegment*> (fixupsData + hdr->starts_offset + segOffset);
        uint64_t segBase = imageBase + segInfo->segment_offset;

        for (uint16_t pageIdx = 0; pageIdx < segInfo->page_count; ++pageIdx)
        {
            uint16_t pageStart = segInfo->page_start[pageIdx];
            if (pageStart == 0xFFFF) // DYLD_CHAINED_PTR_START_NONE
                continue;

            uint64_t pageAddr = segBase + static_cast<uint64_t> (pageIdx) * segInfo->page_size + pageStart;
            while (true)
            {
                auto* slot = reinterpret_cast<uint64_t*> (pageAddr);
                uint64_t raw = *slot;
                bool isBind = false;
                uint64_t nextStride = 0;

                if (segInfo->pointer_format == LOCAL_DYLD_CHAINED_PTR_64 || segInfo->pointer_format == LOCAL_DYLD_CHAINED_PTR_64_OFFSET)
                {
                    isBind = ((raw >> 63) & 1ULL) != 0;
                    nextStride = ((raw >> 51) & 0xFFFULL) * 4ULL;

                    if (isBind)
                    {
                        auto name = importName (static_cast<uint32_t> (raw & 0xFFFFFFULL));
                        if (! name.empty())
                            *slot = getOrCreateTrampoline (name);
                    }
                    else
                    {
                        uint64_t target = raw & 0xFFFFFFFFFULL; // low 36 bits
                        if (segInfo->pointer_format == LOCAL_DYLD_CHAINED_PTR_64_OFFSET)
                            *slot = imageBase + target;
                        else
                            *slot = target + vmSlide;
                    }
                }
                else
                {
                    bool isAuth = ((raw >> 63) & 1ULL) != 0;
                    isBind = ((raw >> 62) & 1ULL) != 0;
                    nextStride = ((raw >> 51) & 0x7FFULL) * 8ULL;

                    if (isBind)
                    {
                        auto name = importName (static_cast<uint32_t> (raw & 0xFFFFULL));
                        if (! name.empty())
                            *slot = getOrCreateTrampoline (name);
                    }
                    else
                    {
                        uint64_t target = isAuth ? (raw & 0xFFFFFFFFULL) : (raw & 0x7FFFFFFFFFFULL);
                        *slot = (target < minVmAddr) ? (imageBase + target) : (target + vmSlide);
                    }
                }

                if (nextStride == 0)
                    break;
                pageAddr += nextStride;
            }
        }
    }
}

void MachOUserLoader::processDyldInfoRebases (const uint8_t* start, size_t size, const std::vector<uint64_t>& segGuestBases)
{
    const uint8_t* p = start;
    const uint8_t* end = start + size;
    uint8_t segIdx = 0;
    uint64_t segOffset = 0;

    auto rebaseOne = [&]
    {
        if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
            *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) += vmSlide;
    };

    while (p < end)
    {
        uint8_t imm = *p & 0x0F;
        uint8_t opcode = *p & 0xF0;
        ++p;

        switch (opcode)
        {
            case REBASE_OPCODE_DONE: return;
            case REBASE_OPCODE_SET_TYPE_IMM: break;
            case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
                segIdx = imm;
                segOffset = readULEB128 (p, end);
                break;
            case REBASE_OPCODE_ADD_ADDR_ULEB:
                segOffset += readULEB128 (p, end);
                break;
            case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
                segOffset += imm * sizeof (uint64_t);
                break;
            case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
                for (uint8_t i = 0; i < imm; ++i)
                {
                    rebaseOne();
                    segOffset += sizeof (uint64_t);
                }
                break;
            case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
            {
                uint64_t count = readULEB128 (p, end);
                for (uint64_t i = 0; i < count; ++i)
                {
                    rebaseOne();
                    segOffset += sizeof (uint64_t);
                }
                break;
            }
            case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
                rebaseOne();
                segOffset += sizeof (uint64_t) + readULEB128 (p, end);
                break;
            case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
            {
                uint64_t count = readULEB128 (p, end);
                uint64_t skip = readULEB128 (p, end);
                for (uint64_t i = 0; i < count; ++i)
                {
                    rebaseOne();
                    segOffset += sizeof (uint64_t) + skip;
                }
                break;
            }
            default: break;
        }
    }
}

void MachOUserLoader::processDyldInfoBinds (const uint8_t* start, size_t size, const std::vector<uint64_t>& segGuestBases, bool isLazy)
{
    const uint8_t* p = start;
    const uint8_t* end = start + size;
    uint8_t segIdx = 0;
    uint64_t segOffset = 0;
    std::string symbolName;

    auto bindOne = [&]
    {
        if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0 && ! symbolName.empty())
            *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) = getOrCreateTrampoline (symbolName);
    };

    while (p < end)
    {
        uint8_t imm = *p & 0x0F;
        uint8_t opcode = *p & 0xF0;
        ++p;

        switch (opcode)
        {
            case BIND_OPCODE_DONE:
                if (isLazy)
                    break; // lazy bind streams have a DONE after every entry
                return;
            case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM: break;
            case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB: (void) readULEB128 (p, end); break;
            case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM: break;
            case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
                symbolName = reinterpret_cast<const char*> (p);
                p += symbolName.size() + 1;
                break;
            case BIND_OPCODE_SET_TYPE_IMM: break;
            case BIND_OPCODE_SET_ADDEND_SLEB: (void) readSLEB128 (p, end); break;
            case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
                segIdx = imm;
                segOffset = readULEB128 (p, end);
                break;
            case BIND_OPCODE_ADD_ADDR_ULEB:
                segOffset += readULEB128 (p, end);
                break;
            case BIND_OPCODE_DO_BIND:
                bindOne();
                segOffset += sizeof (uint64_t);
                break;
            case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
                bindOne();
                segOffset += sizeof (uint64_t) + readULEB128 (p, end);
                break;
            case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
                bindOne();
                segOffset += sizeof (uint64_t) + imm * sizeof (uint64_t);
                break;
            case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            {
                uint64_t count = readULEB128 (p, end);
                uint64_t skip = readULEB128 (p, end);
                for (uint64_t i = 0; i < count; ++i)
                {
                    bindOne();
                    segOffset += sizeof (uint64_t) + skip;
                }
                break;
            }
            default: break;
        }
    }
}

uint64_t MachOUserLoader::getOrCreateTrampoline (const std::string& symbolName)
{
    auto it = importTrampolines.find (symbolName);
    if (it != importTrampolines.end())
        return it->second;

    uint32_t idx = static_cast<uint32_t> (trampolineIndexToName.size());
    if ((idx + 1) * 8ULL >= trampolineExitOffset)
    {
        setError ("Too many imported symbols for the trampoline region.");
        return reinterpret_cast<uint64_t> (trampolinePtr);
    }

    trampolineIndexToName.push_back (symbolName);
    trampolineHandlers.push_back (makeHandler (symbolName));
    uint64_t addr = reinterpret_cast<uint64_t> (trampolinePtr) + static_cast<uint64_t> (idx) * 8ULL;
    importTrampolines[symbolName] = addr;
    return addr;
}

MachOUserLoader::Handler MachOUserLoader::makeHandler (const std::string& n)
{
    // ---- math ----
    const auto& mt = mathTable();
    if (auto it = mt.find (n); it != mt.end())
    {
        const MathEntry e = it->second;
        if (e.d1) return [e] (CallRegs& r) { r.retD0 = e.d1 (r.d[0]); r.writeD0 = true; };
        if (e.d2) return [e] (CallRegs& r) { r.retD0 = e.d2 (r.d[0], r.d[1]); r.writeD0 = true; };
        if (e.f1) return [e] (CallRegs& r) { r.retD0 = packFloat (e.f1 (lowFloat (r.d[0]))); r.writeD0 = true; };
        if (e.f2) return [e] (CallRegs& r) { r.retD0 = packFloat (e.f2 (lowFloat (r.d[0]), lowFloat (r.d[1]))); r.writeD0 = true; };
    }

    auto is = [&n] (std::initializer_list<const char*> names)
    {
        for (const char* s : names)
            if (n == s)
                return true;
        return false;
    };

    if (is ({ "___sincos_stret" }))
        return [] (CallRegs& r) { r.retD0 = std::sin (r.d[0]); r.retD1 = std::cos (r.d[0]); r.writeD0 = r.writeD1 = true; };

    if (is ({ "___sincosf_stret" }))
        return [] (CallRegs& r)
        {
            float a = lowFloat (r.d[0]);
            r.retD0 = packFloat (std::sin (a));
            r.retD1 = packFloat (std::cos (a));
            r.writeD0 = r.writeD1 = true;
        };

    // ---- memory allocation (C and C++ operators; note the extra leading underscore on mangled names) ----
    if (is ({ "_malloc", "__Znwm", "__Znam", "__ZnwmRKSt9nothrow_t", "__ZnamRKSt9nothrow_t", "_valloc" }))
        return [this] (CallRegs& r) { r.retX0 = guestAlloc (static_cast<size_t> (r.x[0])); };

    if (is ({ "__ZnwmSt11align_val_t", "__ZnamSt11align_val_t" }))
        return [this] (CallRegs& r) { r.retX0 = guestAlloc (static_cast<size_t> (r.x[0]), static_cast<size_t> (std::max<uint64_t> (16, r.x[1]))); };

    if (is ({ "_calloc" }))
        return [this] (CallRegs& r) { r.retX0 = guestAlloc (static_cast<size_t> (r.x[0] * r.x[1])); };

    if (is ({ "_aligned_alloc" }))
        return [this] (CallRegs& r) { r.retX0 = guestAlloc (static_cast<size_t> (r.x[1]), static_cast<size_t> (std::max<uint64_t> (16, r.x[0]))); };

    if (is ({ "_posix_memalign" }))
        return [this] (CallRegs& r)
        {
            uint64_t p = guestAlloc (static_cast<size_t> (r.x[2]), static_cast<size_t> (std::max<uint64_t> (16, r.x[1])));
            if (r.x[0] != 0)
                *reinterpret_cast<uint64_t*> (r.x[0]) = p;
            r.retX0 = (p != 0) ? 0 : 12;
        };

    if (is ({ "_realloc" }))
        return [this] (CallRegs& r)
        {
            const uint64_t oldPtr = r.x[0];
            const size_t newSize = static_cast<size_t> (r.x[1]);
            uint64_t p = guestAlloc (newSize);
            if (p != 0 && oldPtr != 0)
            {
                const size_t oldSize = static_cast<size_t> (*(reinterpret_cast<const uint64_t*> (oldPtr) - 1));
                std::memcpy (reinterpret_cast<void*> (p), reinterpret_cast<const void*> (oldPtr), std::min (oldSize, newSize));
            }
            r.retX0 = p;
        };

    if (is ({ "_malloc_size" }))
        return [] (CallRegs& r) { r.retX0 = (r.x[0] != 0) ? *(reinterpret_cast<const uint64_t*> (r.x[0]) - 1) : 0; };

    if (is ({ "_free", "__ZdlPv", "__ZdaPv", "__ZdlPvm", "__ZdaPvm",
              "__ZdlPvSt11align_val_t", "__ZdaPvSt11align_val_t",
              "__ZdlPvmSt11align_val_t", "__ZdaPvmSt11align_val_t" }))
        return [this] (CallRegs& r) { guestFree (r.x[0]); };

    // ---- memory / string ----
    if (is ({ "_memcpy", "_memmove", "___memcpy_chk", "___memmove_chk" }))
        return [] (CallRegs& r)
        {
            std::memmove (reinterpret_cast<void*> (r.x[0]), reinterpret_cast<const void*> (r.x[1]), static_cast<size_t> (r.x[2]));
            r.retX0 = r.x[0];
        };

    if (is ({ "_memset", "___memset_chk" }))
        return [] (CallRegs& r)
        {
            std::memset (reinterpret_cast<void*> (r.x[0]), static_cast<int> (r.x[1]), static_cast<size_t> (r.x[2]));
            r.retX0 = r.x[0];
        };

    if (is ({ "_bzero" }))
        return [] (CallRegs& r) { std::memset (reinterpret_cast<void*> (r.x[0]), 0, static_cast<size_t> (r.x[1])); };

    if (is ({ "_memcmp" }))
        return [] (CallRegs& r)
        {
            r.retX0 = static_cast<uint64_t> (static_cast<int64_t> (std::memcmp (reinterpret_cast<const void*> (r.x[0]),
                                                                                  reinterpret_cast<const void*> (r.x[1]),
                                                                                  static_cast<size_t> (r.x[2]))));
        };

    if (is ({ "_strlen" }))
        return [] (CallRegs& r) { r.retX0 = std::strlen (reinterpret_cast<const char*> (r.x[0])); };

    if (is ({ "_strcmp" }))
        return [] (CallRegs& r)
        {
            r.retX0 = static_cast<uint64_t> (static_cast<int64_t> (std::strcmp (reinterpret_cast<const char*> (r.x[0]),
                                                                                  reinterpret_cast<const char*> (r.x[1]))));
        };

    if (is ({ "_strncmp" }))
        return [] (CallRegs& r)
        {
            r.retX0 = static_cast<uint64_t> (static_cast<int64_t> (std::strncmp (reinterpret_cast<const char*> (r.x[0]),
                                                                                   reinterpret_cast<const char*> (r.x[1]),
                                                                                   static_cast<size_t> (r.x[2]))));
        };

    if (is ({ "_strcpy" }))
        return [] (CallRegs& r)
        {
            std::strcpy (reinterpret_cast<char*> (r.x[0]), reinterpret_cast<const char*> (r.x[1]));
            r.retX0 = r.x[0];
        };

    if (is ({ "_strncpy" }))
        return [] (CallRegs& r)
        {
            std::strncpy (reinterpret_cast<char*> (r.x[0]), reinterpret_cast<const char*> (r.x[1]), static_cast<size_t> (r.x[2]));
            r.retX0 = r.x[0];
        };

    if (is ({ "_strchr" }))
        return [] (CallRegs& r) { r.retX0 = reinterpret_cast<uint64_t> (std::strchr (reinterpret_cast<const char*> (r.x[0]), static_cast<int> (r.x[1]))); };

    if (is ({ "_strrchr" }))
        return [] (CallRegs& r) { r.retX0 = reinterpret_cast<uint64_t> (std::strrchr (reinterpret_cast<const char*> (r.x[0]), static_cast<int> (r.x[1]))); };

    // ---- C++ runtime ----
    if (is ({ "___cxa_guard_acquire" }))
        return [] (CallRegs& r) { r.retX0 = (*reinterpret_cast<const uint64_t*> (r.x[0]) == 0) ? 1 : 0; };

    if (is ({ "___cxa_guard_release" }))
        return [] (CallRegs& r) { *reinterpret_cast<uint64_t*> (r.x[0]) = 1; };

    if (is ({ "___cxa_guard_abort", "___cxa_atexit", "_atexit", "___cxa_thread_atexit", "___cxa_finalize" }))
        return [] (CallRegs& r) { r.retX0 = 0; };

    // Things that must never silently continue: stop emulation and report
    if (is ({ "_abort", "___stack_chk_fail", "___cxa_pure_virtual", "___cxa_throw", "___cxa_rethrow",
              "_exit", "__exit", "___assert_rtn" }))
        return [this, n] (CallRegs&)
        {
            setError ("Guest called " + juce::String (n) + " (plugin aborted or threw an exception)");
            stoppedByHost = true;
            if (uc != nullptr)
                uc_emu_stop (uc);
        };

    // ---- thread-local variables ----
    if (is ({ "__tlv_bootstrap", "_tlv_get_addr" }))
        return [this] (CallRegs& r)
        {
            uint64_t offset = 0;
            if (r.x[0] != 0)
                offset = *reinterpret_cast<const uint64_t*> (r.x[0] + 16); // TLV descriptor: thunk, key, offset
            r.retX0 = tlsBlock + offset;
        };

    // ---- threading: single-threaded emulation, so locks are no-ops ----
    if (is ({ "_pthread_mutex_lock", "_pthread_mutex_unlock", "_pthread_mutex_trylock", "_pthread_mutex_init",
              "_pthread_mutex_destroy", "_pthread_mutexattr_init", "_pthread_mutexattr_settype",
              "_pthread_mutexattr_destroy", "_pthread_cond_init", "_pthread_cond_destroy",
              "_pthread_cond_signal", "_pthread_cond_broadcast", "_pthread_rwlock_init",
              "_pthread_rwlock_rdlock", "_pthread_rwlock_wrlock", "_pthread_rwlock_unlock",
              "_pthread_rwlock_destroy", "_os_unfair_lock_lock", "_os_unfair_lock_unlock" }))
        return [] (CallRegs& r) { r.retX0 = 0; };

    if (is ({ "_pthread_self" }))
        return [] (CallRegs& r) { r.retX0 = 1; };

    if (is ({ "_pthread_main_np" }))
        return [] (CallRegs& r) { r.retX0 = 1; };

    if (is ({ "_pthread_key_create" }))
        return [this] (CallRegs& r)
        {
            if (r.x[0] != 0)
                *reinterpret_cast<uint64_t*> (r.x[0]) = nextPthreadKey++;
            r.retX0 = 0;
        };

    if (is ({ "_pthread_getspecific" }))
        return [this] (CallRegs& r)
        {
            auto it = pthreadValues.find (r.x[0]);
            r.retX0 = (it != pthreadValues.end()) ? it->second : 0;
        };

    if (is ({ "_pthread_setspecific" }))
        return [this] (CallRegs& r) { pthreadValues[r.x[0]] = r.x[1]; r.retX0 = 0; };

    // Takes a guest callback, which we cannot run from here yet: report it clearly
    if (is ({ "_pthread_once" }))
        return [this] (CallRegs& r) { noteUnresolved ("_pthread_once (init routine NOT run)"); r.retX0 = 0; };

    // ---- a small allow-list of host functions that are safe to call directly ----
    static const std::unordered_set<std::string> nativeOk {
        "mach_absolute_time", "mach_timebase_info", "gettimeofday", "clock_gettime", "time",
        "strtol", "strtoul", "atoi", "toupper", "tolower", "abs", "labs", "getenv",
        "arc4random", "rand", "srand", "strcasecmp", "strncasecmp", "strstr", "strcat", "strncat"
    };

    const std::string raw = (! n.empty() && n[0] == '_') ? n.substr (1) : n;
    if (nativeOk.count (raw) != 0)
    {
        if (void* fn = dlsym (RTLD_DEFAULT, raw.c_str()))
        {
            return [fn] (CallRegs& r)
            {
                using Fn6 = uint64_t (*) (uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
                r.retX0 = reinterpret_cast<Fn6> (fn) (r.x[0], r.x[1], r.x[2], r.x[3], r.x[4], r.x[5]);
            };
        }
    }

    return {}; // not implemented: reported when the guest actually calls it
}

uint64_t MachOUserLoader::findExportedSymbol (const juce::String& name) const
{
    auto it = exportedSymbols.find (name.toStdString());
    if (it != exportedSymbols.end())
        return it->second;
    auto itUnderscore = exportedSymbols.find ("_" + name.toStdString());
    if (itUnderscore != exportedSymbols.end())
        return itUnderscore->second;
    return 0;
}

uint64_t MachOUserLoader::guestAlloc (size_t size, size_t alignment)
{
    if (arenaPtr == nullptr)
        return 0;

    if (alignment < 16)
        alignment = 16;

    // 16 bytes in front of every block hold its size (used by realloc)
    size_t start = static_cast<size_t> (alignUp (arenaOffset + 16, alignment));
    if (start + size > arenaSize)
    {
        setError ("Guest memory arena exhausted (asked for " + juce::String (static_cast<juce::int64> (size)) + " bytes).");
        return 0;
    }

    uint64_t ptr = reinterpret_cast<uint64_t> (arenaPtr) + start;
    *(reinterpret_cast<uint64_t*> (ptr) - 1) = size;
    arenaOffset = start + size;
    // No memset: the arena is fresh zeroed memory and blocks are never reused.
    return ptr;
}

void MachOUserLoader::guestFree (uint64_t)
{
    // Arena-backed allocations are released on unload
}

uint8_t* MachOUserLoader::getExchangeBuffer (size_t requiredBytes)
{
    if (requiredBytes > exchangeSize)
        return nullptr;
    return exchangePtr;
}

uint64_t MachOUserLoader::callGuestFunction (uint64_t funcAddr,
                                             uint64_t a0, uint64_t a1, uint64_t a2,
                                             uint64_t a3, uint64_t a4, uint64_t a5)
{
    if (! loaded || uc == nullptr || funcAddr == 0)
        return 0;

    std::lock_guard<std::mutex> lock (execMutex);
    stoppedByHost = false;

    uint64_t exitSentinel = reinterpret_cast<uint64_t> (trampolinePtr) + trampolineExitOffset;
    uint64_t prevLR = 0, prevPC = 0;
    uc_reg_read (uc, UC_ARM64_REG_LR, &prevLR);
    uc_reg_read (uc, UC_ARM64_REG_PC, &prevPC);

    uc_reg_write (uc, UC_ARM64_REG_X0, &a0);
    uc_reg_write (uc, UC_ARM64_REG_X1, &a1);
    uc_reg_write (uc, UC_ARM64_REG_X2, &a2);
    uc_reg_write (uc, UC_ARM64_REG_X3, &a3);
    uc_reg_write (uc, UC_ARM64_REG_X4, &a4);
    uc_reg_write (uc, UC_ARM64_REG_X5, &a5);
    uc_reg_write (uc, UC_ARM64_REG_LR, &exitSentinel);

    const juce::uint32 startMs = juce::Time::getMillisecondCounter();
    const uint64_t timeoutMicros = 8ULL * 1000ULL * 1000ULL; // never hang the app longer than 8 s

    uc_err e = uc_emu_start (uc, funcAddr, exitSentinel, timeoutMicros, 0);

    uint64_t pc = 0;
    uc_reg_read (uc, UC_ARM64_REG_PC, &pc);

    if (e != UC_ERR_OK)
    {
        juce::String msg = "Guest stopped: " + juce::String (uc_strerror (e))
                           + " at pc=" + hexStr (pc) + " (vm " + hexStr (pc - vmSlide) + ")"
                           + ", function vm " + hexStr (funcAddr - vmSlide);
        if (! lastImportCalled.empty())
            msg << ", last import called: " << juce::String (lastImportCalled);
        if (firstAutoMapAddr != 0)
            msg << ", first bad address auto-mapped: " << hexStr (firstAutoMapAddr);
        setError (msg);
    }
    else if (! stoppedByHost && (juce::Time::getMillisecondCounter() - startMs) >= 7500)
    {
        setError ("Guest call timed out (8 s) at pc=" + hexStr (pc) + " (vm " + hexStr (pc - vmSlide) + ")");
    }

    uint64_t retVal = 0;
    uc_reg_read (uc, UC_ARM64_REG_X0, &retVal);
    uc_reg_write (uc, UC_ARM64_REG_LR, &prevLR);
    uc_reg_write (uc, UC_ARM64_REG_PC, &prevPC);
    return retVal;
}

void MachOUserLoader::onCodeHook (uc_engine*, uint64_t address, uint32_t, void* userData)
{
    auto* self = static_cast<MachOUserLoader*> (userData);
    uint64_t trampStart = reinterpret_cast<uint64_t> (self->trampolinePtr);
    if (address >= trampStart && address < trampStart + trampolineExitOffset)
    {
        uint32_t idx = static_cast<uint32_t> ((address - trampStart) / 8ULL);
        self->dispatchTrampoline (idx);
    }
}

bool MachOUserLoader::onUnmappedMemHook (uc_engine* engine, uc_mem_type, uint64_t address, int, int64_t, void* userData)
{
    auto* self = static_cast<MachOUserLoader*> (userData);

    // Null / low pointer dereference: a real bug in the guest, let it fail
    if (address < 0x10000)
        return false;

    uint64_t pageBase = address & ~4095ULL;
    void* zeroPage = mmap (nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (zeroPage == MAP_FAILED)
        return false;

    if (uc_mem_map_ptr (engine, pageBase, 4096, kGuestDataPerms, zeroPage) != UC_ERR_OK)
    {
        munmap (zeroPage, 4096);
        return false;
    }

    if (self->firstAutoMapAddr == 0)
        self->firstAutoMapAddr = address;

    self->mappedSegments.push_back ({ static_cast<uint8_t*> (zeroPage), pageBase, 4096 });
    return true;
}

void MachOUserLoader::dispatchTrampoline (uint32_t index)
{
    if (index >= trampolineIndexToName.size() || index >= trampolineHandlers.size())
        return;

    const std::string& sym = trampolineIndexToName[index];
    lastImportCalled = sym;

    static const int xRegs[8] = { UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                  UC_ARM64_REG_X4, UC_ARM64_REG_X5, UC_ARM64_REG_X6, UC_ARM64_REG_X7 };

    CallRegs r;
    for (int i = 0; i < 8; ++i)
        uc_reg_read (uc, xRegs[i], &r.x[i]);
    uc_reg_read (uc, UC_ARM64_REG_D0, &r.d[0]);
    uc_reg_read (uc, UC_ARM64_REG_D1, &r.d[1]);

    const auto& handler = trampolineHandlers[index];
    if (handler)
        handler (r);
    else
        noteUnresolved (sym); // returns 0

    uc_reg_write (uc, UC_ARM64_REG_X0, &r.retX0);
    if (r.writeD0)
        uc_reg_write (uc, UC_ARM64_REG_D0, &r.retD0);
    if (r.writeD1)
        uc_reg_write (uc, UC_ARM64_REG_D1, &r.retD1);
}
