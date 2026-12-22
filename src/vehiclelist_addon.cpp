#include "vehiclelist_addon.h"
#include "log.h"
#include "gamemodule.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <mutex>
#include <limits>

namespace vehiclelist_addon {
namespace {

static_assert(sizeof(void*) == 4, "MW2012 VehicleList patch must be built for x86.");

constexpr uintptr_t kVehicleListOffset = 0x754;
constexpr uintptr_t kDescriptorTableOffset = 0x000;
constexpr uintptr_t kMappingTableOffset = 0x100;
constexpr uintptr_t kMappingCountOffset = 0x2108;
constexpr uintptr_t kDescriptorCountOffset = 0x210C;
constexpr uint32_t kMaxDescriptors = 32;
constexpr uint32_t kMaxMappings = 1024;
constexpr uint32_t kEntrySize = 0x70;

// Addresses are RVAs relative to the main NFS13.exe image base (normally 0x400000).
constexpr uintptr_t kHeapRootGlobalRva = 0x00DA272C; // absolute IDA VA 0x011A272C
constexpr uintptr_t kHeapContextOffset = 0x000273A0;
constexpr uintptr_t kGameAllocatorRva = 0x008C7230;  // sub_CC7230, thread-safe heap wrapper

// First in-game proof only: clone one known working stock vehicle's metadata and model bundles.
constexpr uint32_t kDonorVehicleId = 435169;
constexpr uint32_t kAddonTestVehicleId = 2000000001; // positive signed ID; append only if > final vanilla ID

struct MappingPair {
    uint32_t descriptorIndex;
    uint32_t localIndex;
};
static_assert(sizeof(MappingPair) == 8, "VehicleList mapping pair must be 8 bytes.");

using GameAllocFn = void* (__thiscall *)(
    void* heapContext,
    uint32_t size,
    uint32_t alignment,
    uint32_t allocationFlags,
    uint32_t extraFlags);

std::mutex g_mutex;
uintptr_t g_installedList = 0;

bool IsReadableProtection(DWORD protection)
{
    switch (protection & 0xFF) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

bool ReadableRange(uintptr_t address, size_t size)
{
    if (!address || !size || address > std::numeric_limits<uintptr_t>::max() - size)
        return false;

    uintptr_t cursor = address;
    const uintptr_t end = address + size;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) ||
            !IsReadableProtection(mbi.Protect))
            return false;

        const uintptr_t regionBegin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t regionEnd = regionBegin + mbi.RegionSize;
        if (cursor < regionBegin || cursor >= regionEnd)
            return false;
        cursor = regionEnd < end ? regionEnd : end;
    }
    return true;
}

bool ReadU32(uintptr_t address, uint32_t& value)
{
    if (!ReadableRange(address, sizeof(value)))
        return false;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return true;
}

bool ReadPointer(uintptr_t address, uintptr_t& value)
{
    uint32_t raw = 0;
    if (!ReadU32(address, raw))
        return false;
    value = static_cast<uintptr_t>(raw);
    return value != 0;
}

bool IsValidReadArray(uintptr_t address, uint32_t count, uint32_t stride)
{
    if (!address || !count || count > 1024)
        return false;
    const uint64_t bytes = static_cast<uint64_t>(count) * stride;
    if (bytes > std::numeric_limits<size_t>::max())
        return false;
    return ReadableRange(address, static_cast<size_t>(bytes));
}

bool ProtectWritable(uintptr_t address, size_t size, DWORD& oldProtection)
{
    return VirtualProtect(reinterpret_cast<void*>(address), size,
                          PAGE_EXECUTE_READWRITE, &oldProtection) != FALSE;
}

void RestoreProtection(uintptr_t address, size_t size, DWORD oldProtection)
{
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(address), size, oldProtection, &ignored);
}

