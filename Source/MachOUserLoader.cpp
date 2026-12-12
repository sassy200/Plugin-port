#include "MachOUserLoader.h"
#include <mach-o/loader.h>
#include <mach-o/fat.h>
#include <mach-o/nlist.h>
#include <libkern/OSByteOrder.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <cmath>
#include <cstring>

namespace
{
constexpr uint64_t alignUp (uint64_t val, uint64_t align)
{
    return (val + align - 1) & ~(align - 1);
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

struct LocalChainedImport
{
    uint32_t lib_ordinal : 8;
    uint32_t weak_import : 1;
    uint32_t name_offset : 23;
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
} // namespace

MachOUserLoader::MachOUserLoader() = default;

MachOUserLoader::~MachOUserLoader()
{
    unload();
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
    initFunctions.clear();
    arenaOffset = 0;
    loaded = false;
}

bool MachOUserLoader::loadBinary (const juce::File& binaryFile, juce::String& outError)
{
    unload();

    if (! binaryFile.existsAsFile())
    {
        outError = "Mach-O binary does not exist.";
        return false;
    }

    juce::MemoryBlock fileData;
    if (! binaryFile.loadFileAsData (fileData) || fileData.getSize() < sizeof (mach_header_64))
    {
        outError = "Failed to read Mach-O file.";
        return false;
    }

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
        {
            outError = "No Apple Silicon (arm64) slice found in VST3 binary.";
            return false;
        }
    }

    // Initialize Unicorn in non-JIT TCI mode for ARM64
    uc_err err = uc_open (UC_ARCH_ARM64, UC_MODE_ARM, &uc);
    if (err != UC_ERR_OK)
    {
        outError = "Unicorn init failed: " + juce::String (uc_strerror (err));
        return false;
    }

    // Allocate identity-mapped Heap, Stack, Exchange, and Trampoline regions (strictly RW, never PROT_EXEC)
    auto allocAndMap = [this] (size_t sz, uint8_t*& outHostPtr) -> bool
    {
        void* p = mmap (nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED)
            return false;
        outHostPtr = static_cast<uint8_t*> (p);
        // FIX: Use UC_PROT_READ | UC_PROT_WRITE to avoid iOS W^X crashes
        uc_err e = uc_mem_map_ptr (uc, reinterpret_cast<uint64_t> (outHostPtr), sz, UC_PROT_READ | UC_PROT_WRITE, outHostPtr);
        return e == UC_ERR_OK;
    };

    if (! allocAndMap (arenaSize, arenaPtr)
        || ! allocAndMap (stackSize, stackPtr)
        || ! allocAndMap (exchangeSize, exchangePtr)
        || ! allocAndMap (trampolineRegionSize, trampolinePtr))
    {
        outError = "Failed to map Unicorn memory regions.";
        unload();
        return false;
    }

    // Fill trampoline region with ARM64 RET (0xd65f03c0) instructions
    auto* trampWords = reinterpret_cast<uint32_t*> (trampolinePtr);
    for (size_t i = 0; i < trampolineRegionSize / 4; ++i)
        trampWords[i] = 0xd65f03c0;

    // Set initial stack pointer
    uint64_t spTop = reinterpret_cast<uint64_t> (stackPtr) + stackSize - 64;
    uc_reg_write (uc, UC_ARM64_REG_SP, &spTop);

    // Enable FP/NEON in CPACR_EL1 so floating-point audio DSP instructions execute in Unicorn
    uint64_t cpacr = (3ULL << 20);
    uc_reg_write (uc, UC_ARM64_REG_CPACR_EL1, &cpacr);

    if (! parseAndMapMachO (base + sliceOffset, static_cast<size_t> (sliceSize), outError))
    {
        unload();
        return false;
    }

    // Register trampoline code hook and unmapped memory safety hook
    uint64_t trampStart = reinterpret_cast<uint64_t> (trampolinePtr);
    uint64_t trampEnd = trampStart + trampolineExitOffset - 1;
    uc_hook_add (uc, &codeHook, UC_HOOK_CODE, (void*) onCodeHook, this, trampStart, trampEnd);
    uc_hook_add (uc, &memHook, UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED, (void*) onUnmappedMemHook, this, 1, 0);

    loaded = true;

    // Run C++ static initializers (__mod_init_func)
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

    // Calculate total contiguous virtual image size and identity-map into host memory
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

    // FIX: Use UC_PROT_READ | UC_PROT_WRITE to avoid iOS W^X crashes
    uc_err err = uc_mem_map_ptr (uc, imageBase, totalImageSize, UC_PROT_READ | UC_PROT_WRITE, imageMem);
    if (err != UC_ERR_OK)
    {
        munmap (imageMem, totalImageSize);
        outError = "Unicorn failed to map Mach-O image.";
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

        // Collect C++ static initializers (__mod_init_func)
        const auto* sects = reinterpret_cast<const section_64*> (reinterpret_cast<const uint8_t*> (seg) + sizeof (segment_command_64));
        for (uint32_t s = 0; s < seg->nsects; ++s)
        {
            if ((sects[s].flags & SECTION_TYPE) == S_MOD_INIT_FUNC_POINTERS)
            {
                size_t count = static_cast<size_t> (sects[s].size / sizeof (uint64_t));
                const auto* ptrs = reinterpret_cast<const uint64_t*> (sects[s].addr + vmSlide);
                for (size_t k = 0; k < count; ++k)
                    initFunctions.push_back (ptrs[k]);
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

    // Apply Chained Fixups (Apple Silicon default) or Dyld Info rebases/binds
    if (chainedFixupsCmd != nullptr && chainedFixupsCmd->dataoff + chainedFixupsCmd->datasize <= sliceSize)
    {
        processChainedFixups (slicePtr + chainedFixupsCmd->dataoff, chainedFixupsCmd->datasize, segGuestBases);
    }
    else if (dyldInfoCmd != nullptr)
    {
        if (dyldInfoCmd->rebase_size > 0 && dyldInfoCmd->rebase_off + dyldInfoCmd->rebase_size <= sliceSize)
            processDyldInfoRebases (slicePtr + dyldInfoCmd->rebase_off, dyldInfoCmd->rebase_size, segGuestBases);
        if (dyldInfoCmd->bind_size > 0 && dyldInfoCmd->bind_off + dyldInfoCmd->bind_size <= sliceSize)
            processDyldInfoBinds (slicePtr + dyldInfoCmd->bind_off, dyldInfoCmd->bind_size, segGuestBases);
        if (dyldInfoCmd->lazy_bind_size > 0 && dyldInfoCmd->lazy_bind_off + dyldInfoCmd->lazy_bind_size <= sliceSize)
            processDyldInfoBinds (slicePtr + dyldInfoCmd->lazy_bind_off, dyldInfoCmd->lazy_bind_size, segGuestBases);
    }

    // Slide static initializer function pointers
    for (auto& fn : initFunctions)
    {
        if (fn != 0 && fn < imageBase)
            fn += vmSlide;
    }

    return true;
}

void MachOUserLoader::processChainedFixups (const uint8_t* fixupsData, size_t fixupsSize, const std::vector<uint64_t>& segGuestBases)
{
    if (fixupsSize < sizeof (LocalChainedFixupsHeader))
        return;

    const auto* hdr = reinterpret_cast<const LocalChainedFixupsHeader*> (fixupsData);
    const char* symPool = reinterpret_cast<const char*> (fixupsData + hdr->symbols_offset);
    const auto* imports = reinterpret_cast<const LocalChainedImport*> (fixupsData + hdr->imports_offset);
    const auto* startsInImg = reinterpret_cast<const LocalChainedStartsInImage*> (fixupsData + hdr->starts_offset);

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
                        uint32_t ordinal = static_cast<uint32_t> (raw & 0xFFFFFFULL);
                        if (ordinal < hdr->imports_count)
                        {
                            std::string symName (symPool + imports[ordinal].name_offset);
                            *slot = getOrCreateTrampoline (symName);
                        }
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
                    // ARM64E authenticated or generic pointer
                    bool isAuth = ((raw >> 63) & 1ULL) != 0;
                    isBind = ((raw >> 62) & 1ULL) != 0;
                    nextStride = ((raw >> 51) & 0x7FFULL) * 8ULL;

                    if (isBind)
                    {
                        uint32_t ordinal = static_cast<uint32_t> (raw & 0xFFFFULL);
                        if (ordinal < hdr->imports_count)
                        {
                            std::string symName (symPool + imports[ordinal].name_offset);
                            *slot = getOrCreateTrampoline (symName);
                        }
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
                    if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                        *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) += vmSlide;
                    segOffset += sizeof (uint64_t);
                }
                break;
            case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
            {
                uint64_t count = readULEB128 (p, end);
                for (uint64_t i = 0; i < count; ++i)
                {
                    if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                        *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) += vmSlide;
                    segOffset += sizeof (uint64_t);
                }
                break;
            }
            case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
                if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                    *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) += vmSlide;
                segOffset += sizeof (uint64_t) + readULEB128 (p, end);
                break;
            default: break;
        }
    }
}