bool GetGameAllocator(uintptr_t imageBase, GameAllocFn& allocator, void*& heapContext)
{
    uintptr_t heapRoot = 0;
    uintptr_t heap = 0;
    if (!ReadPointer(imageBase + kHeapRootGlobalRva, heapRoot) ||
        !ReadPointer(heapRoot + kHeapContextOffset, heap)) {
        LOGF("[addon] cannot resolve game heap context (global=%p)",
             reinterpret_cast<void*>(imageBase + kHeapRootGlobalRva));
        return false;
    }

    const uintptr_t allocatorAddress = imageBase + kGameAllocatorRva;
    if (!ReadableRange(allocatorAddress, 0x20)) {
        LOGF("[addon] game allocator address is not readable: %p",
             reinterpret_cast<void*>(allocatorAddress));
        return false;
    }

    allocator = reinterpret_cast<GameAllocFn>(allocatorAddress);
    heapContext = reinterpret_cast<void*>(heap);
    return true;
}

bool ResolveVehicleListHeader(uintptr_t list, uintptr_t& header)
{
    uint32_t sourceObject32 = 0;
    uint32_t sourceOffset = 0;
    uintptr_t sourceObject = 0;
    uintptr_t resourceBase = 0;

    if (!ReadU32(list + kDescriptorTableOffset, sourceObject32) || !sourceObject32 ||
        !ReadU32(list + kDescriptorTableOffset + 4, sourceOffset))
        return false;

    sourceObject = static_cast<uintptr_t>(sourceObject32);
    if (!ReadPointer(sourceObject + 0x28, resourceBase) ||
        resourceBase > std::numeric_limits<uintptr_t>::max() - sourceOffset)
        return false;

    header = resourceBase + sourceOffset;
    return ReadableRange(header, 0x14);
}

bool ValidateExistingLayout(
    uintptr_t list,
    uintptr_t header,
    uint32_t& entryCount,
    uint32_t& mappingCount,
    uintptr_t& entryArray,
    uint32_t& donorIndex)
{
    uint32_t descriptorCount = 0;
    uint32_t manufacturerCount = 0;
    uintptr_t manufacturerArray = 0;

    if (!ReadU32(list + kDescriptorCountOffset, descriptorCount) || descriptorCount != 1) {
        LOGF("[addon] abort: expected exactly one VehicleList descriptor, got %u", descriptorCount);
        return false;
    }
    if (!ReadU32(list + kMappingCountOffset, mappingCount) ||
        !ReadU32(header + 0x04, entryCount) ||
        !ReadPointer(header + 0x0C, entryArray) ||
        !ReadU32(header + 0x08, manufacturerCount) ||
        !ReadPointer(header + 0x10, manufacturerArray)) {
        LOGF("[addon] abort: VehicleList resource header is incomplete/unreadable");
        return false;
    }
    if (!entryCount || entryCount > kMaxMappings - 1 || mappingCount != entryCount) {
        LOGF("[addon] abort: unexpected counts entries=%u mappings=%u (capacity=%u)",
             entryCount, mappingCount, kMaxMappings);
        return false;
    }
    if (!manufacturerCount || !manufacturerArray) {
        LOGF("[addon] abort: base ManufacturerList is missing (count=%u ptr=%p)",
             manufacturerCount, reinterpret_cast<void*>(manufacturerArray));
        return false;
    }
    if (!IsValidReadArray(entryArray, entryCount, kEntrySize)) {
        LOGF("[addon] abort: VehicleListEntry array is not fully readable: %p x %u",
             reinterpret_cast<void*>(entryArray), entryCount);
        return false;
    }

    uint32_t mapDesc = 0, mapLocal = 0;
    if (!ReadU32(list + kMappingTableOffset, mapDesc) ||
        !ReadU32(list + kMappingTableOffset + 4, mapLocal) || mapDesc != 0 || mapLocal != 0) {
        LOGF("[addon] abort: first mapping is not [descriptor=0, local=0] (%u,%u)", mapDesc, mapLocal);
        return false;
    }

    int32_t previousId = std::numeric_limits<int32_t>::min();
    donorIndex = UINT32_MAX;
    bool testIdFound = false;

    for (uint32_t i = 0; i < entryCount; ++i) {
        const uintptr_t entry = entryArray + static_cast<uintptr_t>(i) * kEntrySize;
        uint32_t id = 0, flags = 0, liveryId = 0;
        if (!ReadU32(entry + 0x00, id) ||
            !ReadU32(entry + 0x04, liveryId) ||
            !ReadU32(entry + 0x64, flags)) {
            LOGF("[addon] abort: unreadable VehicleListEntry at index %u", i);
            return false;
        }

        const int32_t signedId = static_cast<int32_t>(id);
        if (i && signedId < previousId) {
            LOGF("[addon] abort: vanilla list is not signed-sorted at index %u (prev=%d current=%d)",
                 i, previousId, signedId);
            return false;
        }
        previousId = signedId;

        if (id == kAddonTestVehicleId)
            testIdFound = true;

        if (id == kDonorVehicleId && (flags & 0x10) != 0) {
            if (donorIndex == UINT32_MAX || liveryId == 0)
                donorIndex = i;
        }

        // The new row is appended; this must remain after the final vanilla row
        // according to the game's signed comparison in sub_433D50.
        if (i == entryCount - 1 && signedId >= static_cast<int32_t>(kAddonTestVehicleId)) {
            LOGF("[addon] abort: test ID %u is not greater than final vanilla ID %d",
                 kAddonTestVehicleId, signedId);
            return false;
        }
    }

    if (testIdFound) {
        LOGF("[addon] abort: test vehicle ID %u already exists in the source VehicleList", kAddonTestVehicleId);
        return false;
    }
    if (donorIndex == UINT32_MAX) {
        LOGF("[addon] abort: playable donor vehicle %u (flags & 0x10) was not found", kDonorVehicleId);
        return false;
    }

    // All current vanilla rows must map one-to-one to descriptor zero.
    for (uint32_t i = 0; i < entryCount; ++i) {
        const uintptr_t pair = list + kMappingTableOffset + static_cast<uintptr_t>(i) * 8;
        uint32_t descriptorIndex = UINT32_MAX, localIndex = UINT32_MAX;
        if (!ReadU32(pair, descriptorIndex) || !ReadU32(pair + 4, localIndex) ||
            descriptorIndex != 0 || localIndex != i) {
            LOGF("[addon] abort: mapping[%u] is not [0,%u] (got [%u,%u])",
                 i, i, descriptorIndex, localIndex);
            return false;
        }
    }

    return true;
}


std::atomic<bool> g_metadataDumped{false};

bool ReadAsciiPreview(uintptr_t address, char* output, size_t capacity)
{
    if (!address || !output || capacity < 2)
        return false;

    size_t used = 0;
    for (; used + 1 < capacity; ++used) {
        char ch = 0;
        if (address > std::numeric_limits<uintptr_t>::max() - used ||
            !ReadableRange(address + used, 1)) {
            output[used] = '\0';
            return false;
        }
        std::memcpy(&ch, reinterpret_cast<const void*>(address + used), 1);
        if (!ch) {
            output[used] = '\0';
            return used != 0;
        }
        const unsigned char value = static_cast<unsigned char>(ch);
        if (value < 0x20 || value > 0x7E) {
            output[0] = '\0';
            return false;
        }
        output[used] = ch;
    }
    output[used] = '\0';
    return used != 0;
}

// Read-only probe. The resource header reports the manufacturer count and array
// pointer, but we have not yet proven the record stride/field layout. Dump candidate
// 0x14-byte records as raw DWORDs rather than guessing which DWORD is the ID/name.
void DumpManufacturerMetadata(uintptr_t list, uintptr_t header,
                              uintptr_t vehicleEntries, uint32_t donorIndex,
                              uint32_t vehicleCount)
{
    LOGF("[addon][manufacturer] probe started list=%p header=%p donorIndex=%u vehicleCount=%u",
         reinterpret_cast<void*>(list), reinterpret_cast<void*>(header), donorIndex, vehicleCount);

    uint32_t manufacturerCount = 0;
    uint32_t manufacturerArray32 = 0;
    uint32_t headerVehicleCount = 0;
    uint32_t listManufacturerPtr = 0;
    uint32_t listManufacturerCount = 0;

    ReadU32(header + 0x04, headerVehicleCount);
    ReadU32(header + 0x08, manufacturerCount);
    ReadU32(header + 0x10, manufacturerArray32);
    ReadU32(list + 0x2100, listManufacturerPtr);
    ReadU32(list + 0x2104, listManufacturerCount);

    LOGF("[addon][manufacturer] header=%p vehicleCount=%u suppliedVehicleCount=%u manufacturerCount=%u manufacturerArray=%p list+2100=%08X list+2104=%u",
         reinterpret_cast<void*>(header), headerVehicleCount, vehicleCount,
         manufacturerCount, reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerArray32)),
         listManufacturerPtr, listManufacturerCount);

    if (vehicleEntries && donorIndex < vehicleCount) {
        const uintptr_t donor = vehicleEntries + static_cast<uintptr_t>(donorIndex) * kEntrySize;
        uint32_t fields[7]{};
        const uint32_t offsets[7] = {0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18};
        for (unsigned i = 0; i < 7; ++i)
            ReadU32(donor + offsets[i], fields[i]);

        LOGF("[addon][manufacturer] donorEntry[%u] id=%08X livery=%08X nameField=%08X descriptionField=%08X shortNameField=%08X manufacturerId=%08X categoryField=%08X",
             donorIndex, fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6]);

        const char* labels[3] = {"name", "description", "shortName"};
        for (unsigned i = 0; i < 3; ++i) {
            char preview[80]{};
            if (ReadAsciiPreview(static_cast<uintptr_t>(fields[2 + i]), preview, sizeof(preview)))
                LOGF("[addon][manufacturer] donor.%s stringCandidate=%s", labels[i], preview);
        }
    }

    const uintptr_t manufacturers = static_cast<uintptr_t>(manufacturerArray32);
    if (!manufacturers || !manufacturerCount || manufacturerCount > 128) {
        LOGF("[addon][manufacturer] manufacturer dump skipped: invalid pointer/count");
        return;
    }

    // 0x14 is only a stride hypothesis from the preliminary reverse-engineering.
    // Log the raw fields and any safely readable ASCII candidates for every row.
    constexpr uintptr_t kCandidateManufacturerStride = 0x14;
    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
    const uintptr_t dumpBytes = static_cast<uintptr_t>(manufacturerCount) * kCandidateManufacturerStride;
    if (manufacturers > maxAddress - dumpBytes) {
        LOGF("[addon][manufacturer] manufacturer dump skipped: pointer range overflow");
        return;
    }
    for (uint32_t i = 0; i < manufacturerCount; ++i) {
        const uintptr_t record = manufacturers + static_cast<uintptr_t>(i) * kCandidateManufacturerStride;
        uint32_t fields[5]{};
        bool readable = true;
        for (unsigned j = 0; j < 5; ++j) {
            if (!ReadU32(record + j * 4, fields[j])) {
                readable = false;
                break;
            }
        }
        if (!readable) {
            LOGF("[addon][manufacturer] candidate[%u] at %p unreadable (stride=0x14)",
                 i, reinterpret_cast<void*>(record));
            continue;
        }

        LOGF("[addon][manufacturer] candidate[%u] at %p dwords={%08X,%08X,%08X,%08X,%08X}",
             i, reinterpret_cast<void*>(record),
             fields[0], fields[1], fields[2], fields[3], fields[4]);

        for (unsigned j = 0; j < 5; ++j) {
            char preview[80]{};
            if (ReadAsciiPreview(static_cast<uintptr_t>(fields[j]), preview, sizeof(preview)))
                LOGF("[addon][manufacturer] candidate[%u].dword[%u] asciiCandidate=%s",
                     i, j, preview);
        }
    }
}

} // namespace