void MachOUserLoader::processDyldInfoBinds (const uint8_t* start, size_t size, const std::vector<uint64_t>& segGuestBases)
{
    const uint8_t* p = start;
    const uint8_t* end = start + size;
    uint8_t segIdx = 0;
    uint64_t segOffset = 0;
    std::string symbolName;

    while (p < end)
    {
        uint8_t imm = *p & 0x0F;
        uint8_t opcode = *p & 0xF0;
        ++p;

        switch (opcode)
        {
            case BIND_OPCODE_DONE: return;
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
                if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                    *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) = getOrCreateTrampoline (symbolName);
                segOffset += sizeof (uint64_t);
                break;
            case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
                if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                    *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) = getOrCreateTrampoline (symbolName);
                segOffset += sizeof (uint64_t) + readULEB128 (p, end);
                break;
            case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
                if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                    *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) = getOrCreateTrampoline (symbolName);
                segOffset += sizeof (uint64_t) + imm * sizeof (uint64_t);
                break;
            case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            {
                uint64_t count = readULEB128 (p, end);
                uint64_t skip = readULEB128 (p, end);
                for (uint64_t i = 0; i < count; ++i)
                {
                    if (segIdx < segGuestBases.size() && segGuestBases[segIdx] != 0)
                        *reinterpret_cast<uint64_t*> (segGuestBases[segIdx] + segOffset) = getOrCreateTrampoline (symbolName);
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
    if ((idx + 1) * 8 >= trampolineExitOffset)
        return reinterpret_cast<uint64_t> (trampolinePtr);

    trampolineIndexToName.push_back (symbolName);
    uint64_t addr = reinterpret_cast<uint64_t> (trampolinePtr) + static_cast<uint64_t> (idx) * 8ULL;
    importTrampolines[symbolName] = addr;
    return addr;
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
    size_t alignedOff = static_cast<size_t> (alignUp (arenaOffset, alignment));
    if (alignedOff + size > arenaSize)
        return 0;
    uint64_t ptr = reinterpret_cast<uint64_t> (arenaPtr) + alignedOff;
    arenaOffset = alignedOff + size;
    std::memset (reinterpret_cast<void*> (ptr), 0, size);
    return ptr;
}

void MachOUserLoader::guestFree (uint64_t)
{
    // Arena-backed allocations freed on plugin unload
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

    uc_emu_start (uc, funcAddr, exitSentinel, 0, 0);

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
    // Reject obvious null/low pointer dereferences
    if (address < 0x10000)
        return false;

    uint64_t pageBase = address & ~4095ULL;
    // Map only if it sits within our known process stack/heap safely or allow read-zero fallback
    void* zeroPage = mmap (nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (zeroPage == MAP_FAILED)
        return false;
    // FIX: Use UC_PROT_READ | UC_PROT_WRITE to avoid iOS W^X crashes
    uc_mem_map_ptr (engine, pageBase, 4096, UC_PROT_READ | UC_PROT_WRITE, zeroPage);
    self->mappedSegments.push_back ({ static_cast<uint8_t*> (zeroPage), pageBase, 4096 });
    return true;
}

void MachOUserLoader::dispatchTrampoline (uint32_t index)
{
    if (index >= trampolineIndexToName.size())
        return;

    const std::string& sym = trampolineIndexToName[index];
    uint64_t x[8] = {};
    double d[4] = {};
    uc_reg_read (uc, UC_ARM64_REG_X0, &x[0]);
    uc_reg_read (uc, UC_ARM64_REG_X1, &x[1]);
    uc_reg_read (uc, UC_ARM64_REG_X2, &x[2]);
    uc_reg_read (uc, UC_ARM64_REG_X3, &x[3]);
    uc_reg_read (uc, UC_ARM64_REG_X4, &x[4]);
    uc_reg_read (uc, UC_ARM64_REG_X5, &x[5]);
    uc_reg_read (uc, UC_ARM64_REG_D0, &d[0]);
    uc_reg_read (uc, UC_ARM64_REG_D1, &d[1]);

    uint64_t retX0 = 0;
    double retD0 = 0.0;
    bool writeD0 = false;

    if (sym == "_malloc" || sym == "_Znwm" || sym == "_Znam")
        retX0 = guestAlloc (static_cast<size_t> (x[0]));
    else if (sym == "_calloc")
        retX0 = guestAlloc (static_cast<size_t> (x[0] * x[1]));
    else if (sym == "_realloc")
    {
        uint64_t newPtr = guestAlloc (static_cast<size_t> (x[1]));
        if (newPtr && x[0])
            std::memcpy (reinterpret_cast<void*> (newPtr), reinterpret_cast<const void*> (x[0]), static_cast<size_t> (x[1]));
        retX0 = newPtr;
    }
    else if (sym == "_free" || sym == "_ZdlPv" || sym == "_ZdaPv")
        guestFree (x[0]);
    else if (sym == "_memcpy" || sym == "_memmove")
        retX0 = reinterpret_cast<uint64_t> (std::memmove (reinterpret_cast<void*> (x[0]), reinterpret_cast<const void*> (x[1]), static_cast<size_t> (x[2])));
    else if (sym == "_memset")
        retX0 = reinterpret_cast<uint64_t> (std::memset (reinterpret_cast<void*> (x[0]), static_cast<int> (x[1]), static_cast<size_t> (x[2])));
    else if (sym == "_bzero")
        std::memset (reinterpret_cast<void*> (x[0]), 0, static_cast<size_t> (x[1]));
    else if (sym == "_strlen")
        retX0 = std::strlen (reinterpret_cast<const char*> (x[0]));
    else if (sym == "_strcmp")
        retX0 = static_cast<uint64_t> (static_cast<int64_t> (std::strcmp (reinterpret_cast<const char*> (x[0]), reinterpret_cast<const char*> (x[1]))));
    else if (sym == "_sin")   { retD0 = std::sin (d[0]); writeD0 = true; }
    else if (sym == "_cos")   { retD0 = std::cos (d[0]); writeD0 = true; }
    else if (sym == "_exp")   { retD0 = std::exp (d[0]); writeD0 = true; }
    else if (sym == "_log")   { retD0 = std::log (d[0]); writeD0 = true; }
    else if (sym == "_pow")   { retD0 = std::pow (d[0], d[1]); writeD0 = true; }
    else if (sym == "_sqrt")  { retD0 = std::sqrt (d[0]); writeD0 = true; }
    else if (sym == "_tanh")  { retD0 = std::tanh (d[0]); writeD0 = true; }
    else if (sym == "_sinf")  { float f; std::memcpy (&f, &d[0], 4); f = std::sinf (f); std::memcpy (&retD0, &f, 4); writeD0 = true; }
    else if (sym == "_cosf")  { float f; std::memcpy (&f, &d[0], 4); f = std::cosf (f); std::memcpy (&retD0, &f, 4); writeD0 = true; }
    else if (sym == "_expf")  { float f; std::memcpy (&f, &d[0], 4); f = std::expf (f); std::memcpy (&retD0, &f, 4); writeD0 = true; }
    else if (sym == "_logf")  { float f; std::memcpy (&f, &d[0], 4); f = std::logf (f); std::memcpy (&retD0, &f, 4); writeD0 = true; }
    else if (sym == "_powf")  { float f1, f2; std::memcpy (&f1, &d[0], 4); std::memcpy (&f2, &d[1], 4); f1 = std::powf (f1, f2); std::memcpy (&retD0, &f1, 4); writeD0 = true; }
    else if (sym == "___cxa_guard_acquire")
    {
        auto* guard = reinterpret_cast<uint64_t*> (x[0]);
        retX0 = (*guard == 0) ? 1 : 0;
    }
    else if (sym == "___cxa_guard_release")
    {
        auto* guard = reinterpret_cast<uint64_t*> (x[0]);
        *guard = 1;
    }
    else if (sym == "_pthread_mutex_lock" || sym == "_pthread_mutex_unlock" || sym == "_pthread_mutex_init" || sym == "_pthread_mutex_destroy")
    {
        retX0 = 0;
    }
    else
    {
        // Try native iOS system dlsym (skipping AppKit/Cocoa desktop symbols)
        std::string rawName = (! sym.empty() && sym[0] == '_') ? sym.substr (1) : sym;
        if (rawName.rfind ("NS", 0) != 0 && rawName.rfind ("OBJC_CLASS_$_NS", 0) != 0)
        {
            if (void* fn = dlsym (RTLD_DEFAULT, rawName.c_str()))
            {
                using Fn6 = uint64_t (*) (uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
                retX0 = reinterpret_cast<Fn6> (fn) (x[0], x[1], x[2], x[3], x[4], x[5]);
            }
        }
    }

    uc_reg_write (uc, UC_ARM64_REG_X0, &retX0);
    if (writeD0)
        uc_reg_write (uc, UC_ARM64_REG_D0, &retD0);
}