bool Ensure(void* vehicleManager)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!vehicleManager) {
        LOGF("[addon] abort: null vehicle manager");
        return false;
    }

    const uintptr_t manager = reinterpret_cast<uintptr_t>(vehicleManager);
    const uintptr_t list = manager + kVehicleListOffset;
    if (g_installedList == list)
        return true;

    uintptr_t header = 0;
    if (!ReadableRange(list, kDescriptorCountOffset + sizeof(uint32_t)) ||
        !ResolveVehicleListHeader(list, header)) {
        LOGF("[addon] VehicleList not ready yet (manager=%p list=%p)",
             vehicleManager, reinterpret_cast<void*>(list));
        return false;
    }

    uint32_t entryCount = 0, mappingCount = 0, donorIndex = UINT32_MAX;
    uintptr_t oldEntries = 0;
    if (!ValidateExistingLayout(list, header, entryCount, mappingCount, oldEntries, donorIndex))
        return false;

    if (!g_metadataDumped.exchange(true, std::memory_order_acq_rel))
        DumpManufacturerMetadata(list, header, oldEntries, donorIndex, entryCount);

    const uint32_t newCount = entryCount + 1;
    const uint64_t allocationBytes64 = static_cast<uint64_t>(newCount) * kEntrySize;
    if (allocationBytes64 > UINT32_MAX) {
        LOGF("[addon] abort: VehicleList allocation size overflow");
        return false;
    }

    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) {
        LOGF("[addon] abort: GetModuleHandleW(NULL) failed");
        return false;
    }

    GameAllocFn allocator = nullptr;
    void* heapContext = nullptr;
    if (!GetGameAllocator(reinterpret_cast<uintptr_t>(exe), allocator, heapContext))
        return false;

    // The game's own allocator wrapper (sub_CC7230) takes size, alignment, flags, extraFlags.
    // Vanilla call sites use alignment=0x10 and both trailing arguments zero.
    void* newEntries = allocator(heapContext, static_cast<uint32_t>(allocationBytes64), 0x10, 0, 0);
    if (!newEntries || !ReadableRange(reinterpret_cast<uintptr_t>(newEntries),
                                      static_cast<size_t>(allocationBytes64))) {
        LOGF("[addon] abort: game allocator failed for %u bytes", static_cast<uint32_t>(allocationBytes64));
        return false;
    }

    const size_t originalBytes = static_cast<size_t>(entryCount) * kEntrySize;
    std::memcpy(newEntries, reinterpret_cast<const void*>(oldEntries), originalBytes);

    uint8_t* clonedEntry = reinterpret_cast<uint8_t*>(newEntries) + originalBytes;
    const uintptr_t donor = oldEntries + static_cast<uintptr_t>(donorIndex) * kEntrySize;
    std::memcpy(clonedEntry, reinterpret_cast<const void*>(donor), kEntrySize);
    std::memcpy(clonedEntry + 0x00, &kAddonTestVehicleId, sizeof(kAddonTestVehicleId));
    const uint32_t defaultLiveryId = 0;
    std::memcpy(clonedEntry + 0x04, &defaultLiveryId, sizeof(defaultLiveryId));

    // Prepare the one new mapping pair [descriptor 0, local entry index oldCount].
    const MappingPair addedPair{0, entryCount};
    const uintptr_t mapTarget = list + kMappingTableOffset + static_cast<uintptr_t>(entryCount) * sizeof(MappingPair);

    // Temporarily make the two published regions writable. Nothing in the source list
    // is changed until both protection calls succeed.
    DWORD oldHeaderProtection = 0;
    DWORD oldListProtection = 0;
    const uintptr_t headerFields = header + 0x04;
    constexpr size_t kHeaderFieldsSize = 0x0C; // covers +0x04, +0x08 (preserved), +0x0C
    constexpr size_t kListWriteSize = (kMappingCountOffset + sizeof(uint32_t)) - kMappingTableOffset;

    if (!ProtectWritable(headerFields, kHeaderFieldsSize, oldHeaderProtection)) {
        LOGF("[addon] abort: cannot make VehicleList resource header writable (error=%lu)", GetLastError());
        return false;
    }
    if (!ProtectWritable(list + kMappingTableOffset, kListWriteSize, oldListProtection)) {
        const DWORD error = GetLastError();
        RestoreProtection(headerFields, kHeaderFieldsSize, oldHeaderProtection);
        LOGF("[addon] abort: cannot make VehicleList mapping writable (error=%lu)", error);
        return false;
    }

    // Publish in a safe order. Until mapCount changes, existing readers see the same
    // first `entryCount` rows and the same first `entryCount` mapping pairs. The new
    // pair is already prepared but invisible to map iterators.
    std::memcpy(reinterpret_cast<void*>(mapTarget), &addedPair, sizeof(addedPair));
    const uintptr_t newEntriesAddress = reinterpret_cast<uintptr_t>(newEntries);
    const uint32_t newEntries32 = static_cast<uint32_t>(newEntriesAddress);
    std::memcpy(reinterpret_cast<void*>(header + 0x0C), &newEntries32, sizeof(newEntries32));
    std::memcpy(reinterpret_cast<void*>(header + 0x04), &newCount, sizeof(newCount));
    MemoryBarrier();
    std::memcpy(reinterpret_cast<void*>(list + kMappingCountOffset), &newCount, sizeof(newCount));
    MemoryBarrier();

    RestoreProtection(list + kMappingTableOffset, kListWriteSize, oldListProtection);
    RestoreProtection(headerFields, kHeaderFieldsSize, oldHeaderProtection);

    g_installedList = list;
    LOGF("[addon] ADDON test row installed: id=%u donor=%u donorIndex=%u oldCount=%u newCount=%u mapPair=[0,%u] entries=%p header=%p",
         kAddonTestVehicleId, kDonorVehicleId, donorIndex, entryCount, newCount,
         entryCount, newEntries, reinterpret_cast<void*>(header));
    return true;
}



namespace {
constexpr uintptr_t kVehicleListLoaderRva = 0x001776A0; // IDA VA 0x005776A0 - image base 0x00400000
const char kVehicleListLoaderSignature[] =
    "81 EC 08 01 00 00 53 56 8B F1 8B 86 EC 06 00 00 57 83 F8 05";

using VehicleListLoaderFn = char(__fastcall*)(void* self, void* edx);
VehicleListLoaderFn g_vehicleListLoader = nullptr;
std::atomic<bool> g_injectionInProgress{false};
std::atomic<bool> g_injectionComplete{false};
std::atomic<uint32_t> g_injectionAttempts{0};

char __fastcall HookedVehicleListLoader(void* self, void* edx)
{
    if (!g_vehicleListLoader)
        return 0;

    const char result = g_vehicleListLoader(self, edx);
    if (result && !g_injectionComplete.load(std::memory_order_acquire)) {
        bool expected = false;
        if (g_injectionInProgress.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            const uint32_t attempt = g_injectionAttempts.fetch_add(1, std::memory_order_relaxed) + 1;
            if (attempt == 1)
                LOGF("[addon] VehicleList resource state reached ready; installing test ADDON row");

            const bool installed = Ensure(self);
            if (installed) {
                g_injectionComplete.store(true, std::memory_order_release);
            } else if (attempt >= 8) {
                LOGF("[addon] test ADDON row was not installed after %u attempts; automatic retries stopped",
                     attempt);
                g_injectionComplete.store(true, std::memory_order_release);
            }
            g_injectionInProgress.store(false, std::memory_order_release);
        }
    }
    return result;
}

DWORD WINAPI InstallVehicleListHook(LPVOID)
{
    lm_module_t module{};
    lm_address_t target = 0;
    bool signatureMatched = false;

    // NFS13.exe code can be unpacked/decrypted after the ASI is loaded. Mirror the
    // existing stand-in hook's bounded wait rather than disabling ADDON immediately.
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        if (FindGameModule(&module)) {
            target = static_cast<lm_address_t>(module.base + kVehicleListLoaderRva);
            if (LM_SigScan(kVehicleListLoaderSignature, target, 64) == target) {
                signatureMatched = true;
                break;
            }
        }
        Sleep(500);
    }

    if (!signatureMatched) {
        LOGF("[addon] VehicleList loader signature was not found after 60 seconds; hook disabled");
        return 0;
    }

    lm_address_t trampoline = 0;
    if (!LM_HookCode(target, reinterpret_cast<lm_address_t>(&HookedVehicleListLoader), &trampoline)) {
        LOGF("[addon] could not hook VehicleList loader at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        return 0;
    }

    g_vehicleListLoader = reinterpret_cast<VehicleListLoaderFn>(trampoline);
    LOGF("[addon] VehicleList loader hook installed target=%p trampoline=%p",
         reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
    return 0;
}
} // namespace

void Init()
{
    if (HANDLE thread = CreateThread(nullptr, 0, InstallVehicleListHook, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[addon] failed to create VehicleList hook installer thread (error=%lu)", GetLastError());
}

} // namespace vehiclelist_addon
