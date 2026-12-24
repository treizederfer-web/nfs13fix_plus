#include "vehiclelist_addon.h"
#include "log.h"
#include "gamemodule.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <atomic>
#include <mutex>
#include <unordered_set>
#include <limits>
#include <intrin.h>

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
constexpr uint32_t kMaxManufacturers = 1024;
constexpr uint32_t kEntrySize = 0x70;
constexpr uint32_t kManufacturerSize = 0x14;

// Reserved test identities. The language patcher adds the three matching strings
// to UI\\LANGUAGE\\0001..0014.BNDL before the game starts.
constexpr uint32_t kAddonTestManufacturerId = 0x7F000001;
constexpr uint32_t kAddonManufacturerNameStringId = 2366055;
constexpr uint32_t kAddonVehicleNameStringId = 2366056;
constexpr uint32_t kAddonVehicleDescriptionStringId = 2366057;

// Addresses are RVAs relative to the main NFS13.exe image base (normally 0x400000).
constexpr uintptr_t kHeapRootGlobalRva = 0x00DA272C; // absolute IDA VA 0x011A272C
constexpr uintptr_t kHeapContextOffset = 0x000273A0;
constexpr uintptr_t kGameAllocatorRva = 0x008C7230;  // sub_CC7230, thread-safe heap wrapper

// First in-game proof only: clone one known working stock vehicle's metadata and model bundles.
constexpr uint32_t kDonorVehicleId = 435169;
constexpr uint32_t kAddonTestVehicleId = 2000000001; // positive signed ID; append only if > final vanilla ID

// TEMPORARY, one-shot EasyDrive probe: initialize the target state from a known
// 0x45D55-bearing resource instead of the current 0x5F62F resource.
constexpr uint32_t kManufacturerProbeOriginalKey = 0x0005F62F;
constexpr uint32_t kManufacturerProbeCandidateKey = 0x0010FEAF; // resource-table index 31
// Keep the game on its native EasyDrive resource until candidate selection is proven safe.
constexpr bool kEnableManufacturerProbeRedirect = false;
// Read-only scan of the native resource table; does not alter resource selection.
constexpr bool kEnableManufacturerResourceCandidateScan = true;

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
std::atomic<bool> g_enableDiagnostics{false};
std::unordered_set<uintptr_t> g_installedLists;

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

bool ReadU8(uintptr_t address, uint8_t& value)
{
    if (!ReadableRange(address, sizeof(value)))
        return false;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return true;
}

bool ReadU16(uintptr_t address, uint16_t& value)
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

void LogManufacturerResourceComponentCandidates(uintptr_t object,
                                                 uint32_t selectedKey,
                                                 uint32_t hit)
{
    uint32_t resourceBase32 = 0;
    uint32_t resourceOffset = 0;
    uint32_t resourceChunk32 = 0;
    uint32_t entryArray32 = 0;
    uint16_t entryCount = 0;

    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
    if (!ReadU32(object + 0x11C, resourceBase32) || !resourceBase32 ||
        !ReadU32(object + 0x120, resourceOffset) ||
        static_cast<uintptr_t>(resourceBase32) > maxAddress - 0x28 ||
        !ReadU32(static_cast<uintptr_t>(resourceBase32) + 0x28, resourceChunk32) ||
        !resourceChunk32) {
        LOGF("[addon][manufacturer-resource-table] hit=%u selected=%08X readable=0 reason=header",
             hit, selectedKey);
        return;
    }

    const uintptr_t resourceChunk = static_cast<uintptr_t>(resourceChunk32);
    if (resourceOffset > maxAddress - 0x18 ||
        resourceChunk > maxAddress - static_cast<uintptr_t>(resourceOffset) - 0x18 ||
        !ReadU16(resourceChunk + resourceOffset + 0x14, entryCount) ||
        !ReadU32(resourceChunk + resourceOffset + 0x10, entryArray32) ||
        !entryArray32) {
        LOGF("[addon][manufacturer-resource-table] hit=%u selected=%08X readable=0 reason=entries",
             hit, selectedKey);
        return;
    }

    // This reproduces sub_2EF6D0 exactly:
    // entryObject = *(DWORD *)(chunk + resourceOffset)
    // componentRoot = *(DWORD *)(entryObject + 0x28)
    //               + *(DWORD *)(chunk + resourceOffset + 4)
    // This is the list passed to sub_6C44C0 when state+0xE8 is initialized.
    const uint32_t scanCount = entryCount;
    uint32_t readableCount = 0;
    uint32_t unreadableCount = 0;
    uint32_t markerCount = 0;
    uint32_t componentReadFailedCount = 0;
    bool selectedFound = false;

    // Keep a compact read-only snapshot of the table so auxiliary keys from
    // 0x45D55-bearing descriptors can be resolved against every key, including
    // entries that do not themselves carry 0x45D55.
    struct ResourceCandidate {
        uint32_t key;
        uint32_t entry;
        uint32_t entryKey18;
        uint32_t type1C;
        uint32_t aux08C;
        uint8_t descriptorReadable;
        uint8_t has45D55;
    };
    constexpr uint32_t kMaxResourceCandidates = 1024;
    ResourceCandidate candidates[kMaxResourceCandidates]{};
    const uint32_t storedCandidateCount =
        scanCount < kMaxResourceCandidates ? scanCount : kMaxResourceCandidates;

    LOGF("[addon][manufacturer-resource-table] hit=%u selected=%08X entryCount=%u scanCount=%u resource=%08X tableOffset=%08X chunk=%08X entries=%08X keyArray=%08X",
         hit, selectedKey, static_cast<unsigned>(entryCount), scanCount,
         resourceBase32, resourceOffset, resourceChunk32, entryArray32,
         static_cast<uint32_t>(object + 0x134));

    for (uint32_t i = 0; i < scanCount; ++i) {
        uint32_t candidateKey = 0;
        uint32_t entry32 = 0;
        if (!ReadU32(object + 0x134 + i * sizeof(uint32_t), candidateKey) ||
            !ReadU32(static_cast<uintptr_t>(entryArray32) + i * sizeof(uint32_t), entry32) ||
            !entry32) {
            ++unreadableCount;
            continue;
        }

        ++readableCount;
        const uintptr_t entry = static_cast<uintptr_t>(entry32);
        uintptr_t entryObject = 0;
        uint32_t componentBase32 = 0;
        uint32_t componentOffset = 0;
        uint32_t entryKey18 = 0;
        uint32_t descriptorType1C = 0;
        uint32_t descriptorAux08C = 0;
        const bool descriptorReadable =
            ReadableRange(entry, 0x90) &&
            ReadU32(entry + 0x1C, descriptorType1C) &&
            ReadU32(entry + 0x8C, descriptorAux08C);

        const bool fieldsReadable =
            ReadU32(entry + 0x18, entryKey18) &&
            ReadPointer(entry, entryObject) &&
            entryObject <= maxAddress - 0x28 &&
            ReadU32(entryObject + 0x28, componentBase32) &&
            ReadU32(entry + 0x04, componentOffset) &&
            static_cast<uintptr_t>(componentBase32) <= maxAddress - componentOffset;

        uintptr_t node = 0;
        if (fieldsReadable)
            node = static_cast<uintptr_t>(componentBase32) + componentOffset;

        const uintptr_t root = node;
        uint32_t nodeCount = 0;
        uint32_t nodeTypes[8]{};
        bool hasExpectedComponent = false;
        bool nodeReadFailed = !fieldsReadable;
        bool chainTruncated = false;

        for (; node && fieldsReadable && nodeCount < 32; ++nodeCount) {
            uint32_t next = 0;
            uint32_t nodeType = 0;
            if (!ReadU32(node + 0x04, next) || !ReadU32(node + 0x14, nodeType)) {
                nodeReadFailed = true;
                break;
            }
            if (nodeCount < 8)
                nodeTypes[nodeCount] = nodeType;
            if (nodeType == 0x00045D55)
                hasExpectedComponent = true;
            node = static_cast<uintptr_t>(next);
        }
        if (node && !nodeReadFailed)
            chainTruncated = true;

        if (nodeReadFailed)
            ++componentReadFailedCount;
        if (hasExpectedComponent)
            ++markerCount;

        if (i < storedCandidateCount) {
            ResourceCandidate& candidate = candidates[i];
            candidate.key = candidateKey;
            candidate.entry = entry32;
            candidate.entryKey18 = entryKey18;
            candidate.type1C = descriptorType1C;
            candidate.aux08C = descriptorAux08C;
            candidate.descriptorReadable = descriptorReadable ? 1u : 0u;
            candidate.has45D55 = hasExpectedComponent ? 1u : 0u;
        }

        const bool isSelected = candidateKey == selectedKey;
        if (isSelected)
            selectedFound = true;

        // Always print the selected resource entry, even when it lacks 0x45D55.
        if (isSelected || hasExpectedComponent) {
            LOGF("[addon][manufacturer-state-component] hit=%u index=%u selected=%u mapKey=%08X entryKey18=%08X entry=%08X typeRead=%u type1C=%08X auxRead=%u aux08C=%08X entryObject=%08X componentBase=%08X componentOffset=%08X root=%08X nodes=%u has45D55=%u truncated=%u readFailed=%u types=%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X",
                 hit, i, isSelected ? 1u : 0u, candidateKey, entryKey18, entry32,
                 descriptorReadable ? 1u : 0u, descriptorType1C,
                 descriptorReadable ? 1u : 0u, descriptorAux08C,
                 static_cast<uint32_t>(entryObject), componentBase32, componentOffset,
                 static_cast<uint32_t>(root), nodeCount, hasExpectedComponent ? 1u : 0u,
                 chainTruncated ? 1u : 0u, nodeReadFailed ? 1u : 0u,
                 nodeTypes[0], nodeTypes[1], nodeTypes[2], nodeTypes[3],
                 nodeTypes[4], nodeTypes[5], nodeTypes[6], nodeTypes[7]);
        }
    }

    // Resolve auxiliary keys from every descriptor, not just descriptors that
    // already contain 0x45D55. sub_30BAA0 reads aux08C from its current source
    // descriptor, then sub_2E64F0 searches the target by entry+0x18 and requires
    // the TARGET descriptor to contain 0x45D55.
    uint32_t selectedType1C = 0;
    for (uint32_t i = 0; i < storedCandidateCount; ++i) {
        if (candidates[i].key == selectedKey) {
            selectedType1C = candidates[i].type1C;
            break;
        }
    }

    uint32_t auxSourceCount = 0;
    uint32_t entry18MatchCount = 0;
    uint32_t entry18MarkerTargetCount = 0;
    uint32_t mapKeyMatchCount = 0;
    uint32_t mapKeyMarkerTargetCount = 0;
    for (uint32_t i = 0; i < storedCandidateCount; ++i) {
        const ResourceCandidate& source = candidates[i];
        if (!source.descriptorReadable || !source.aux08C)
            continue;
        ++auxSourceCount;

        uint32_t targetEntry18Index = 0xFFFFFFFFu;
        uint32_t targetMapKeyIndex = 0xFFFFFFFFu;
        const ResourceCandidate* targetEntry18 = nullptr;
        const ResourceCandidate* targetMapKey = nullptr;
        for (uint32_t j = 0; j < storedCandidateCount; ++j) {
            if (!targetEntry18 && candidates[j].entryKey18 == source.aux08C) {
                targetEntry18Index = j;
                targetEntry18 = &candidates[j];
            }
            if (!targetMapKey && candidates[j].key == source.aux08C) {
                targetMapKeyIndex = j;
                targetMapKey = &candidates[j];
            }
            if (targetEntry18 && targetMapKey)
                break;
        }

        if (targetEntry18)
            ++entry18MatchCount;
        if (targetEntry18 && targetEntry18->has45D55)
            ++entry18MarkerTargetCount;
        if (targetMapKey)
            ++mapKeyMatchCount;
        if (targetMapKey && targetMapKey->has45D55)
            ++mapKeyMarkerTargetCount;

        // Emit all sources in the selected descriptor class, plus any source
        // whose auxiliary key resolves to a table entry. This keeps the log
        // focused while still exposing viable 0x45D55 targets.
        const bool sameAsSelectedClass =
            selectedType1C && source.type1C == selectedType1C;
        if (sameAsSelectedClass || targetEntry18 || targetMapKey ||
            source.key == selectedKey) {
            LOGF("[addon][manufacturer-aux-target] hit=%u sourceIndex=%u selectedSource=%u sourceKey=%08X sourceType1C=%08X sourceHas45D55=%u aux08C=%08X entry18Found=%u entry18Index=%08X entry18Type1C=%08X entry18Has45D55=%u mapKeyFound=%u mapKeyIndex=%08X mapKeyType1C=%08X mapKeyHas45D55=%u",
                 hit, i, source.key == selectedKey ? 1u : 0u,
                 source.key, source.type1C, source.has45D55, source.aux08C,
                 targetEntry18 ? 1u : 0u, targetEntry18Index,
                 targetEntry18 ? targetEntry18->type1C : 0u,
                 targetEntry18 ? targetEntry18->has45D55 : 0u,
                 targetMapKey ? 1u : 0u, targetMapKeyIndex,
                 targetMapKey ? targetMapKey->type1C : 0u,
                 targetMapKey ? targetMapKey->has45D55 : 0u);
        }
    }

    LOGF("[addon][manufacturer-aux-summary] hit=%u selected=%08X selectedType1C=%08X sourcesWithAux=%u entry18Matches=%u entry18MarkerTargets=%u mapKeyMatches=%u mapKeyMarkerTargets=%u",
         hit, selectedKey, selectedType1C, auxSourceCount, entry18MatchCount,
         entry18MarkerTargetCount, mapKeyMatchCount, mapKeyMarkerTargetCount);

    LOGF("[addon][manufacturer-resource-table] hit=%u scanned=%u readable=%u unreadable=%u stateComponent45D55=%u componentReadFailed=%u selectedFound=%u truncated=%u",
         hit, scanCount, readableCount, unreadableCount, markerCount,
         componentReadFailedCount, selectedFound ? 1u : 0u,
         entryCount > scanCount ? 1u : 0u);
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
    uint32_t& donorIndex,
    uint32_t& manufacturerCount,
    uintptr_t& manufacturerArray)
{
    uint32_t descriptorCount = 0;
    uint32_t mirroredManufacturerArray = 0;
    uint32_t mirroredManufacturerCount = 0;

    if (!ReadU32(list + kDescriptorCountOffset, descriptorCount) || descriptorCount != 1) {
        LOGF("[addon] abort: expected exactly one VehicleList descriptor, got %u", descriptorCount);
        return false;
    }
    if (!ReadU32(list + kMappingCountOffset, mappingCount) ||
        !ReadU32(header + 0x04, entryCount) ||
        !ReadPointer(header + 0x0C, entryArray) ||
        !ReadU32(header + 0x08, manufacturerCount) ||
        !ReadPointer(header + 0x10, manufacturerArray) ||
        !ReadU32(list + 0x2100, mirroredManufacturerArray) ||
        !ReadU32(list + 0x2104, mirroredManufacturerCount)) {
        LOGF("[addon] abort: VehicleList resource header is incomplete/unreadable");
        return false;
    }
    if (!entryCount || entryCount > kMaxMappings - 1 || mappingCount != entryCount) {
        LOGF("[addon] abort: unexpected counts entries=%u mappings=%u (capacity=%u)",
             entryCount, mappingCount, kMaxMappings);
        return false;
    }
    if (!manufacturerCount || manufacturerCount >= kMaxManufacturers ||
        !manufacturerArray ||
        mirroredManufacturerArray != static_cast<uint32_t>(manufacturerArray) ||
        mirroredManufacturerCount != manufacturerCount ||
        !IsValidReadArray(manufacturerArray, manufacturerCount, kManufacturerSize)) {
        LOGF("[addon] abort: ManufacturerList is invalid or header/runtime mirrors disagree (header count=%u ptr=%p list count=%u ptr=%08X)",
             manufacturerCount, reinterpret_cast<void*>(manufacturerArray),
             mirroredManufacturerCount, mirroredManufacturerArray);
        return false;
    }

    for (uint32_t i = 0; i < manufacturerCount; ++i) {
        uint32_t id = 0;
        if (!ReadU32(manufacturerArray + static_cast<uintptr_t>(i) * kManufacturerSize, id)) {
            LOGF("[addon] abort: unreadable ManufacturerList record at index %u", i);
            return false;
        }
        if (id == kAddonTestManufacturerId) {
            LOGF("[addon] abort: test ManufacturerId %08X already exists", kAddonTestManufacturerId);
            return false;
        }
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



std::atomic<bool> g_vehicleStatsDumped{false};

// Dump the typed PC retail 1017 VehicleListEntry performance fields.
// The format layout is cross-checked against the live runtime record dump;
// this probe remains read-only and does not change any original vehicle.
void DumpVehicleListStats(uintptr_t entries, uint32_t donorIndex, uint32_t count)
{
    if (g_vehicleStatsDumped.exchange(true, std::memory_order_acq_rel))
        return;
    if (!entries || donorIndex >= count)
        return;

    const uintptr_t entry = entries + static_cast<uintptr_t>(donorIndex) * kEntrySize;
    LOGF("[addon][stats] donor id-index=%u entry=%p", donorIndex,
         reinterpret_cast<void*>(entry));

    const auto logFloatField = [&](uintptr_t offset, const char* name) {
        uint32_t raw = 0;
        if (!ReadU32(entry + offset, raw)) {
            LOGF("[addon][stats] field=%s offset=+%02X unreadable", name,
                 static_cast<unsigned>(offset));
            return;
        }
        float value = 0.0f;
        std::memcpy(&value, &raw, sizeof(value));
        LOGF("[addon][stats] field=%s offset=+%02X raw=%08X value=%g",
             name, static_cast<unsigned>(offset), raw, static_cast<double>(value));
    };
    const auto logU32Field = [&](uintptr_t offset, const char* name) {
        uint32_t value = 0;
        if (!ReadU32(entry + offset, value)) {
            LOGF("[addon][stats] field=%s offset=+%02X unreadable", name,
                 static_cast<unsigned>(offset));
            return;
        }
        LOGF("[addon][stats] field=%s offset=+%02X u32=%u (0x%08X)",
             name, static_cast<unsigned>(offset), value, value);
    };
    const auto logU16Field = [&](uintptr_t offset, const char* name) {
        uint16_t value = 0;
        if (!ReadableRange(entry + offset, sizeof(value))) {
            LOGF("[addon][stats] field=%s offset=+%02X unreadable", name,
                 static_cast<unsigned>(offset));
            return;
        }
        std::memcpy(&value, reinterpret_cast<const void*>(entry + offset), sizeof(value));
        LOGF("[addon][stats] field=%s offset=+%02X u16=%u (0x%04X)",
             name, static_cast<unsigned>(offset), value, value);
    };

    // PC retail VehicleList version 1017:
    // +38/+3C speed values in mph; +40 0-60 mph seconds; +44 integer hp.
    // +48..+5C are six float ratings. +68/+6E remain unknown 16-bit fields.
    logFloatField(0x38, "top_speed_mph");
    logFloatField(0x3C, "top_speed_2_mph");
    logFloatField(0x40, "zero_to_60_mph_seconds");
    logU32Field(0x44, "power_hp");
    logFloatField(0x48, "rating_acceleration");
    logFloatField(0x4C, "rating_top_speed");
    logFloatField(0x50, "rating_handling");
    logFloatField(0x54, "rating_strength");
    logFloatField(0x58, "rating_5_unidentified");
    logFloatField(0x5C, "rating_6_unidentified");
    logU32Field(0x60, "unknown_60");
    logU32Field(0x64, "flags");
    logU16Field(0x68, "unknown_68");
    logU16Field(0x6A, "redline_rpm");
    logU16Field(0x6C, "year");
    logU16Field(0x6E, "unknown_6e");

    uint8_t bytes[0x70]{};
    if (ReadableRange(entry, sizeof(bytes))) {
        std::memcpy(bytes, reinterpret_cast<const void*>(entry), sizeof(bytes));
        char line[3 * 16 + 1]{};
        for (uintptr_t offset = 0; offset < sizeof(bytes); offset += 16) {
            size_t used = 0;
            for (uintptr_t i = offset; i < offset + 16; ++i) {
                const int n = std::snprintf(line + used, sizeof(line) - used,
                                            "%02X%s", bytes[i],
                                            (i + 1 < offset + 16) ? " " : "");
                if (n <= 0)
                    break;
                used += static_cast<size_t>(n);
            }
            LOGF("[addon][stats] entry+%02X %s",
                 static_cast<unsigned>(offset), line);
        }
    }

    // One concise row per vanilla vehicle: typed UI/catalog values plus all six
    // rating floats, so we can compare the ratings before assigning semantic names.
    for (uint32_t i = 0; i < count; ++i) {
        const uintptr_t row = entries + static_cast<uintptr_t>(i) * kEntrySize;
        uint32_t id = 0, manufacturer = 0, powerHp = 0;
        uint32_t flags = 0;
        uint16_t unknown68 = 0, redlineRpm = 0, year = 0, unknown6e = 0;
        float topSpeed = 0.0f, topSpeed2 = 0.0f, zeroTo60 = 0.0f;
        float ratingAcceleration = 0.0f, ratingTopSpeed = 0.0f;
        float ratingHandling = 0.0f, ratingStrength = 0.0f;
        float rating5 = 0.0f, rating6 = 0.0f;

        if (!ReadU32(row + 0x00, id) ||
            !ReadU32(row + 0x14, manufacturer) ||
            !ReadU32(row + 0x44, powerHp) ||
            !ReadU32(row + 0x64, flags) ||
            !ReadableRange(row + 0x38, 0x28) ||
            !ReadableRange(row + 0x68, 8)) {
            LOGF("[addon][stats][row] index=%u unreadable", i);
            continue;
        }

        std::memcpy(&topSpeed, reinterpret_cast<const void*>(row + 0x38), sizeof(float));
        std::memcpy(&topSpeed2, reinterpret_cast<const void*>(row + 0x3C), sizeof(float));
        std::memcpy(&zeroTo60, reinterpret_cast<const void*>(row + 0x40), sizeof(float));
        std::memcpy(&ratingAcceleration, reinterpret_cast<const void*>(row + 0x48), sizeof(float));
        std::memcpy(&ratingTopSpeed, reinterpret_cast<const void*>(row + 0x4C), sizeof(float));
        std::memcpy(&ratingHandling, reinterpret_cast<const void*>(row + 0x50), sizeof(float));
        std::memcpy(&ratingStrength, reinterpret_cast<const void*>(row + 0x54), sizeof(float));
        std::memcpy(&rating5, reinterpret_cast<const void*>(row + 0x58), sizeof(float));
        std::memcpy(&rating6, reinterpret_cast<const void*>(row + 0x5C), sizeof(float));
        std::memcpy(&unknown68, reinterpret_cast<const void*>(row + 0x68), sizeof(uint16_t));
        std::memcpy(&redlineRpm, reinterpret_cast<const void*>(row + 0x6A), sizeof(uint16_t));
        std::memcpy(&year, reinterpret_cast<const void*>(row + 0x6C), sizeof(uint16_t));
        std::memcpy(&unknown6e, reinterpret_cast<const void*>(row + 0x6E), sizeof(uint16_t));

        LOGF("[addon][stats][row] index=%u id=%u manufacturer=%08X top38_mph=%g top3C_mph=%g zero_to_60=%g power_hp=%u ratings={accel:%g,top:%g,handling:%g,strength:%g,r5:%g,r6:%g} flags=%08X u68=%u redline=%u year=%u u6e=%u",
             i, id, manufacturer,
             static_cast<double>(topSpeed), static_cast<double>(topSpeed2),
             static_cast<double>(zeroTo60), powerHp,
             static_cast<double>(ratingAcceleration), static_cast<double>(ratingTopSpeed),
             static_cast<double>(ratingHandling), static_cast<double>(ratingStrength),
             static_cast<double>(rating5), static_cast<double>(rating6),
             flags, unknown68, redlineRpm, year, unknown6e);
    }
}

std::atomic<bool> g_metadataDumped{false};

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

    uint32_t donorManufacturerId = 0;
    if (vehicleEntries && donorIndex < vehicleCount) {
        const uintptr_t donor = vehicleEntries + static_cast<uintptr_t>(donorIndex) * kEntrySize;
        uint32_t fields[7]{};
        const uint32_t offsets[7] = {0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x18};
        bool donorFieldsReadable = true;
        for (unsigned i = 0; i < 7; ++i) {
            if (!ReadU32(donor + offsets[i], fields[i]))
                donorFieldsReadable = false;
        }
        if (donorFieldsReadable) {
            donorManufacturerId = fields[5];
            LOGF("[addon][manufacturer] donorEntry[%u] id=%08X livery=%08X nameId=%08X descriptionId=%08X shortNameId=%08X manufacturerId=%08X categoryValue=%08X",
                 donorIndex, fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6]);
        } else {
            LOGF("[addon][manufacturer] donor entry fields unreadable");
        }
    }

    const uintptr_t manufacturers = static_cast<uintptr_t>(manufacturerArray32);
    if (!manufacturers || !manufacturerCount || manufacturerCount > 128) {
        LOGF("[addon][manufacturer] manufacturer dump skipped: invalid pointer/count");
        return;
    }

    // A 0x14 stride is strongly supported by the runtime dump: stepping by 0x14
    // yields 36 coherent five-DWORD records, and row 16's first DWORD equals
    // the donor's VehicleListEntry+0x14 ManufacturerId. Confirm the full layout
    // and remaining fields from code references before appending a custom record.
    constexpr uintptr_t kCandidateManufacturerStride = 0x14;
    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
    const uintptr_t dumpBytes = static_cast<uintptr_t>(manufacturerCount) * kCandidateManufacturerStride;
    if (manufacturers > maxAddress - dumpBytes) {
        LOGF("[addon][manufacturer] manufacturer dump skipped: pointer range overflow");
        return;
    }
    uint32_t manufacturerIdMatches = 0;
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

        const bool donorMatch = donorManufacturerId && fields[0] == donorManufacturerId;
        if (donorMatch)
            ++manufacturerIdMatches;
        LOGF("[addon][manufacturer] candidate[%u]%s at %p dwords={%08X,%08X,%08X,%08X,%08X}",
             i, donorMatch ? " [DONOR MANUFACTURER MATCH]" : "", reinterpret_cast<void*>(record),
             fields[0], fields[1], fields[2], fields[3], fields[4]);
    }
    LOGF("[addon][manufacturer] donor ManufacturerId=%08X matched %u/%u candidate record(s)",
         donorManufacturerId, manufacturerIdMatches, manufacturerCount);
}



void DumpRuntimeCodeWindow(uintptr_t imageBase, const char* label,
                           uintptr_t preferredVa, size_t byteCount)
{
    if (!byteCount || byteCount > 0x400)
        return;
    if (preferredVa < 0x00400000)
        return;

    const uintptr_t address = imageBase + (preferredVa - 0x00400000);
    if (!ReadableRange(address, byteCount)) {
        LOGF("[addon][manufacturer][codewin] %s unreadable address=%p size=%zu",
             label, reinterpret_cast<void*>(address), byteCount);
        return;
    }

    const auto* bytes = reinterpret_cast<const uint8_t*>(address);
    LOGF("[addon][manufacturer][codewin] %s VA=%08X runtime=%p size=%zu",
         label, static_cast<uint32_t>(preferredVa),
         reinterpret_cast<void*>(address), byteCount);

    for (size_t offset = 0; offset < byteCount; offset += 16) {
        char hex[16 * 3 + 1]{};
        size_t used = 0;
        const size_t limit = (offset + 16 < byteCount) ? offset + 16 : byteCount;
        for (size_t i = offset; i < limit; ++i) {
            const int n = std::snprintf(hex + used, sizeof(hex) - used,
                                        "%02X%s", bytes[i],
                                        (i + 1 < limit) ? " " : "");
            if (n <= 0)
                break;
            used += static_cast<size_t>(n);
        }
        LOGF("[addon][manufacturer][codewin] %s+%03X %s",
             label, static_cast<unsigned>(offset), hex);
    }
}

std::atomic<bool> g_codeReferenceScanDone{false};

// Scan the live executable .text section rather than IDB/file bytes. The game
// image's code is encoded on disk and becomes readable only after runtime load.
// This is read-only and runs once when VehicleList is ready.
void DumpRuntimeVehicleListFieldReferences(uintptr_t imageBase)
{
    if (g_codeReferenceScanDone.load(std::memory_order_acquire))
        return;

    if (!ReadableRange(imageBase, sizeof(IMAGE_DOS_HEADER))) {
        LOGF("[addon][manufacturer][code] skip: unreadable PE DOS header");
        return;
    }

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(imageBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        LOGF("[addon][manufacturer][code] skip: invalid PE DOS header");
        return;
    }

    const uintptr_t ntAddress = imageBase + static_cast<uintptr_t>(dos->e_lfanew);
    if (!ReadableRange(ntAddress, sizeof(IMAGE_NT_HEADERS32))) {
        LOGF("[addon][manufacturer][code] skip: unreadable PE NT headers");
        return;
    }

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(ntAddress);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        !nt->FileHeader.NumberOfSections ||
        nt->FileHeader.NumberOfSections > 96) {
        LOGF("[addon][manufacturer][code] skip: invalid PE32 section table");
        return;
    }

    const uintptr_t sectionAddress =
        ntAddress + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) +
        nt->FileHeader.SizeOfOptionalHeader;
    const size_t sectionBytes =
        static_cast<size_t>(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
    if (!ReadableRange(sectionAddress, sectionBytes)) {
        LOGF("[addon][manufacturer][code] skip: unreadable PE section table");
        return;
    }

    const auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(sectionAddress);
    uintptr_t textAddress = 0;
    size_t textSize = 0;
    char textName[9]{};

    for (uint16_t i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        char name[9]{};
        std::memcpy(name, sections[i].Name, 8);
        if (std::memcmp(name, ".text", 5) == 0) {
            uint32_t virtualSize = sections[i].Misc.VirtualSize;
            if (!virtualSize)
                virtualSize = sections[i].SizeOfRawData;
            if (sections[i].VirtualAddress >= nt->OptionalHeader.SizeOfImage)
                break;
            const uint32_t maxSize =
                nt->OptionalHeader.SizeOfImage - sections[i].VirtualAddress;
            textSize = static_cast<size_t>(
                virtualSize < maxSize ? virtualSize : maxSize);
            textAddress = imageBase + sections[i].VirtualAddress;
            std::memcpy(textName, name, 8);
            break;
        }
    }

    if (!textAddress || !textSize ||
        !ReadableRange(textAddress, textSize)) {
        LOGF("[addon][manufacturer][code] skip: live .text range unavailable base=%p size=%zu",
             reinterpret_cast<void*>(textAddress), textSize);
        return;
    }

    LOGF("[addon][manufacturer][code] scanning live %s base=%p size=%zu",
         textName, reinterpret_cast<void*>(textAddress), textSize);

    constexpr uint32_t kTargets[] = {0x2100, 0x2104, 0x2108, 0x210C};
    constexpr const char* kLabels[] = {
        "manufacturer_array", "manufacturer_count",
        "mapping_count", "descriptor_count"
    };
    uint32_t rawCounts[4]{};
    uint32_t candidateCounts[4]{};
    uint32_t loggedCounts[4]{};
    const auto* code = reinterpret_cast<const uint8_t*>(textAddress);

    for (size_t pos = 2; pos + sizeof(uint32_t) <= textSize; ++pos) {
        uint32_t value = 0;
        std::memcpy(&value, code + pos, sizeof(value));

        int targetIndex = -1;
        for (int i = 0; i < 4; ++i) {
            if (value == kTargets[i]) {
                targetIndex = i;
                break;
            }
        }
        if (targetIndex < 0)
            continue;

        ++rawCounts[targetIndex];

        // Verify that the DWORD immediately follows a plausible x86 ModRM
        // (or ModRM+SIB) encoding for a disp32 memory operand.
        bool candidate = false;
        size_t modrmPos = 0;
        const char* form = "";
        if ((code[pos - 1] >> 6) == 2 && (code[pos - 1] & 7) != 4) {
            candidate = true;
            modrmPos = pos - 1;
            form = "modrm";
        } else if ((code[pos - 2] >> 6) == 2 && (code[pos - 2] & 7) == 4) {
            candidate = true;
            modrmPos = pos - 2;
            form = "modrm+sib";
        }
        if (!candidate)
            continue;

        ++candidateCounts[targetIndex];
        if (loggedCounts[targetIndex] >= 24)
            continue;
        ++loggedCounts[targetIndex];

        const size_t contextStart = pos >= 8 ? pos - 8 : 0;
        const size_t contextEnd =
            (pos + 8 < textSize) ? pos + 8 : textSize;
        char context[64]{};
        size_t written = 0;
        for (size_t j = contextStart; j < contextEnd && written + 4 < sizeof(context); ++j) {
            const int n = std::snprintf(context + written, sizeof(context) - written,
                                        "%02X%s", code[j], (j + 1 < contextEnd) ? " " : "");
            if (n <= 0)
                break;
            written += static_cast<size_t>(n);
        }

        const uintptr_t dispAddress = textAddress + pos;
        const uintptr_t modrmAddress = textAddress + modrmPos;
        LOGF("[addon][manufacturer][code] %s candidate[%u] disp=%p modrm=%p form=%s bytes=%s",
             kLabels[targetIndex], loggedCounts[targetIndex] - 1,
             reinterpret_cast<void*>(dispAddress),
             reinterpret_cast<void*>(modrmAddress), form, context);
    }

    for (int i = 0; i < 4; ++i) {
        LOGF("[addon][manufacturer][code] %s raw=%u modrmCandidates=%u logged=%u",
             kLabels[i], rawCounts[i], candidateCounts[i], loggedCounts[i]);
    }
    g_codeReferenceScanDone.store(true, std::memory_order_release);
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
    if (g_installedLists.find(list) != g_installedLists.end())
        return true;

    uintptr_t header = 0;
    if (!ReadableRange(list, kDescriptorCountOffset + sizeof(uint32_t)) ||
        !ResolveVehicleListHeader(list, header)) {
        LOGF("[addon] VehicleList not ready yet (manager=%p list=%p)",
             vehicleManager, reinterpret_cast<void*>(list));
        return false;
    }

    uint32_t entryCount = 0, mappingCount = 0, donorIndex = UINT32_MAX;
    uint32_t manufacturerCount = 0;
    uintptr_t oldEntries = 0, oldManufacturers = 0;
    if (!ValidateExistingLayout(list, header, entryCount, mappingCount, oldEntries, donorIndex,
                                manufacturerCount, oldManufacturers))
        return false;

    if (g_enableDiagnostics.load(std::memory_order_relaxed)) {
        if (!g_metadataDumped.exchange(true, std::memory_order_acq_rel))
            DumpManufacturerMetadata(list, header, oldEntries, donorIndex, entryCount);
        DumpVehicleListStats(oldEntries, donorIndex, entryCount);

        const uintptr_t imageBase =
            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        DumpRuntimeVehicleListFieldReferences(imageBase);
        DumpRuntimeCodeWindow(imageBase, "manager_ctor_417A50", 0x00417A50, 0xC0);
        DumpRuntimeCodeWindow(imageBase, "manufacturer_lookup_42AB70", 0x0042AB70, 0x220);
        DumpRuntimeCodeWindow(imageBase, "vehiclelist_entry_field_registration_42ADE0",
                              0x0042ADE0, 0x400);
        DumpRuntimeCodeWindow(imageBase, "vehiclelist_init_42B920", 0x0042B920, 0xA0);
        DumpRuntimeCodeWindow(imageBase, "descriptor_add_42C3A0", 0x0042C3A0, 0xA0);
        DumpRuntimeCodeWindow(imageBase, "descriptor_data_42C450", 0x0042C450, 0x60);
        DumpRuntimeCodeWindow(imageBase, "vehiclelist_accessor_598270", 0x00598270, 0x60);
        DumpRuntimeCodeWindow(imageBase, "lookup_caller_720120", 0x00720120, 0x160);
        DumpRuntimeCodeWindow(imageBase, "lookup_caller_73B6F0", 0x0073B6F0, 0x160);
    }

    const uint32_t newCount = entryCount + 1;
    const uint32_t newManufacturerCount = manufacturerCount + 1;
    const uint64_t allocationBytes64 = static_cast<uint64_t>(newCount) * kEntrySize;
    const uint64_t manufacturerBytes64 =
        static_cast<uint64_t>(newManufacturerCount) * kManufacturerSize;
    if (allocationBytes64 > UINT32_MAX || manufacturerBytes64 > UINT32_MAX) {
        LOGF("[addon] abort: VehicleList/ManufacturerList allocation size overflow");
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
        LOGF("[addon] abort: game allocator failed for VehicleList (%u bytes)",
             static_cast<uint32_t>(allocationBytes64));
        return false;
    }

    void* newManufacturers = allocator(heapContext,
                                       static_cast<uint32_t>(manufacturerBytes64), 0x10, 0, 0);
    if (!newManufacturers ||
        !ReadableRange(reinterpret_cast<uintptr_t>(newManufacturers),
                       static_cast<size_t>(manufacturerBytes64))) {
        LOGF("[addon] abort: game allocator failed for ManufacturerList (%u bytes)",
             static_cast<uint32_t>(manufacturerBytes64));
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

    // Give the cloned car its own UI identity and manufacturer. These text IDs
    // are inserted by Patch-AddonLanguage.ps1 into all fourteen language bundles.
    std::memcpy(clonedEntry + 0x08, &kAddonVehicleNameStringId, sizeof(kAddonVehicleNameStringId));
    std::memcpy(clonedEntry + 0x0C, &kAddonVehicleDescriptionStringId,
                sizeof(kAddonVehicleDescriptionStringId));
    std::memcpy(clonedEntry + 0x10, &kAddonVehicleNameStringId, sizeof(kAddonVehicleNameStringId));
    std::memcpy(clonedEntry + 0x14, &kAddonTestManufacturerId, sizeof(kAddonTestManufacturerId));

    const size_t oldManufacturerBytes =
        static_cast<size_t>(manufacturerCount) * kManufacturerSize;
    std::memcpy(newManufacturers, reinterpret_cast<const void*>(oldManufacturers),
                oldManufacturerBytes);

    // Every stock maker has a valid region string ID. Reuse the donor's region
    // while leaving both logo references empty (the game has a stock row with
    // no logos). A zero region ID would be an untested/unresolved LocalisedText ID.
    uint32_t donorManufacturerId = 0;
    uint32_t donorRegionStringId = 0;
    bool donorManufacturerFound = false;
    if (!ReadU32(donor + 0x14, donorManufacturerId)) {
        LOGF("[addon] abort: cannot read donor ManufacturerId");
        return false;
    }
    for (uint32_t i = 0; i < manufacturerCount; ++i) {
        const uintptr_t maker = oldManufacturers + static_cast<uintptr_t>(i) * kManufacturerSize;
        uint32_t makerId = 0;
        if (!ReadU32(maker + 0x00, makerId)) {
            LOGF("[addon] abort: cannot read ManufacturerList ID at index %u", i);
            return false;
        }
        if (makerId == donorManufacturerId) {
            if (!ReadU32(maker + 0x08, donorRegionStringId) || !donorRegionStringId) {
                LOGF("[addon] abort: donor manufacturer %08X has no valid region string ID",
                     donorManufacturerId);
                return false;
            }
            donorManufacturerFound = true;
            break;
        }
    }
    if (!donorManufacturerFound) {
        LOGF("[addon] abort: donor ManufacturerId %08X is absent from ManufacturerList",
             donorManufacturerId);
        return false;
    }

    uint32_t* newManufacturerRecord = reinterpret_cast<uint32_t*>(
        reinterpret_cast<uint8_t*>(newManufacturers) + oldManufacturerBytes);
    const uint32_t manufacturerRecord[kManufacturerSize / sizeof(uint32_t)] = {
        kAddonTestManufacturerId, kAddonManufacturerNameStringId, donorRegionStringId, 0, 0
    };
    std::memcpy(newManufacturerRecord, manufacturerRecord, sizeof(manufacturerRecord));

    LOGF("[addon][manufacturer] ADDON test manufacturer prepared id=%08X nameStringId=%u regionStringId=%u donorMaker=%08X oldCount=%u newCount=%u array=%p",
         kAddonTestManufacturerId, kAddonManufacturerNameStringId, donorRegionStringId,
         donorManufacturerId, manufacturerCount, newManufacturerCount, newManufacturers);
    LOGF("[addon] ADDON test vehicle metadata prepared id=%u nameStringId=%u descriptionStringId=%u manufacturer=%08X",
         kAddonTestVehicleId, kAddonVehicleNameStringId,
         kAddonVehicleDescriptionStringId, kAddonTestManufacturerId);

    // Prepare the one new mapping pair [descriptor 0, local entry index oldCount].
    const MappingPair addedPair{0, entryCount};
    const uintptr_t mapTarget = list + kMappingTableOffset + static_cast<uintptr_t>(entryCount) * sizeof(MappingPair);

    // Temporarily make the two published regions writable. Nothing in the source list
    // is changed until both protection calls succeed.
    DWORD oldHeaderProtection = 0;
    DWORD oldListProtection = 0;
    const uintptr_t headerFields = header + 0x04;
    constexpr size_t kHeaderFieldsSize = 0x10; // +0x04..+0x13: both arrays and both counts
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
    const uintptr_t newManufacturersAddress = reinterpret_cast<uintptr_t>(newManufacturers);
    const uint32_t newEntries32 = static_cast<uint32_t>(newEntriesAddress);
    const uint32_t newManufacturers32 = static_cast<uint32_t>(newManufacturersAddress);

    // Publish the replacement arrays before exposing their larger counts.
    std::memcpy(reinterpret_cast<void*>(header + 0x0C), &newEntries32, sizeof(newEntries32));
    std::memcpy(reinterpret_cast<void*>(header + 0x10), &newManufacturers32, sizeof(newManufacturers32));
    std::memcpy(reinterpret_cast<void*>(list + 0x2100), &newManufacturers32, sizeof(newManufacturers32));
    MemoryBarrier();
    std::memcpy(reinterpret_cast<void*>(list + 0x2104),
                &newManufacturerCount, sizeof(newManufacturerCount));
    std::memcpy(reinterpret_cast<void*>(header + 0x04), &newCount, sizeof(newCount));
    std::memcpy(reinterpret_cast<void*>(header + 0x08),
                &newManufacturerCount, sizeof(newManufacturerCount));
    MemoryBarrier();
    std::memcpy(reinterpret_cast<void*>(list + kMappingCountOffset), &newCount, sizeof(newCount));
    MemoryBarrier();

    RestoreProtection(list + kMappingTableOffset, kListWriteSize, oldListProtection);
    RestoreProtection(headerFields, kHeaderFieldsSize, oldHeaderProtection);

    // Read back every published pointer, count, record and mapping before claiming
    // installation. This distinguishes a successful write from a menu-side cache.
    uint32_t verifyVehicleCount = 0, verifyManufacturerCount = 0;
    uint32_t verifyEntries = 0, verifyManufacturers = 0;
    uint32_t verifyListManufacturers = 0, verifyListManufacturerCount = 0;
    uint32_t verifyVehicleId = 0, verifyVehicleManufacturer = 0;
    uint32_t verifyManufacturerId = 0, verifyManufacturerName = 0;
    uint32_t verifyMapDescriptor = UINT32_MAX, verifyMapLocal = UINT32_MAX;
    const uintptr_t verifyVehicle = newEntriesAddress + originalBytes;
    const uintptr_t verifyManufacturer =
        newManufacturersAddress + oldManufacturerBytes;
    const bool readbackOk =
        ReadU32(header + 0x04, verifyVehicleCount) &&
        ReadU32(header + 0x08, verifyManufacturerCount) &&
        ReadU32(header + 0x0C, verifyEntries) &&
        ReadU32(header + 0x10, verifyManufacturers) &&
        ReadU32(list + 0x2100, verifyListManufacturers) &&
        ReadU32(list + 0x2104, verifyListManufacturerCount) &&
        ReadU32(verifyVehicle + 0x00, verifyVehicleId) &&
        ReadU32(verifyVehicle + 0x14, verifyVehicleManufacturer) &&
        ReadU32(verifyManufacturer + 0x00, verifyManufacturerId) &&
        ReadU32(verifyManufacturer + 0x04, verifyManufacturerName) &&
        ReadU32(mapTarget + 0x00, verifyMapDescriptor) &&
        ReadU32(mapTarget + 0x04, verifyMapLocal) &&
        verifyVehicleCount == newCount &&
        verifyManufacturerCount == newManufacturerCount &&
        verifyEntries == newEntries32 &&
        verifyManufacturers == newManufacturers32 &&
        verifyListManufacturers == newManufacturers32 &&
        verifyListManufacturerCount == newManufacturerCount &&
        verifyVehicleId == kAddonTestVehicleId &&
        verifyVehicleManufacturer == kAddonTestManufacturerId &&
        verifyManufacturerId == kAddonTestManufacturerId &&
        verifyManufacturerName == kAddonManufacturerNameStringId &&
        verifyMapDescriptor == 0 &&
        verifyMapLocal == entryCount;
    LOGF("[addon][verify] manager=%p list=%p vehicleCount=%u manufacturerCount=%u headerEntries=%08X headerMakers=%08X listMakers=%08X listMakerCount=%u carId=%u carMaker=%08X makerId=%08X makerNameString=%u map=[%u,%u] result=%s",
         vehicleManager, reinterpret_cast<void*>(list),
         verifyVehicleCount, verifyManufacturerCount,
         verifyEntries, verifyManufacturers, verifyListManufacturers,
         verifyListManufacturerCount, verifyVehicleId, verifyVehicleManufacturer,
         verifyManufacturerId, verifyManufacturerName,
         verifyMapDescriptor, verifyMapLocal, readbackOk ? "PASS" : "FAIL");
    if (!readbackOk)
        return false;

    g_installedLists.insert(list);
    LOGF("[addon][manufacturer] ADDON test manufacturer installed id=%08X oldCount=%u newCount=%u array=%p",
         kAddonTestManufacturerId, manufacturerCount, newManufacturerCount, newManufacturers);
    LOGF("[addon] ADDON test row installed: id=%u donor=%u donorIndex=%u oldCount=%u newCount=%u mapPair=[0,%u] manufacturer=%08X entries=%p header=%p",
         kAddonTestVehicleId, kDonorVehicleId, donorIndex, entryCount, newCount,
         entryCount, kAddonTestManufacturerId, newEntries, reinterpret_cast<void*>(header));
    return true;
}



namespace {
constexpr uintptr_t kVehicleListLoaderRva = 0x001776A0; // IDA VA 0x005776A0 - image base 0x00400000
const char kVehicleListLoaderSignature[] =
    "81 EC 08 01 00 00 53 56 8B F1 8B 86 EC 06 00 00 57 83 F8 05";

constexpr uintptr_t kManufacturerFindByIdRva = 0x0002ABB0; // IDA VA 0x0042ABB0
const char kManufacturerFindByIdSignature[] =
    "8B 51 04 56 33 C0 57 85 D2 7E 14 8B 39 8B 74 24 0C 8B CF 39 31 74 0F 40 83 C1 14 3B C2 7C F4";
constexpr uintptr_t kManufacturerFindIndexByIdRva = 0x0002ABF0; // IDA VA 0x0042ABF0
const char kManufacturerFindIndexByIdSignature[] =
    "8B 51 04 33 C0 56 85 D2 7E 12 8B 09 8B 74 24 08 39 31 74 0B 40 83 C1 14 3B C2 7C F4 83 C8 FF 5E C2 04 00";

constexpr uintptr_t kVehicleFindIndexByIdRva = 0x0002E110; // runtime VA 0x0042E110
const char kVehicleFindIndexByIdSignature[] =
    "51 8B 81 00 01 00 00 8B 14 C1 53 56 8B B1 04 01 00 00 57 8B B9 08 21 00 00 8D 1C C1 8B 42 28 8B 53 04 03 FE 6B FF 70 03 7C 10 0C";
constexpr uintptr_t kVehicleFindEntryByIdRva = 0x0002E1B0; // runtime VA 0x0042E1B0
const char kVehicleFindEntryByIdSignature[] =
    "51 8B 81 00 01 00 00 8D 14 C1 8B 81 04 01 00 00 53 8B 5A 04 56 8B 32 57 8B 7E 28 8B B1 08 21 00 00 03 F0 6B C0 70 6B F6 70 03 74 1F 0C C6 44 24";

// Runtime VehicleFilter allowlist used by the menu builders at 0x00689060.
// This is distinct from the main VehicleList table and stores sorted 8-byte ID records.
constexpr uintptr_t kVehicleFilterContainsVehicleIdRva = 0x00288F60;
const char kVehicleFilterContainsVehicleIdSignature[] =
    "51 8B 41 04 8B 49 0C 56 8D 34 C8 C6 44 24 04 00 8B 54 24 04 52 8D 4C 24 10 51 56 50 E8 BF 12 01 00 83 C4 10 3B C6 5E 74 11 8B 10 3B 54 24 08 75 09 B8 01 00 00 00 59 C2 04 00";

constexpr uintptr_t kVehicleFilterIsVehicleAvailableRva = 0x0028CC30;
const char kVehicleFilterIsVehicleAvailableSignature[] =
    "51 57 8B F9 80 7F 2C 00 74 16 8B 44 24 10 8B 4C 24 0C 50 51 8B CF E8 55 C3 FF FF 5F 59 C2 08 00 8B 47 04 8B 57 0C 53 56 8D 1C D0 C6 44 24 0C 00 8B 4C 24 0C 51 8D 54 24 18 52 53 50 E8 CF D5 00 00";

// Wrapper used by catalogue builders before VehicleFilter_IsVehicleAvailable.
// Capture its caller so addon-test checks can be attributed to their actual builder.
constexpr uintptr_t kVehicleAvailabilityWrapperRva = 0x0028F190; // sub_28E190
const char kVehicleAvailabilityWrapperSignature[] =
    "33 C0 50 8B 44 24 08 50 E8 ?? ?? ?? ?? C2 04 00";

// EasyDrive manufacturer-group pipeline (IDA function offsets + .text RVA 0x1000).
constexpr uintptr_t kManufacturerGroupBuildRva = 0x00306C90; // sub_305C90
const char kManufacturerGroupBuildSignature[] =
    "83 EC 2C 53 55 56 57 8B F9 8B 4F 28 81 C1 70 ED 02 00 E8 79 55 13 00 8B 4F 2C 8B D8 8B AB 04 21 00 00 8B B3 08 21 00 00";

constexpr uintptr_t kManufacturerGroupUpdateARva = 0x003080A0; // sub_3070A0
const char kManufacturerGroupUpdateASignature[] =
    "56 8B F1 80 7E 20 00 74 39 8B 46 28 8B 88 FC F3 02 00 8B 51 04 80 BA E8 00 00 00 00 74 20 A1 C4 58 0C 01 50 8D 4E 04 E8 14 37 FF FF 84 C0 74 0E";

constexpr uintptr_t kManufacturerGroupUpdateBRva = 0x003085E0; // sub_3075E0
const char kManufacturerGroupUpdateBSignature[] =
    "56 8B F1 80 7E 20 00 74 39 8B 46 28 8B 88 FC F3 02 00 8B 51 04 80 BA E8 00 00 00 00 74 20 A1 C4 58 0C 01 50 8D 4E 04 E8 D4 31 FF FF 84 C0 74 0E";

constexpr uintptr_t kManufacturerGroupGateContainsRva = 0x002FB7E0; // sub_2FA7E0
const char kManufacturerGroupGateContainsSignature[] =
    "51 0F B7 41 04 53 8B 5C 24 0C 56 8B 71 0C 57 C6 44 24 14 00 8B 4C 24 14 51 8D 54 24 10 52 8D 3C C6 57 56 89 5C 24 1C E8 F4 9B 01 00 83 C4 10 3B C7 74 17";

// Functions that set the dirty byte consumed by sub_3070A0/sub_3075E0.
constexpr uintptr_t kManufacturerGroupDirtyConditionalRva = 0x002E2390; // sub_2E1390
const char kManufacturerGroupDirtyConditionalSignature[] =
    "56 8B 74 24 08 8B 06 8B 50 2C 57 8B F9 8B CE FF D2 83 F8 03";

constexpr uintptr_t kManufacturerGroupDirtySetRva = 0x002E23F0; // sub_2E13F0
const char kManufacturerGroupDirtySetSignature[] =
    "C6 41 20 01 C3 CC CC CC CC CC CC CC CC CC CC CC 8B 41 28 8B 88 54 F4 02 00";

// The second refresh gate reads this->+0xE8; this method sets that byte to 1.
// Trace the EasyDrive context state scheduler (sub_30C580).
// The RVA includes the .text offset 0x1000, matching the other hooks below.
constexpr uintptr_t kEasyDriveContextRefreshRva = 0x0030D580; // sub_30C580
const char kEasyDriveContextRefreshSignature[] =
    "83 EC 08 56 8B F1 8B 4E 04 57 BF 02 00 00 00 39 B9 E0 00 00 00 74 07 E8 ?? ?? ?? ?? EB 15";

// Trace the resource-selection phase called by sub_30C580.
constexpr uintptr_t kManufacturerResourceBuildRva = 0x0030CAA0; // sub_30BAA0
const char kManufacturerResourceBuildSignature[] =
    "81 EC 20 01 00 00 53 56 8B F1 C6 86 79 2E 00 00 00 8B 0D ?? ?? ?? ?? 57 E8 ?? ?? ?? ?? 89 86 A4 2E 00 00 8B 46 04 80 B8 E8 00 00 00 00 74 36";

// Check whether the just-created EasyDrive resource slot is still registered
// in the 12-entry active-slot table before sub_30C580 chooses its next state.
constexpr uintptr_t kManufacturerResourceSlotActiveRva = 0x00374F70; // sub_373F70
const char kManufacturerResourceSlotActiveSignature[] =
    "8B 54 24 ?? 33 C0 83 C1 2C";

constexpr uintptr_t kManufacturerGroupStateEnableRva = 0x0033A240; // sub_339240
const char kManufacturerGroupStateEnableSignature[] =
    "C6 81 E8 00 00 00 01 C3";

// The state initializer resolves the +0xE8 capability flag by searching the
// resource's component list for the marker at 0x45D55.
constexpr uintptr_t kManufacturerStateInitializeRva = 0x002F06D0; // sub_2EF6D0
const char kManufacturerStateInitializeSignature[] =
    "8B 44 24 04 83 EC 08 53 56 57 8B F1 50 89 86 E4 00 00 00 8D 44 24 10 50 C7 86 DC 00 00 00 00 00 00 00 E8 ?? ?? ?? ?? 8B 58 04 8B 38 89 BE F4 00 00 00 89 9E F8 00 00 00";

// Context update invokes the state initializer when its initialization byte is clear.
constexpr uintptr_t kManufacturerContextUpdateRva = 0x00301CB0; // sub_300CB0
const char kManufacturerContextUpdateSignature[] =
    "83 EC 20 53 56 8B F1 33 DB 57 38 9E 7F 2E 00 00 75 0D 8B 44 24 30 8B 4E 04 50 E8 ?? ?? ?? ?? 8B 06 8B 88 54 F4 02 00 8B 91 0C 4B 00 00 8B 88 CC F3 02 00 52 83 C1 58 E8 ?? ?? ?? ??";

// Trace keys passed through sub_2E64F0, which selects an auxiliary resource
// entry for the current vehicle/menu context.
constexpr uintptr_t kManufacturerResourceSelectRva = 0x002E74F0; // sub_2E64F0
const char kManufacturerResourceSelectSignature[] =
    "8B 44 24 ? 56 8B F1 85 C0 89 86";

// Trace the shared vehicle-menu refresh routine. Its caller identifies which
// UI callback initiated the refresh (including the Change Car selection path).
constexpr uintptr_t kVehicleMenuRefreshRva = 0x0028FD50; // sub_28ED50
const char kVehicleMenuRefreshSignature[] =
    "55 8B EC 83 E4 F8 A1 ? ? ? ? 8B 88";

// Actual EasyDrive Change Car callback chain:
// sub_350FD0 checks its +0x49 gate before calling sub_291800.
constexpr uintptr_t kChangeCarActionRva = 0x00351FD0; // IDA offset 0x350FD0
const char kChangeCarActionSignature[] =
    "51 53 56 8B F1 8B 46 18 8B 48 28 8B 51 04 8B 82 68 F4 02 00";
constexpr uintptr_t kChangeCarSelectionRva = 0x00292800; // IDA offset 0x291800
const char kChangeCarSelectionSignature[] =
    "51 53 56 57 8B F1 8B 4E 04 8D 44 24 0C 50 E8 ?? ?? ?? ?? 8B C8 E8 ?? ?? ?? ?? 8B 5C 24 0C 85 DB";

// sub_3272B0 reads the selected vehicle ID from the active Scaleform state.
// Its caller in sub_291800 is the first step of the actual Change Car action.
constexpr uintptr_t kChangeCarCandidateValueRva = 0x003282B0;
const char kChangeCarCandidateValueSignature[] =
    "56 68 68 76 64 6F 8B F1 E8 ?? ?? ?? ?? 85 C0 75 0C 68 68 76 6E 6F 8B CE E8 ?? ?? ?? ?? 8B 4C 24 08 89 01 8B C1 5E C2 04 00";
constexpr uintptr_t kChangeCarCandidateCallerRva = 0x0029281A;

// Read-only crash probes: request creation and the per-slot context update.
// IDA EAs 0x17AC70 and 0x192AC0 map to PE RVAs after adding the .text RVA 0x1000.
constexpr uintptr_t kVehicleResourceRequestRva = 0x0017BC70; // sub_17AC70
const char kVehicleResourceRequestSignature[] =
    "81 EC 38 03 00 00 8B 94 24 44 03 00 00 53 55 56 57 8D 84 24 40 02 00 00 50 BE 08 00 00 00 BF 00 01 00 00 52 89 4C 24 2C";
constexpr uintptr_t kVehicleContextUpdateRva = 0x00193AC0; // sub_192AC0
const char kVehicleContextUpdateSignature[] =
    "55 8B EC 83 E4 F0 B8 14 12 00 00 E8 ?? ?? ?? ?? 53 56 57 8B 7D 08 8B DF 69 DB 40 1C 00 00 8B F1 89 5C 24 3C 8D 84 FE 28 04 00 00 8D 9C 33 50 30 00 00";

// Passive probe for sub_136DC0, the per-object vehicle-resource request scheduler.
// IDA EA 0x136DC0 + .text RVA 0x1000 = PE RVA 0x00137DC0.
constexpr uintptr_t kVehicleLoadSchedulerRva = 0x00137DC0;
const char kVehicleLoadSchedulerSignature[] =
    "53 55 56 33 DB 57 8B F1 83 CD FF EB 03 8D 49 00 8B 86 C4 00 00 00 2B C3 74 0F 48 74 58 48 0F 85 ?? ?? ?? ?? E9 ?? ?? ?? ?? 8D 7E 18 8B CF E8 ?? ?? ?? ??";

// Passive probe for sub_6DA450, the resource-manager finalization state machine.
// IDA EA 0x6DA450 + .text RVA 0x1000 = PE RVA 0x006DB450.
constexpr uintptr_t kVehicleResourceManagerFinalizeRva = 0x006DB450;
const char kVehicleResourceManagerFinalizeSignature[] =
    "56 8B F1 8B 46 ?? 83 C0 FE";

// Passive probes for the resource-cache lookup and its completion dispatch.
// IDA EAs 0x6DB200 and 0x6DB050 map to these PE RVAs after adding .text RVA 0x1000.
constexpr uintptr_t kVehicleResourceLookupRva = 0x006DC200; // sub_6DB200
const char kVehicleResourceLookupSignature[] =
    "81 EC 10 01 00 00 56 57 8B F1 8B 7E 48";
// Passive probe for the primary callback method reached through the resource
// dispatcher's callback vtable. IDA EA 0x6D6640 -> PE RVA 0x006D7640.
constexpr uintptr_t kVehicleResourceCallbackRva = 0x006D7640;
const char kVehicleResourceCallbackSignature[] =
    "8B 54 24 04 55 56 8B F1 8B 4C 24 18 8B 46 18 8B 04 88 8B 48 38";
 
// Secondary stream callback reached by sub_6DB050 through stream+0x0C.
// IDA EA 0x6DA450 maps to PE RVA 0x006DB450.
constexpr uintptr_t kVehicleSecondaryStreamCallbackRva = 0x006DB450;
const char kVehicleSecondaryStreamCallbackSignature[] =
    "56 8B F1 8B 46 60 83 C0 FE 83 F8 04 0F 87 ?? ?? ?? ??";

// Trace the request queue consumer sub_6DEB20, which copies the selected
 // 0xE8-byte request into the active resource object. IDA EA 0x6DEB20 ->
 // PE RVA 0x006DFB20.
constexpr uintptr_t kVehicleResourceRequestQueueDequeueRva = 0x006DFB20;
const char kVehicleResourceRequestQueueDequeueSignature[] =
    "51 53 8B D9 83 7B ?? ?? 75 ?? 32 C0 5B 59 C2 04 00 56 57 8D 44 24 ?? 50 E8 ?? ?? ?? ?? 8B 44 24 ?? 8B 7C 24 ?? 8B F0 69 F6 E8 00 00 00";

// Passive trace of the 0xE8-byte request queue producer sub_6DEAE0.
// The matching consumer sub_6DEB20 copies the same 0xE8-byte item.
 // Request path is at +0x08; request flags consumed as this+0x234 are at +0xDC.
 // IDA EA 0x6DEAE0 maps to PE RVA 0x006DFAE0.
constexpr uintptr_t kVehicleResourceRequestQueueEnqueueRva = 0x006DFAE0;
const char kVehicleResourceRequestQueueEnqueueSignature[] =
    "56 8B F1 8B 46 ?? 3B 06 75 ?? 32 C0 5E C2 08 00 8B 4C 24 ?? 57 51 8B CE E8 ?? ?? ?? ?? 8B F8 69 FF E8 00 00 00";

// Trace the request-preparation helper that derives this+0x355 from this+0x234.
// IDA EA 0x6DB200 maps to PE RVA 0x006DC200.
constexpr uintptr_t kVehicleResourcePrepareRva = 0x006DC200;
const char kVehicleResourcePrepareSignature[] =
    "81 EC 10 01 00 00 56 57 8B F1";

// Passive trace of sub_6DC1F0. IDA EA 0x6DC1F0 maps to PE RVA 0x006DD1F0.
constexpr uintptr_t kVehicleResourceStateMachineRva = 0x006DD1F0;
const char kVehicleResourceStateMachineSignature[] =
    "81 EC 14 02 00 00 53 55 56 8B E9 E8 ?? ?? ?? ?? 6A 01 8D 8D 24 01 00 00";

// Final completion path called by sub_6DC1F0 after state 12.
// IDA EA 0x6DB050 maps to PE RVA 0x006DC050.
constexpr uintptr_t kVehicleResourceCompletionRva = 0x006DC050;
const char kVehicleResourceCompletionSignature[] =
    "83 EC 24 53 55 56 8B F1 8A 96 54 03 00 00 33 DB 57";

// Passive component-reference resolver. IDA EA 0x6D19C0 maps to PE RVA 0x006D29C0.
constexpr uintptr_t kVehicleResourceRecordResolveRva = 0x006D29C0;
const char kVehicleResourceRecordResolveSignature[] =
    "53 8B 5C 24 14 56 8B 74 24 10 8B 06 57 8B F9 85 DB 74 6F";

// Passive trace of sub_6D8F20, called at the head of sub_6DC1F0.
// IDA EA 0x6D8F20 maps to PE RVA 0x006D9F20.
constexpr uintptr_t kVehicleResourceEventPumpRva = 0x006D9F20;
const char kVehicleResourceEventPumpSignature[] =
    "83 EC 20 55 56 57 8B E9 33 FF 39 7D";

// Passive trace of the 56-byte type-10 command submitted by sub_6DC1F0.
// IDA EA 0x6DFA70 maps to PE RVA 0x006E0A70.
constexpr uintptr_t kVehicleResourceCommandEnqueueRva = 0x006E0A70;
const char kVehicleResourceCommandEnqueueSignature[] =
    "8B 41 44 FF 81 F8 00 00 00 83 81 14 01 00 00 38 8B 49 48 8B 54 24 04 8B 8C 91 78 73 02 00 50 8B";

// Passive trace of the generic ring-A insertion helper sub_6D6CE0.
// IDA EA 0x6D6CE0 maps to PE RVA 0x006D7CE0.
constexpr uintptr_t kVehicleResourceRingAEnqueueRva = 0x006D7CE0;
const char kVehicleResourceRingAEnqueueSignature[] =
    "8B 44 24 08 53 55 8B 6C 24 0C 56 57 8B F9 50 55 8D 4F 04 E8 ?? ?? ?? ?? 8B D8 85 DB 74 16";

// Passive trace of the manager's per-frame dispatch of its eight resource queues.
// IDA EA 0x6D1F10 maps to PE RVA 0x006D2F10.
constexpr uintptr_t kVehicleResourceQueuePumpRva = 0x006D2F10;
const char kVehicleResourceQueuePumpSignature[] =
    "83 EC 24 53 55 56 8B F1 57";

// Passive trace of the queue-2 worker-event consumer sub_6DA7A0.
// IDA EA 0x6DA7A0 maps to PE RVA 0x006DB7A0 (runtime VA 0xADB7A0).
constexpr uintptr_t kVehicleResourceQueue2ConsumeRva = 0x006DB7A0;
const char kVehicleResourceQueue2ConsumeSignature[] =
    "81 EC 9C 00 00 00 55 56 8B F1 8B 46 10 99 F7 7E 08 8B 46 04 57";

// sub_61C640 computes the case-insensitive CRC32 used as a resource-name key.
// IDA EA 0x61C640 maps to PE RVA 0x0061D640. Trace only the missing queue-2 key.
// The short unique signature was generated from the current PC executable.
constexpr uintptr_t kVehicleResourceNameHashRva = 0x0061D640;
const char kVehicleResourceNameHashSignature[] =
    "56 8B 74 24 ? 8A 0E 33 C0";

// sub_6CFFD0 resolves an ADDON work-item's (key, resource type) against the
// per-slot resource map before the queue-2 consumer publishes its type-24 reply.
// IDA EA 0x6CFFD0 maps to PE RVA 0x006D0FD0.
constexpr uintptr_t kVehicleResourceQueue2KeyLookupRva = 0x006D0FD0;
const char kVehicleResourceQueue2KeyLookupSignature[] =
    "8B 44 24 ? 8B 54 24 ? 57 50 8B 44 24";

// Passive trace of the queue-3 consumer method sub_6DE170.
// IDA EA 0x6DE170 maps to PE RVA 0x006DF170 (runtime VA 0xADF170).
constexpr uintptr_t kVehicleResourceQueue3ConsumeRva = 0x006DF170;
const char kVehicleResourceQueue3ConsumeSignature[] =
    "83 EC 50 56 8B F1 8B 86 28 01 00 00 83 F8 08 0F 87";

// Read-only lookup used by sub_6DDB10 to map bundle component keys to
// resource descriptors. The trace is enabled only while the targeted
// ADDON's queue-3 consumer is executing.
constexpr uintptr_t kVehicleResourceDescriptorLookupRva = 0x006CFDE0; // IDA 0x6CEDE0 + .text RVA
const char kVehicleResourceDescriptorLookupSignature[] =
    "8B 51 ?? 56 33 C0 57 85 D2 7E ?? 8B 71 ?? 8B 7C 24 ?? 8B CE 39 39 74 ?? 40 83 C1 08";

// The bundle parser copies each successful descriptor lookup into record +0x38.
// IDA EA 0x6DDB10 -> PE RVA 0x006DEB10.
constexpr uintptr_t kVehicleResourceBundleParseRva = 0x006DEB10;
const char kVehicleResourceBundleParseSignature[] =
    "83 EC 54 53 55 56 8B F1";

// Trace the actual record insertion performed by sub_6D17F0.
// IDA EA 0x6D17F0 -> PE RVA 0x006D27F0.
constexpr uintptr_t kVehicleResourceRecordInsertRva = 0x006D27F0;
const char kVehicleResourceRecordInsertSignature[] =
    "80 7C 24 10 00 53 55 8B 6C 24 14 8B D9 8B 8B 40 01 00 00 56 57";

// Post-parse resource allocation/handle resolver called by sub_6D2460.
// IDA EA 0x6D1230 -> PE RVA 0x006D2230.
constexpr uintptr_t kVehicleResourceSlotResolveRva = 0x006D2230;
const char kVehicleResourceSlotResolveSignature[] =
    "83 EC 08 53 55 8B E9 33 DB";

// Trace the type-11 follow-up enqueued by sub_6DE170 through sub_6D6DF0.
// IDA EA 0x6D6DF0 maps to PE RVA 0x006D7DF0.
constexpr uintptr_t kVehicleResourceFollowupEnqueueRva = 0x006D7DF0;
const char kVehicleResourceFollowupEnqueueSignature[] =
    "8B 44 24 ? 53 55 8B 6C 24 ? 56 57 8B F9 50 55 8D 4F ?";

// Trace the component-list lookup performed by sub_2EF6D0.
constexpr uintptr_t kResourceComponentFindRva = 0x006C54C0; // sub_6C44C0
const char kResourceComponentFindSignature[] =
    "8B 44 24 04 39 41 14 74 13 8D A4 24 00 00 00 00 8B 49 04 85 C9 74 0A 39 41 14 75 F4 B0 01 C2 04 00 32 C0 C2 04 00";
constexpr uintptr_t kManufacturerStateComponentFindReturnRva = 0x002F071F;

// Return RVAs of the membership test calls inside the two update wrappers.
constexpr uintptr_t kManufacturerGroupUpdateAGateReturnRva = 0x003080CC;
constexpr uintptr_t kManufacturerGroupUpdateBGateReturnRva = 0x0030860C;


using VehicleListLoaderFn = char(__fastcall*)(void* self, void* edx);
VehicleListLoaderFn g_vehicleListLoader = nullptr;

using ManufacturerFindByIdFn = void* (__thiscall*)(void* self, uint32_t manufacturerId);
ManufacturerFindByIdFn g_manufacturerFindById = nullptr;
using ManufacturerFindIndexByIdFn = int32_t (__thiscall*)(void* self, uint32_t manufacturerId);
ManufacturerFindIndexByIdFn g_manufacturerFindIndexById = nullptr;
std::atomic<uint32_t> g_testManufacturerLookupHits{0};
std::atomic<uint32_t> g_testManufacturerIndexHits{0};
using VehicleFindIndexByIdFn = int32_t (__thiscall*)(void* self, uint32_t vehicleId);
VehicleFindIndexByIdFn g_vehicleFindIndexById = nullptr;
using VehicleFindEntryByIdFn = void* (__thiscall*)(void* self, uint32_t vehicleId);
VehicleFindEntryByIdFn g_vehicleFindEntryById = nullptr;
std::atomic<uint32_t> g_testVehicleIndexLookupHits{0};
std::atomic<uint32_t> g_testVehicleEntryLookupHits{0};

using VehicleFilterContainsFn = BOOL (__thiscall*)(void* self, uint32_t vehicleId);
VehicleFilterContainsFn g_vehicleFilterContains = nullptr;
std::atomic<uint32_t> g_testVehicleFilterHits{0};

using VehicleFilterIsAvailableFn = uint8_t (__thiscall*)(void* self, uint32_t vehicleId, uint32_t condition);
VehicleFilterIsAvailableFn g_vehicleFilterIsAvailable = nullptr;
std::atomic<uint32_t> g_testVehicleAvailableHits{0};
std::atomic<uint32_t> g_changeCarAvailableHits{0};

using VehicleAvailabilityWrapperFn = int (__stdcall*)(uint32_t vehicleId);
VehicleAvailabilityWrapperFn g_vehicleAvailabilityWrapper = nullptr;
std::atomic<uint32_t> g_vehicleAvailabilityWrapperHits{0};

using ManufacturerGroupBuildFn = int (__thiscall*)(void* self);
ManufacturerGroupBuildFn g_manufacturerGroupBuild = nullptr;
std::atomic<uint32_t> g_manufacturerGroupBuildHits{0};

using ManufacturerGroupUpdateFn = void (__thiscall*)(void* self);
ManufacturerGroupUpdateFn g_manufacturerGroupUpdateA = nullptr;
ManufacturerGroupUpdateFn g_manufacturerGroupUpdateB = nullptr;
std::atomic<uint32_t> g_manufacturerGroupUpdateAHits{0};
std::atomic<uint32_t> g_manufacturerGroupUpdateBHits{0};

using ManufacturerGroupGateContainsFn = bool (__thiscall*)(void* self, uint32_t key);
ManufacturerGroupGateContainsFn g_manufacturerGroupGateContains = nullptr;
std::atomic<uint32_t> g_manufacturerGroupGateHits{0};

using ManufacturerGroupDirtyConditionalFn = int (__thiscall*)(void* self, void* state);
ManufacturerGroupDirtyConditionalFn g_manufacturerGroupDirtyConditional = nullptr;
std::atomic<uint32_t> g_manufacturerGroupDirtyConditionalHits{0};

using ManufacturerGroupDirtySetFn = void (__thiscall*)(void* self);
ManufacturerGroupDirtySetFn g_manufacturerGroupDirtySet = nullptr;
std::atomic<uint32_t> g_manufacturerGroupDirtySetHits{0};

using ManufacturerGroupStateEnableFn = void (__thiscall*)(void* self);
ManufacturerGroupStateEnableFn g_manufacturerGroupStateEnable = nullptr;
std::atomic<uint32_t> g_manufacturerGroupStateEnableHits{0};

using EasyDriveContextRefreshFn = char (__thiscall*)(void* self);
EasyDriveContextRefreshFn g_easyDriveContextRefresh = nullptr;
std::atomic<uint32_t> g_easyDriveContextRefreshHits{0};

using ManufacturerResourceBuildFn = int (__thiscall*)(void* self);
ManufacturerResourceBuildFn g_manufacturerResourceBuild = nullptr;
std::atomic<uint32_t> g_manufacturerResourceBuildHits{0};

using ManufacturerResourceSlotActiveFn = char (__thiscall*)(void* self, int slotIndex);
ManufacturerResourceSlotActiveFn g_manufacturerResourceSlotActive = nullptr;
std::atomic<uint32_t> g_manufacturerResourceSlotActiveHits{0};

using ManufacturerStateInitializeFn = int (__thiscall*)(void* self, uint32_t key);
ManufacturerStateInitializeFn g_manufacturerStateInitialize = nullptr;
std::atomic<uint32_t> g_manufacturerStateInitializeHits{0};

using ManufacturerContextUpdateFn = int (__thiscall*)(void* self, uint32_t key);
ManufacturerContextUpdateFn g_manufacturerContextUpdate = nullptr;

// The context hook captures only the state object about to receive the original
// 0x5F62F key. The state-init hook redirects that exact object once.
std::atomic<uintptr_t> g_manufacturerProbeTargetState{0};
std::atomic<bool> g_manufacturerProbeDirtyRearmed{false};
// Regression isolation: keep the candidate-state probe, but do not mutate the
// EasyDrive dirty flag until the new loading regression has been ruled out.
constexpr bool kEnableManufacturerProbeDirtyRearm = false;

using ManufacturerResourceSelectFn = int (__thiscall*)(void* self, uint32_t key, uint32_t mode);
ManufacturerResourceSelectFn g_manufacturerResourceSelect = nullptr;
std::atomic<uint32_t> g_manufacturerResourceSelectHits{0};

using VehicleMenuRefreshFn = int (__cdecl*)(char enabled);
VehicleMenuRefreshFn g_vehicleMenuRefresh = nullptr;
std::atomic<uint32_t> g_vehicleMenuRefreshHits{0};

using ChangeCarActionFn = int (__thiscall*)(void* self);
ChangeCarActionFn g_changeCarAction = nullptr;
std::atomic<uint32_t> g_changeCarActionHits{0};

using ChangeCarSelectionFn = uint8_t (__thiscall*)(void* self);
ChangeCarSelectionFn g_changeCarSelection = nullptr;
std::atomic<uint32_t> g_changeCarSelectionHits{0};

using ChangeCarCandidateValueFn = uint32_t* (__stdcall*)(uint32_t* outValue);
ChangeCarCandidateValueFn g_changeCarCandidateValue = nullptr;
std::atomic<uint32_t> g_changeCarCandidateValueHits{0};

using ResourceComponentFindFn = char (__thiscall*)(void* self, const void* componentType);
ResourceComponentFindFn g_resourceComponentFind = nullptr;
std::atomic<uint32_t> g_manufacturerComponentFindHits{0};
std::atomic<uint32_t> g_manufacturerContextUpdateHits{0};

void* __fastcall HookedManufacturerFindById(void* self, void* edx, uint32_t manufacturerId)
{
    if (!g_manufacturerFindById)
        return nullptr;

    void* result = g_manufacturerFindById(self, manufacturerId);
    if (manufacturerId == kAddonTestManufacturerId) {
        const uint32_t hit = g_testManufacturerLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t array = 0, count = 0, returnedId = 0, returnedName = 0;
        ReadU32(reinterpret_cast<uintptr_t>(self) + 0x00, array);
        ReadU32(reinterpret_cast<uintptr_t>(self) + 0x04, count);
        if (result) {
            ReadU32(reinterpret_cast<uintptr_t>(result) + 0x00, returnedId);
            ReadU32(reinterpret_cast<uintptr_t>(result) + 0x04, returnedName);
        }
        LOGF("[addon][manufacturer-lookup] hit=%u self=%p array=%08X count=%u requested=%08X result=%p returnedId=%08X nameStringId=%u",
             hit, self, array, count, manufacturerId, result, returnedId, returnedName);
    }
    return result;
}

int32_t __fastcall HookedManufacturerFindIndexById(void* self, void* edx,
                                                   uint32_t manufacturerId)
{
    if (!g_manufacturerFindIndexById)
        return -1;

    const int32_t result = g_manufacturerFindIndexById(self, manufacturerId);
    if (manufacturerId == kAddonTestManufacturerId) {
        const uint32_t hit =
            g_testManufacturerIndexHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t count = 0;
        ReadU32(reinterpret_cast<uintptr_t>(self) + 0x04, count);
        LOGF("[addon][manufacturer-index] hit=%u self=%p count=%u requested=%08X result=%d",
             hit, self, count, manufacturerId, result);
    }
    return result;
}

bool ResolveVehicleEntryForLookup(uintptr_t list, int32_t index,
                                  uintptr_t& entry, uint32_t& descriptorIndex,
                                  uint32_t& localIndex)
{
    entry = 0;
    descriptorIndex = UINT32_MAX;
    localIndex = UINT32_MAX;
    if (!list || index < 0 || static_cast<uint32_t>(index) >= kMaxMappings)
        return false;

    const uintptr_t mapping = list + kMappingTableOffset +
        static_cast<uintptr_t>(index) * sizeof(MappingPair);
    if (!ReadU32(mapping, descriptorIndex) ||
        descriptorIndex >= kMaxDescriptors ||
        !ReadU32(mapping + 4, localIndex))
        return false;

    const uintptr_t descriptor = list +
        static_cast<uintptr_t>(descriptorIndex) * sizeof(MappingPair);
    uint32_t sourceObject32 = 0;
    uint32_t sourceOffset = 0;
    if (!ReadU32(descriptor, sourceObject32) || !sourceObject32 ||
        !ReadU32(descriptor + 4, sourceOffset))
        return false;

    uintptr_t resourceBase = 0;
    if (!ReadPointer(static_cast<uintptr_t>(sourceObject32) + 0x28, resourceBase))
        return false;
    const uintptr_t header = resourceBase + sourceOffset;
    uintptr_t entries = 0;
    if (!ReadPointer(header + 0x0C, entries))
        return false;

    const uint64_t entryOffset = static_cast<uint64_t>(localIndex) * kEntrySize;
    if (entryOffset > std::numeric_limits<uintptr_t>::max() - entries)
        return false;
    entry = entries + static_cast<uintptr_t>(entryOffset);
    return ReadableRange(entry, kEntrySize);
}

void* __fastcall HookedVehicleFindEntryById(void* self, void* edx, uint32_t vehicleId)
{
    if (!g_vehicleFindEntryById)
        return nullptr;

    void* result = g_vehicleFindEntryById(self, vehicleId);
    if (vehicleId == kAddonTestVehicleId) {
        const uint32_t hit =
            g_testVehicleEntryLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
        // This lookup can run every frame while a vehicle card is selected.
        // Keep enough samples to identify its caller, but never let diagnostics
        // flood the log or interfere with the game loop.
        if (hit <= 32) {
            uint32_t mappingCount = 0, returnedId = 0, liveryRef = 0;
            uint32_t nameStringId = 0, manufacturerId = 0;
            ReadU32(reinterpret_cast<uintptr_t>(self) + kMappingCountOffset, mappingCount);
            if (result) {
                const uintptr_t entry = reinterpret_cast<uintptr_t>(result);
                ReadU32(entry + 0x00, returnedId);
                ReadU32(entry + 0x04, liveryRef);
                ReadU32(entry + 0x08, nameStringId);
                ReadU32(entry + 0x14, manufacturerId);
            }
            const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
            LOGF("[addon][vehicle-lookup] hit=%u list=%p mappingCount=%u requested=%u result=%p returnedId=%u liveryRef=%08X nameStringId=%u manufacturer=%08X caller=%08X",
                 hit, self, mappingCount, vehicleId, result, returnedId,
                 liveryRef, nameStringId, manufacturerId, static_cast<uint32_t>(caller));
        }
    }
    return result;
}

int32_t __fastcall HookedVehicleFindIndexById(void* self, void* edx, uint32_t vehicleId)
{
    if (!g_vehicleFindIndexById)
        return -1;

    const int32_t result = g_vehicleFindIndexById(self, vehicleId);
    if (vehicleId == kAddonTestVehicleId) {
        const uint32_t hit =
            g_testVehicleIndexLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t mappingCount = 0, returnedId = 0, liveryRef = 0;
        uint32_t nameStringId = 0, manufacturerId = 0;
        uint32_t descriptorIndex = UINT32_MAX, localIndex = UINT32_MAX;
        uintptr_t entry = 0;
        ReadU32(reinterpret_cast<uintptr_t>(self) + kMappingCountOffset, mappingCount);
        if (result >= 0 &&
            ResolveVehicleEntryForLookup(reinterpret_cast<uintptr_t>(self), result,
                                         entry, descriptorIndex, localIndex)) {
            ReadU32(entry + 0x00, returnedId);
            ReadU32(entry + 0x04, liveryRef);
            ReadU32(entry + 0x08, nameStringId);
            ReadU32(entry + 0x14, manufacturerId);
        }
        LOGF("[addon][vehicle-index] hit=%u list=%p mappingCount=%u requested=%u result=%d descriptor=%u local=%u entry=%p returnedId=%u liveryRef=%08X nameStringId=%u manufacturer=%08X",
             hit, self, mappingCount, vehicleId, result, descriptorIndex,
             localIndex, reinterpret_cast<void*>(entry), returnedId, liveryRef,
             nameStringId, manufacturerId);
    }
    return result;
}

BOOL __fastcall HookedVehicleFilterContains(void* self, void* edx, uint32_t vehicleId)
{
    if (!g_vehicleFilterContains)
        return FALSE;

    const bool addonVehicle = vehicleId == kAddonTestVehicleId;
    const bool diagnostics =
        g_enableDiagnostics.load(std::memory_order_relaxed);
    if (addonVehicle && !diagnostics)
        return TRUE;

    const BOOL result = g_vehicleFilterContains(self, vehicleId);
    if (addonVehicle) {
        const uint32_t hit =
            g_testVehicleFilterHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t array = 0, count = 0, firstId = 0, lastId = 0;
        uint32_t object08 = 0, object2C = 0, donorIndex = UINT32_MAX, donorMeta = 0;
        const uintptr_t filter = reinterpret_cast<uintptr_t>(self);
        ReadU32(filter + 0x04, array);
        ReadU32(filter + 0x08, object08);
        ReadU32(filter + 0x0C, count);
        ReadU32(filter + 0x2C, object2C);
        if (array && count > 0 && count <= kMaxMappings) {
            ReadU32(array, firstId);
            ReadU32(static_cast<uintptr_t>(array) +
                    static_cast<uintptr_t>(count - 1) * 8, lastId);
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t candidateId = 0;
                const uintptr_t record = static_cast<uintptr_t>(array) +
                                         static_cast<uintptr_t>(i) * 8;
                if (ReadU32(record, candidateId) && candidateId == kDonorVehicleId) {
                    donorIndex = i;
                    ReadU32(record + 4, donorMeta);
                    break;
                }
            }
        }

        const uintptr_t caller =
            reinterpret_cast<uintptr_t>(_ReturnAddress());
        // Diagnostic bypass: let only TEST CAR pass the ID allowlist so the next
        // availability check and UI manufacturer-list construction can be observed.
        LOGF("[addon][vehicle-filter] hit=%u filter=%p requested=%u original=%d forced=1 array=%08X count=%u firstId=%u lastId=%u object08=%08X object2C=%08X donorIndex=%u donorMeta=%08X caller=%08X",
             hit, self, vehicleId, static_cast<int>(result), array, count,
             firstId, lastId, object08, object2C, donorIndex, donorMeta,
             static_cast<uint32_t>(caller));
        return TRUE;
    }
    return result;
}

uint8_t __fastcall HookedVehicleFilterIsAvailable(
    void* self, void* edx, uint32_t vehicleId, uint32_t condition)
{
    if (!g_vehicleFilterIsAvailable)
        return 0;

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t moduleBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

    // The two calls inside sub_291800 are the actual EasyDrive vehicle-ID
    // resolution branches. sub_290050 performs the follow-up availability
    // check when the requested ID is not in the current selection array.
    // These are runtime RVAs (IDB return addresses + the .text RVA 0x1000).
    const bool fromChangeCarSelection =
        caller == moduleBase + 0x00292865 ||
        caller == moduleBase + 0x00292897 ||
        caller == moduleBase + 0x002910CE;

    const uint8_t result = g_vehicleFilterIsAvailable(self, vehicleId, condition);
    if (vehicleId == kAddonTestVehicleId || fromChangeCarSelection) {
        const uint32_t hit = fromChangeCarSelection
            ? g_changeCarAvailableHits.fetch_add(1, std::memory_order_relaxed) + 1
            : g_testVehicleAvailableHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t object2C = 0, array = 0, count = 0;
        const uintptr_t filter = reinterpret_cast<uintptr_t>(self);
        ReadU32(filter + 0x04, array);
        ReadU32(filter + 0x0C, count);
        ReadU32(filter + 0x2C, object2C);
        LOGF("[addon][vehicle-available] hit=%u source=%s filter=%p requested=%u condition=%u result=%u array=%08X count=%u object2C=%08X caller=%08X",
             hit, fromChangeCarSelection ? "change-car" : "addon-test",
             self, vehicleId, condition, static_cast<unsigned>(result),
             array, count, object2C, static_cast<uint32_t>(caller));
    }
    return result;
}

int __stdcall HookedVehicleAvailabilityWrapper(uint32_t vehicleId)
{
    if (!g_vehicleAvailabilityWrapper)
        return 0;

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_vehicleAvailabilityWrapper(vehicleId);

    if (vehicleId == kAddonTestVehicleId) {
        const uint32_t hit =
            g_vehicleAvailabilityWrapperHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 128) {
            LOGF("[addon][vehicle-availability-wrapper] hit=%u requested=%u result=%d caller=%08X",
                 hit, vehicleId, result, static_cast<uint32_t>(caller));
        }
    }
    return result;
}

bool LogManufacturerGroupRefresh(const char* kind, const char* phase,
                                  uint32_t hit, void* self, uintptr_t caller,
                                  bool forceLog)
{
    // The active state remains set across thousands of idle update ticks.
    // These are diagnostic snapshots, so capture only the first sample window.
    if (!forceLog)
        return false;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint8_t dirtyFlag = 0;
    uint8_t stateFlag = 0;
    uint8_t siblingStateFlag = 0;
    uint8_t siblingStateFlagE9 = 0;
    uint8_t contextInitFlag = 0;
    uint8_t contextTransitionFlag = 0;
    bool dirtyReadable = false;
    bool stateReadable = false;
    bool siblingStateReadable = false;
    uint32_t context = 0;
    uint32_t managerBase = 0;
    uint32_t managerContext = 0;
    uint32_t stateObject = 0;
    uint32_t siblingStateObject = 0;
    uint32_t stateKey = 0;
    uint32_t siblingStateKey = 0;
    uint32_t contextKey = 0;
    uint32_t contextStateMachine = 0;
    uint32_t globalKey = 0;

    if (ReadableRange(object + 0x20, sizeof(dirtyFlag))) {
        std::memcpy(&dirtyFlag, reinterpret_cast<const void*>(object + 0x20),
                    sizeof(dirtyFlag));
        dirtyReadable = true;
    }
    ReadU32(object + 0x04, context);
    ReadU32(object + 0x28, managerBase);
    ReadU32(0x010C58C4, globalKey);

    if (managerBase &&
        static_cast<uintptr_t>(managerBase) <=
            std::numeric_limits<uintptr_t>::max() - 0x2F3FC &&
        ReadU32(static_cast<uintptr_t>(managerBase) + 0x2F3FC, managerContext) &&
        managerContext &&
        static_cast<uintptr_t>(managerContext) <=
            std::numeric_limits<uintptr_t>::max() - 0x2E7F) {
        const uintptr_t manager = static_cast<uintptr_t>(managerContext);
        ReadU8(manager + 0x2E7E, contextTransitionFlag);
        ReadU8(manager + 0x2E7F, contextInitFlag);
        ReadU32(manager + 0x2CE4, contextKey);
        ReadU32(manager + 0x2D0C, contextStateMachine);

        if (ReadableRange(manager + 0x04, 8)) {
            ReadU32(manager + 0x04, stateObject);
            ReadU32(manager + 0x08, siblingStateObject);

            if (stateObject &&
                ReadableRange(static_cast<uintptr_t>(stateObject) + 0xE8, sizeof(stateFlag))) {
                std::memcpy(&stateFlag,
                            reinterpret_cast<const void*>(static_cast<uintptr_t>(stateObject) + 0xE8),
                            sizeof(stateFlag));
                ReadU32(static_cast<uintptr_t>(stateObject) + 0xE4, stateKey);
                stateReadable = true;
            }

            if (siblingStateObject &&
                ReadableRange(static_cast<uintptr_t>(siblingStateObject) + 0xE8, 2)) {
                const uintptr_t sibling = static_cast<uintptr_t>(siblingStateObject);
                std::memcpy(&siblingStateFlag,
                            reinterpret_cast<const void*>(sibling + 0xE8),
                            sizeof(siblingStateFlag));
                std::memcpy(&siblingStateFlagE9,
                            reinterpret_cast<const void*>(sibling + 0xE9),
                            sizeof(siblingStateFlagE9));
                ReadU32(sibling + 0xE4, siblingStateKey);
                siblingStateReadable = true;
            }
        }
    }

    const bool active = dirtyFlag != 0 || stateFlag != 0;
    if (forceLog || active) {
        LOGF("[addon][manufacturer-refresh] kind=%s phase=%s hit=%u self=%p dirty20=%u dirtyRead=%u context=%08X managerBase=%08X managerContext=%08X state=%08X stateKey=%08X stateE8=%u stateRead=%u siblingState=%08X siblingKey=%08X siblingE8=%u siblingE9=%u siblingRead=%u contextKey=%08X contextInit=%u contextTransition=%u contextSM=%08X globalKey=%08X caller=%08X",
             kind, phase, hit, self, static_cast<unsigned>(dirtyFlag),
             dirtyReadable ? 1u : 0u, context, managerBase, managerContext,
             stateObject, stateKey, static_cast<unsigned>(stateFlag),
             stateReadable ? 1u : 0u, siblingStateObject, siblingStateKey,
             static_cast<unsigned>(siblingStateFlag),
             static_cast<unsigned>(siblingStateFlagE9), siblingStateReadable ? 1u : 0u,
             contextKey, static_cast<unsigned>(contextInitFlag),
             static_cast<unsigned>(contextTransitionFlag), contextStateMachine,
             globalKey, static_cast<uint32_t>(caller));
    }

    return active;
}

int __fastcall HookedManufacturerGroupBuild(void* self, void* edx)
{
    if (!g_manufacturerGroupBuild)
        return 0;

    const uint32_t hit =
        g_manufacturerGroupBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint8_t dirtyFlag = 0;
    uint32_t context = 0, managerBase = 0;
    if (ReadableRange(reinterpret_cast<uintptr_t>(self) + 0x20, sizeof(dirtyFlag))) {
        std::memcpy(&dirtyFlag,
                    reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(self) + 0x20),
                    sizeof(dirtyFlag));
    }
    ReadU32(reinterpret_cast<uintptr_t>(self) + 0x04, context);
    ReadU32(reinterpret_cast<uintptr_t>(self) + 0x28, managerBase);

    if (hit <= 64) {
        LOGF("[addon][manufacturer-build] phase=enter hit=%u self=%p dirty20=%u context=%08X managerBase=%08X caller=%08X",
             hit, self, static_cast<unsigned>(dirtyFlag), context, managerBase,
             static_cast<uint32_t>(caller));
    }

    const int result = g_manufacturerGroupBuild(self);
    if (hit <= 64) {
        LOGF("[addon][manufacturer-build] phase=exit hit=%u self=%p result=%d caller=%08X",
             hit, self, result, static_cast<uint32_t>(caller));
    }
    return result;
}

void __fastcall HookedManufacturerGroupUpdateA(void* self, void* edx)
{
    if (!g_manufacturerGroupUpdateA)
        return;

    const uint32_t hit =
        g_manufacturerGroupUpdateAHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const bool beforeActive =
        LogManufacturerGroupRefresh("update-A", "before", hit, self, caller, hit <= 32);

    g_manufacturerGroupUpdateA(self);

    LogManufacturerGroupRefresh("update-A", "after", hit, self, caller,
                                hit <= 32 || beforeActive);
}

void __fastcall HookedManufacturerGroupUpdateB(void* self, void* edx)
{
    if (!g_manufacturerGroupUpdateB)
        return;

    const uint32_t hit =
        g_manufacturerGroupUpdateBHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const bool beforeActive =
        LogManufacturerGroupRefresh("update-B", "before", hit, self, caller, hit <= 32);

    g_manufacturerGroupUpdateB(self);

    LogManufacturerGroupRefresh("update-B", "after", hit, self, caller,
                                hit <= 32 || beforeActive);
}

bool __fastcall HookedManufacturerGroupGateContains(void* self, void* edx,
                                                      uint32_t key)
{
    if (!g_manufacturerGroupGateContains)
        return false;

    // sub_2FA7E0 treats self as a sorted array container:
    // count = *(WORD *)(self+4), capacity = *(WORD *)(self+6),
    // entries = *(DWORD *)(self+0x0C), stride = 8, key at entry+0.
    const uintptr_t container = reinterpret_cast<uintptr_t>(self);
    uint16_t entryCount = 0, capacity = 0;
    uint32_t entries32 = 0;
    ReadU16(container + 0x04, entryCount);
    ReadU16(container + 0x06, capacity);
    ReadU32(container + 0x0C, entries32);

    const bool result = g_manufacturerGroupGateContains(self, key);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller == imageBase + kManufacturerGroupUpdateAGateReturnRva ||
        caller == imageBase + kManufacturerGroupUpdateBGateReturnRva) {
        const uint32_t hit =
            g_manufacturerGroupGateHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t globalKey = 0;
        ReadU32(0x010C58C4, globalKey);

        if (hit <= 32) {
            uint32_t lowerIndex = UINT32_MAX;
            uint32_t lowerKey = 0;
            uint32_t lowerFlags = 0;
            uint32_t previousKey = 0;
            uint32_t previousFlags = 0;
            uint32_t exactMatches = 0;
            uint32_t readableCount = 0;
            uint32_t firstKey = 0;
            uint32_t lastScannedKey = 0;
            const uint32_t scanCount = entryCount < 1024 ? entryCount : 1024;

            if (entries32 && scanCount &&
                ReadableRange(static_cast<uintptr_t>(entries32),
                              static_cast<size_t>(scanCount) * 8)) {
                for (uint32_t i = 0; i < scanCount; ++i) {
                    const uintptr_t entry =
                        static_cast<uintptr_t>(entries32) + static_cast<uintptr_t>(i) * 8;
                    uint32_t entryKey = 0;
                    uint8_t entryFlags = 0;
                    if (!ReadU32(entry, entryKey))
                        break;
                    ReadU8(entry + 4, entryFlags);
                    if (i == 0)
                        firstKey = entryKey;
                    lastScannedKey = entryKey;
                    ++readableCount;

                    if (entryKey == key)
                        ++exactMatches;
                    if (entryKey <= key) {
                        lowerIndex = i;
                        lowerKey = entryKey;
                        lowerFlags = entryFlags;
                    } else {
                        if (lowerIndex != UINT32_MAX) {
                            previousKey = lowerKey;
                            previousFlags = lowerFlags;
                        }
                        lowerIndex = i;
                        lowerKey = entryKey;
                        lowerFlags = entryFlags;
                        break;
                    }
                }
            }

            LOGF("[addon][manufacturer-gate] hit=%u self=%p requestedKey=%08X globalKey=%08X result=%u caller=%08X count=%u capacity=%u entries=%08X readable=%u first=%08X lastScanned=%08X exactMatches=%u lowerIndex=%08X lowerKey=%08X lowerFlags=%02X previousKey=%08X previousFlags=%02X scanTruncated=%u",
                 hit, self, key, globalKey, result ? 1u : 0u,
                 static_cast<uint32_t>(caller), static_cast<unsigned>(entryCount),
                 static_cast<unsigned>(capacity), entries32, readableCount,
                 firstKey, lastScannedKey, exactMatches, lowerIndex, lowerKey,
                 static_cast<unsigned>(lowerFlags), previousKey,
                 static_cast<unsigned>(previousFlags),
                 entryCount > scanCount ? 1u : 0u);
        }
    }
    return result;
}

int __fastcall HookedManufacturerGroupDirtyConditional(void* self, void* edx,
                                                         void* state)
{
    if (!g_manufacturerGroupDirtyConditional)
        return 0;

    const int result = g_manufacturerGroupDirtyConditional(self, state);
    const uint32_t hit =
        g_manufacturerGroupDirtyConditionalHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        uint8_t dirtyFlag = 0;
        uint32_t stateVtable = 0;
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        if (ReadableRange(object + 0x20, sizeof(dirtyFlag)))
            std::memcpy(&dirtyFlag, reinterpret_cast<const void*>(object + 0x20),
                        sizeof(dirtyFlag));
        ReadU32(reinterpret_cast<uintptr_t>(state), stateVtable);
        const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
        LOGF("[addon][manufacturer-dirty] kind=conditional hit=%u self=%p dirty20=%u state=%p stateVtable=%08X result=%d caller=%08X",
             hit, self, static_cast<unsigned>(dirtyFlag), state, stateVtable,
             result, static_cast<uint32_t>(caller));
    }
    return result;
}

void __fastcall HookedManufacturerGroupDirtySet(void* self, void* edx)
{
    if (!g_manufacturerGroupDirtySet)
        return;

    g_manufacturerGroupDirtySet(self);
    const uint32_t hit =
        g_manufacturerGroupDirtySetHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        uint8_t dirtyFlag = 0;
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        if (ReadableRange(object + 0x20, sizeof(dirtyFlag)))
            std::memcpy(&dirtyFlag, reinterpret_cast<const void*>(object + 0x20),
                        sizeof(dirtyFlag));
        const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
        LOGF("[addon][manufacturer-dirty] kind=set hit=%u self=%p dirty20=%u caller=%08X",
             hit, self, static_cast<unsigned>(dirtyFlag),
             static_cast<uint32_t>(caller));
    }
}

void __fastcall HookedManufacturerGroupStateEnable(void* self, void* edx)
{
    if (!g_manufacturerGroupStateEnable)
        return;

    g_manufacturerGroupStateEnable(self);
    const uint32_t hit =
        g_manufacturerGroupStateEnableHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        uint8_t stateFlag = 0;
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        if (ReadableRange(object + 0xE8, sizeof(stateFlag)))
            std::memcpy(&stateFlag, reinterpret_cast<const void*>(object + 0xE8),
                        sizeof(stateFlag));
        const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
        LOGF("[addon][manufacturer-state] kind=enable hit=%u self=%p stateE8=%u caller=%08X",
             hit, self, static_cast<unsigned>(stateFlag),
             static_cast<uint32_t>(caller));
    }
}

int __fastcall HookedManufacturerStateInitialize(void* self, void* edx, uint32_t key)
{
    if (!g_manufacturerStateInitialize)
        return 0;

    const uint32_t hit =
        g_manufacturerStateInitializeHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t initKey = key;
    const uintptr_t probeTargetState =
        g_manufacturerProbeTargetState.load(std::memory_order_relaxed);
    if (kEnableManufacturerProbeRedirect &&
        key == kManufacturerProbeOriginalKey && probeTargetState &&
        object == probeTargetState) {
        initKey = kManufacturerProbeCandidateKey;
        LOGF("[addon][manufacturer-probe] action=redirect self=%p originalKey=%08X candidateKey=%08X caller=%08X",
             self, key, initKey, static_cast<uint32_t>(caller));
    }

    uint8_t e8Before = 0, e9Before = 0;
    uint32_t dcBefore = 0, e4Before = 0, f4Before = 0, f8Before = 0;
    ReadU8(object + 0xE8, e8Before);
    ReadU8(object + 0xE9, e9Before);
    ReadU32(object + 0xDC, dcBefore);
    ReadU32(object + 0xE4, e4Before);
    ReadU32(object + 0xF4, f4Before);
    ReadU32(object + 0xF8, f8Before);

    // Read-only inventory of the native resource map. Keep this independent from
    // the experimental key redirect so diagnostics cannot change game state.
    if (kEnableManufacturerResourceCandidateScan && hit == 1)
        LogManufacturerResourceComponentCandidates(object, key, hit);

    if (hit <= 128) {
        LOGF("[addon][manufacturer-state-init] phase=before hit=%u self=%p key=%08X initKey=%08X e4=%08X dc=%08X e8=%u e9=%u f4=%08X f8=%08X caller=%08X",
             hit, self, key, initKey, e4Before, dcBefore, static_cast<unsigned>(e8Before),
             static_cast<unsigned>(e9Before), f4Before, f8Before,
             static_cast<uint32_t>(caller));
    }

    const int result = g_manufacturerStateInitialize(self, initKey);

    uint8_t e8After = 0, e9After = 0;
    uint32_t dcAfter = 0, e4After = 0, f4After = 0, f8After = 0;
    ReadU8(object + 0xE8, e8After);
    ReadU8(object + 0xE9, e9After);
    ReadU32(object + 0xDC, dcAfter);
    ReadU32(object + 0xE4, e4After);
    ReadU32(object + 0xF4, f4After);
    ReadU32(object + 0xF8, f8After);

    uint32_t selectedEntry32 = 0, selectedChunk32 = 0;
    uint32_t selectedEntryKey18 = 0, selectedAuxKey08C = 0;
    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
    if (f4After && static_cast<uintptr_t>(f4After) <= maxAddress - 0x28 &&
        ReadU32(static_cast<uintptr_t>(f4After) + 0x28, selectedChunk32) &&
        selectedChunk32 && static_cast<uintptr_t>(f8After) <= maxAddress - 0x90 &&
        static_cast<uintptr_t>(selectedChunk32) <=
            maxAddress - static_cast<uintptr_t>(f8After) - 0x90) {
        const uintptr_t selectedEntry =
            static_cast<uintptr_t>(selectedChunk32) + static_cast<uintptr_t>(f8After);
        selectedEntry32 = static_cast<uint32_t>(selectedEntry);
        ReadU32(selectedEntry + 0x18, selectedEntryKey18);
        // sub_30BAA0 reads selectedEntry + 140 decimal (= 0x8C), not +0x140.
        ReadU32(selectedEntry + 0x8C, selectedAuxKey08C);
    }

    if (hit <= 128) {
        LOGF("[addon][manufacturer-state-init] phase=after hit=%u self=%p key=%08X initKey=%08X result=%08X e4=%08X dc=%08X e8=%u e9=%u f4=%08X f8=%08X entry=%08X entryKey18=%08X auxKey08C=%08X caller=%08X",
             hit, self, key, initKey, static_cast<uint32_t>(result), e4After, dcAfter,
             static_cast<unsigned>(e8After), static_cast<unsigned>(e9After),
             f4After, f8After, selectedEntry32, selectedEntryKey18, selectedAuxKey08C,
             static_cast<uint32_t>(caller));
    }
    return result;
}

char __fastcall HookedResourceComponentFind(void* self, void* edx,
                                               const void* componentType)
{
    if (!g_resourceComponentFind)
        return 0;

    const char result = g_resourceComponentFind(self, componentType);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller != imageBase + kManufacturerStateComponentFindReturnRva)
        return result;

    const uint32_t hit =
        g_manufacturerComponentFindHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t expectedType = reinterpret_cast<uintptr_t>(componentType);
    uintptr_t node = reinterpret_cast<uintptr_t>(self);
    uint32_t nodeCount = 0;
    LOGF("[addon][manufacturer-component] hit=%u root=%p expectedType=%08X result=%u caller=%08X",
         hit, self, static_cast<uint32_t>(expectedType),
         static_cast<unsigned>(static_cast<uint8_t>(result)),
         static_cast<uint32_t>(caller));

    for (; node && nodeCount < 32; ++nodeCount) {
        uint32_t next = 0;
        uint32_t nodeType = 0;
        if (!ReadU32(node + 0x04, next) || !ReadU32(node + 0x14, nodeType)) {
            LOGF("[addon][manufacturer-component-node] hit=%u index=%u node=%08X unreadable=1",
                 hit, nodeCount, static_cast<uint32_t>(node));
            node = 0;
            break;
        }
        LOGF("[addon][manufacturer-component-node] hit=%u index=%u node=%08X type=%08X next=%08X",
             hit, nodeCount, static_cast<uint32_t>(node), nodeType, next);
        node = static_cast<uintptr_t>(next);
    }

    LOGF("[addon][manufacturer-component] hit=%u nodeCount=%u truncated=%u",
         hit, nodeCount, node ? 1u : 0u);
    return result;
}

int __fastcall HookedManufacturerContextUpdate(void* self, void* edx, uint32_t key)
{
    if (!g_manufacturerContextUpdate)
        return 0;

    const uint32_t hit =
        g_manufacturerContextUpdateHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint8_t initializeFlag = 0, stateE8Before = 0, stateE9Before = 0;
    uint32_t stateObject = 0;
    uint32_t contextIndex = 0;
    ReadU32(object, contextIndex);
    ReadU8(object + 0x2E7F, initializeFlag);
    ReadU32(object + 0x04, stateObject);
    if (stateObject) {
        ReadU8(static_cast<uintptr_t>(stateObject) + 0xE8, stateE8Before);
        ReadU8(static_cast<uintptr_t>(stateObject) + 0xE9, stateE9Before);
    }

    if (hit <= 96) {
        LOGF("[addon][manufacturer-context] phase=before hit=%u self=%p contextIndex=%08X key=%08X init2E7F=%u state=%08X stateE8=%u stateE9=%u caller=%08X",
             hit, self, contextIndex, key, static_cast<unsigned>(initializeFlag), stateObject,
             static_cast<unsigned>(stateE8Before), static_cast<unsigned>(stateE9Before),
             static_cast<uint32_t>(caller));
    }

    if (key == kManufacturerProbeOriginalKey && initializeFlag == 0 && stateObject) {
        uintptr_t noProbeTarget = 0;
        if (g_manufacturerProbeTargetState.compare_exchange_strong(
                noProbeTarget, static_cast<uintptr_t>(stateObject),
                std::memory_order_relaxed)) {
            LOGF("[addon][manufacturer-probe] target-captured context=%p state=%08X originalKey=%08X candidateKey=%08X",
                 self, stateObject, key, kManufacturerProbeCandidateKey);
        }
    }

    const int result = g_manufacturerContextUpdate(self, key);

    uint8_t stateE8After = 0, stateE9After = 0;
    uint32_t stateKeyAfter = 0;
    if (stateObject) {
        ReadU8(static_cast<uintptr_t>(stateObject) + 0xE8, stateE8After);
        ReadU8(static_cast<uintptr_t>(stateObject) + 0xE9, stateE9After);
        ReadU32(static_cast<uintptr_t>(stateObject) + 0xE4, stateKeyAfter);
    }
    if (hit <= 96) {
        LOGF("[addon][manufacturer-context] phase=after hit=%u self=%p contextIndex=%08X key=%08X state=%08X stateE8=%u stateE9=%u result=%08X caller=%08X",
             hit, self, contextIndex, key, stateObject, static_cast<unsigned>(stateE8After),
             static_cast<unsigned>(stateE9After), static_cast<uint32_t>(result),
             static_cast<uint32_t>(caller));
    }

    // The initial dirty notification can be consumed by Update-B before this
    // context has finished initializing. Re-arm it once, after the captured
    // state has actually become the 0x45D55-capable candidate state.
    const bool isCapturedCandidateState =
        key == kManufacturerProbeOriginalKey &&
        stateObject &&
        static_cast<uintptr_t>(stateObject) ==
            g_manufacturerProbeTargetState.load(std::memory_order_relaxed) &&
        stateKeyAfter == kManufacturerProbeCandidateKey &&
        stateE8After != 0 && result != 0;

    if (!kEnableManufacturerProbeDirtyRearm && isCapturedCandidateState) {
        LOGF("[addon][manufacturer-probe] action=dirty-rearm-disabled context=%p state=%08X stateKey=%08X stateE8=%u",
             self, stateObject, stateKeyAfter, static_cast<unsigned>(stateE8After));
    }

    if (kEnableManufacturerProbeDirtyRearm && isCapturedCandidateState &&
        g_manufacturerGroupDirtySet) {
        constexpr uintptr_t kManufacturerGroupDirtyObjectOffset = 0x14C08;
        const uintptr_t managerBase = static_cast<uintptr_t>(contextIndex);
        const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
        if (managerBase && managerBase <= maxAddress - kManufacturerGroupDirtyObjectOffset &&
            managerBase <= maxAddress - 0x2F3FC) {
            const uintptr_t groupObject = managerBase + kManufacturerGroupDirtyObjectOffset;
            uint32_t groupOwner = 0;
            uint32_t managerContext = 0;
            const bool relationshipValid =
                ReadU32(groupObject + 0x28, groupOwner) &&
                groupOwner == contextIndex &&
                ReadU32(managerBase + 0x2F3FC, managerContext) &&
                managerContext == static_cast<uint32_t>(object) &&
                ReadableRange(groupObject + 0x20, sizeof(uint8_t));
            if (relationshipValid) {
                bool notYetRearmed = false;
                if (g_manufacturerProbeDirtyRearmed.compare_exchange_strong(
                        notYetRearmed, true, std::memory_order_relaxed)) {
                    g_manufacturerGroupDirtySet(reinterpret_cast<void*>(groupObject));
                    uint8_t dirtyAfter = 0;
                    ReadU8(groupObject + 0x20, dirtyAfter);
                    LOGF("[addon][manufacturer-probe] action=dirty-rearm context=%p manager=%08X group=%p state=%08X stateKey=%08X stateE8=%u dirty20=%u result=%08X",
                         self, contextIndex, reinterpret_cast<void*>(groupObject),
                         stateObject, stateKeyAfter, static_cast<unsigned>(stateE8After),
                         static_cast<unsigned>(dirtyAfter), static_cast<uint32_t>(result));
                }
            } else {
                LOGF("[addon][manufacturer-probe] action=dirty-rearm-skip context=%p manager=%08X group=%p groupOwner=%08X managerContext=%08X expectedContext=%08X relationshipValid=0",
                     self, contextIndex, reinterpret_cast<void*>(groupObject),
                     groupOwner, managerContext, static_cast<uint32_t>(object));
            }
        }
    }
    return result;
}

int __fastcall HookedManufacturerResourceSelect(void* self, void* edx,
                                                  uint32_t key, uint32_t mode)
{
    if (!g_manufacturerResourceSelect)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t resourceContext = 0;
    ReadU32(object + 0x04, resourceContext);
    const uintptr_t state = static_cast<uintptr_t>(resourceContext);

    // Snapshot the exact table that sub_2E64F0 will use, before it changes the
    // selected-resource fields. Its lookup compares descriptor entry+0x18.
    uint32_t resourceBase32 = 0, resourceOffset = 0, chunk32 = 0, entries32 = 0;
    uint16_t entryCount16 = 0;
    bool tableReadable =
        ReadU32(state + 0x11C, resourceBase32) && resourceBase32 &&
        ReadU32(state + 0x120, resourceOffset) &&
        ReadU32(static_cast<uintptr_t>(resourceBase32) + 0x28, chunk32) && chunk32 &&
        ReadU16(static_cast<uintptr_t>(chunk32) + resourceOffset + 0x14, entryCount16) &&
        ReadU32(static_cast<uintptr_t>(chunk32) + resourceOffset + 0x10, entries32) &&
        entries32 && entryCount16 <= 1024;

    uint32_t entry18Matches = 0, mapKeyMatches = 0;
    uint32_t entry18Index = 0xFFFFFFFFu, mapKeyIndex = 0xFFFFFFFFu;
    uint32_t matchedEntry32 = 0, matchedMapEntry32 = 0;
    uint32_t matchedType1C = 0, matchedAux08C = 0, matchedHas45D55 = 0;
    if (tableReadable) {
        for (uint32_t i = 0; i < entryCount16; ++i) {
            uint32_t entry32 = 0, mapKey = 0, entryKey18 = 0;
            if (!ReadU32(static_cast<uintptr_t>(entries32) + i * 4, entry32) || !entry32 ||
                !ReadU32(object + 0x134 + i * 4, mapKey))
                continue;
            const uintptr_t entry = static_cast<uintptr_t>(entry32);
            if (mapKey == key) {
                ++mapKeyMatches;
                if (mapKeyIndex == 0xFFFFFFFFu) {
                    mapKeyIndex = i;
                    matchedMapEntry32 = entry32;
                }
            }
            if (!ReadU32(entry + 0x18, entryKey18) || entryKey18 != key)
                continue;

            ++entry18Matches;
            if (entry18Index != 0xFFFFFFFFu)
                continue;
            entry18Index = i;
            matchedEntry32 = entry32;
            ReadU32(entry + 0x1C, matchedType1C);
            ReadU32(entry + 0x8C, matchedAux08C);

            uint32_t entryObject32 = 0, componentBase32 = 0, componentOffset = 0;
            if (ReadU32(entry, entryObject32) && entryObject32 &&
                ReadU32(static_cast<uintptr_t>(entryObject32) + 0x28, componentBase32) &&
                ReadU32(entry + 0x04, componentOffset) &&
                componentBase32 && componentBase32 <= UINT32_MAX - componentOffset) {
                uintptr_t node = static_cast<uintptr_t>(componentBase32) + componentOffset;
                for (uint32_t n = 0; node && n < 64; ++n) {
                    uint32_t next = 0, type = 0;
                    if (!ReadU32(node + 0x04, next) || !ReadU32(node + 0x14, type))
                        break;
                    if (type == 0x00045D55) {
                        matchedHas45D55 = 1;
                        break;
                    }
                    node = static_cast<uintptr_t>(next);
                }
            }
        }
    }

    const int result = g_manufacturerResourceSelect(self, key, mode);
    const uint32_t hit =
        g_manufacturerResourceSelectHits.fetch_add(1, std::memory_order_relaxed) + 1;

    uint32_t storedKey = 0, selectedHeader = 0, selectedOffset = 0;
    ReadU32(object + 0x2CE4, storedKey);
    ReadU32(object + 0x2D10, selectedHeader);
    ReadU32(object + 0x2D14, selectedOffset);

    // Emit the first calls and every new (context, key, caller, mode) combination.
    static std::mutex logMutex;
    static std::unordered_set<uint64_t> loggedSelections;
    const uint64_t signature =
        (static_cast<uint64_t>(object >> 4) * 0x9E3779B185EBCA87ull) ^
        (static_cast<uint64_t>(key) << 17) ^
        (static_cast<uint64_t>(mode) << 9) ^
        static_cast<uint32_t>(caller);
    bool shouldLog = hit <= 32;
    if (!shouldLog) {
        std::lock_guard<std::mutex> lock(logMutex);
        if (loggedSelections.size() < 512)
            shouldLog = loggedSelections.insert(signature).second;
    }

    if (shouldLog) {
        LOGF("[addon][manufacturer-resource-select] hit=%u self=%p inputKey=%08X mode=%u storedKey=%08X result=%d selectedHeader=%08X selectedOffset=%08X state=%08X caller=%08X",
             hit, self, key, mode, storedKey, result, selectedHeader,
             selectedOffset, static_cast<uint32_t>(state), static_cast<uint32_t>(caller));
        LOGF("[addon][manufacturer-resource-select-table] hit=%u readable=%u resource=%08X tableOffset=%08X chunk=%08X entries=%08X count=%u entry18Matches=%u entry18Index=%08X matchedEntry=%08X type1C=%08X aux08C=%08X has45D55=%u mapKeyMatches=%u mapKeyIndex=%08X mapMatchedEntry=%08X",
             hit, tableReadable ? 1u : 0u, resourceBase32, resourceOffset,
             chunk32, entries32, static_cast<unsigned>(entryCount16),
             entry18Matches, entry18Index, matchedEntry32, matchedType1C,
             matchedAux08C, matchedHas45D55, mapKeyMatches, mapKeyIndex,
             matchedMapEntry32);
    }
    return result;
}

int __cdecl HookedVehicleMenuRefresh(char enabled)
{
    if (!g_vehicleMenuRefresh)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_vehicleMenuRefresh(enabled);
    const uint32_t hit =
        g_vehicleMenuRefreshHits.fetch_add(1, std::memory_order_relaxed) + 1;

    // This routine is reached from several UI callbacks. The caller address
    // distinguishes Change Car selection from generic catalogue refreshes.
    if (hit <= 128) {
        LOGF("[addon][vehicle-menu-refresh] hit=%u enabled=%u result=%d caller=%08X",
             hit, static_cast<unsigned>(enabled != 0), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedChangeCarAction(void* self, void* edx)
{
    if (!g_changeCarAction)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t hit =
        g_changeCarActionHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint8_t branchBefore = 0;
    ReadU8(reinterpret_cast<uintptr_t>(self) + 0x49, branchBefore);

    // Log before entering the original callback. If it faults while resolving
    // or loading the selected car, this marker will still be present in the log.
    if (hit <= 128) {
        LOGF("[addon][change-car-action] phase=before hit=%u self=%p branch49=%u caller=%08X",
             hit, self, static_cast<unsigned>(branchBefore),
             static_cast<uint32_t>(caller));
    }

    const int result = g_changeCarAction(self);
    uint8_t branchAfter = 0;
    ReadU8(reinterpret_cast<uintptr_t>(self) + 0x49, branchAfter);
    if (hit <= 128) {
        LOGF("[addon][change-car-action] phase=after hit=%u self=%p branch49=%u result=%d caller=%08X",
             hit, self, static_cast<unsigned>(branchAfter), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

uint8_t __fastcall HookedChangeCarSelection(void* self, void* edx)
{
    if (!g_changeCarSelection)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t hit =
        g_changeCarSelectionHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][change-car-selection] phase=before hit=%u self=%p caller=%08X",
             hit, self, static_cast<uint32_t>(caller));
    }

    const uint8_t result = g_changeCarSelection(self);
    if (hit <= 128) {
        LOGF("[addon][change-car-selection] phase=after hit=%u self=%p result=%u caller=%08X",
             hit, self, static_cast<unsigned>(result),
             static_cast<uint32_t>(caller));
    }
    return result;
}

using VehicleResourceRequestFn =
    int (__thiscall*)(void* self, int mode, int32_t vehicleId, int slot,
                      int arg5, void* resourceManager);
VehicleResourceRequestFn g_vehicleResourceRequest = nullptr;
std::atomic<uint32_t> g_vehicleResourceRequestHits{0};

using VehicleContextUpdateFn = int (__thiscall*)(void* self, int slot);
VehicleContextUpdateFn g_vehicleContextUpdate = nullptr;
std::atomic<uint32_t> g_vehicleContextUpdateHits{0};

using VehicleLoadSchedulerFn = char (__fastcall*)(void* self, void* edx);
VehicleLoadSchedulerFn g_vehicleLoadScheduler = nullptr;
std::atomic<uint32_t> g_vehicleLoadSchedulerHits{0};

using VehicleResourceManagerFinalizeFn =
    uint32_t (__thiscall*)(void* self, int arg1, int arg2, int arg3, int arg4);
VehicleResourceManagerFinalizeFn g_vehicleResourceManagerFinalize = nullptr;
std::atomic<uint32_t> g_vehicleResourceManagerFinalizeHits{0};
std::atomic<uintptr_t> g_addonTestResourceManager{0};
std::atomic<uintptr_t> g_addonTestPairAddress{0};

using VehicleResourceLookupFn =
    int (__thiscall*)(void* self, char mode, uint32_t* outValue);
VehicleResourceLookupFn g_vehicleResourceLookup = nullptr;
std::atomic<uint32_t> g_vehicleResourceLookupHits{0};

using VehicleResourceCallbackFn =
    void (__thiscall*)(void* self, const uint32_t* descriptor,
                       uint32_t descriptorSize, uint32_t owner, uint32_t slot);
VehicleResourceCallbackFn g_vehicleResourceCallback = nullptr;
std::atomic<uintptr_t> g_addonTestResourceCallback{0};
std::atomic<uint32_t> g_vehicleResourceCallbackHits{0};
using VehicleSecondaryStreamCallbackFn =
    void (__thiscall*)(void* self, const uint32_t* descriptor,
                       uint32_t descriptorSize, uint32_t owner, uint32_t slot);
VehicleSecondaryStreamCallbackFn g_vehicleSecondaryStreamCallback = nullptr;
std::atomic<uintptr_t> g_addonTestSecondaryStream{0};
std::atomic<uint32_t> g_vehicleSecondaryStreamCallbackHits{0};

using VehicleResourceRequestQueueDequeueFn =
    char (__thiscall*)(void* self, void* outRequest);
VehicleResourceRequestQueueDequeueFn g_vehicleResourceRequestQueueDequeue = nullptr;
std::atomic<uint32_t> g_vehicleResourceRequestQueueDequeueAddonHits{0};
std::atomic<uint32_t> g_vehicleResourceRequestQueueDequeueNativeHits{0};

using VehicleResourceRequestQueueEnqueueFn =
    char (__thiscall*)(void* self, const void* request, int priority);
VehicleResourceRequestQueueEnqueueFn g_vehicleResourceRequestQueueEnqueue = nullptr;
std::atomic<uint32_t> g_vehicleResourceRequestQueueEnqueueAddonHits{0};
std::atomic<uint32_t> g_vehicleResourceRequestQueueEnqueueNativeHits{0};

using VehicleResourcePrepareFn = int (__thiscall*)(void* self, char mode, uint32_t* outRequest);
VehicleResourcePrepareFn g_vehicleResourcePrepare = nullptr;
std::atomic<uint32_t> g_vehicleResourcePrepareHits{0};

using VehicleResourceStateMachineFn = uint32_t (__fastcall*)(void* self, void* edx);
VehicleResourceStateMachineFn g_vehicleResourceStateMachine = nullptr;
std::atomic<uint32_t> g_vehicleResourceStateMachineHits{0};

using VehicleResourceCompletionFn = int (__fastcall*)(void* self, void* edx);
VehicleResourceCompletionFn g_vehicleResourceCompletion = nullptr;
std::atomic<uint32_t> g_vehicleResourceCompletionHits{0};

using VehicleResourceRecordResolveFn =
    char (__thiscall*)(void* self, int resourceRecord, int* component,
                       int arg4, void* fallbackManager, int arg6, int arg7, int arg8);
VehicleResourceRecordResolveFn g_vehicleResourceRecordResolve = nullptr;
std::atomic<uint32_t> g_vehicleResourceRecordResolveHits{0};
std::atomic<uint32_t> g_vehicleResourceRecordResolveSuccesses{0};
std::atomic<uint32_t> g_vehicleResourceRecordResolveFailures{0};
__declspec(thread) bool g_traceAddonResourceRecordResolve = false;

using VehicleResourceEventPumpFn = int (__fastcall*)(void* self, void* edx);
VehicleResourceEventPumpFn g_vehicleResourceEventPump = nullptr;
std::atomic<uint32_t> g_vehicleResourceEventPumpHits{0};

using VehicleResourceCommandEnqueueFn =
    char (__fastcall*)(void* self, void* edx, int queueId, void* descriptor);
VehicleResourceCommandEnqueueFn g_vehicleResourceCommandEnqueue = nullptr;
std::atomic<uint32_t> g_vehicleResourceCommandEnqueueHits{0};

using VehicleResourceRingAEnqueueFn =
    char (__thiscall*)(void* self, void* descriptor, int size, int ownerTag);
VehicleResourceRingAEnqueueFn g_vehicleResourceRingAEnqueue = nullptr;
std::atomic<uint32_t> g_vehicleResourceRingAEnqueueHits{0};
std::atomic<uintptr_t> g_vehicleResourceQueue5TraceManager{0};
std::atomic<uint32_t> g_vehicleResourceQueue5TraceRemaining{0};
std::atomic<uintptr_t> g_vehicleResourceQueue6TraceManager{0};
std::atomic<uint32_t> g_vehicleResourceQueue6TraceRemaining{0};
std::atomic<uint32_t> g_vehicleResourceQueue6EnqueueHits{0};
std::atomic<uintptr_t> g_vehicleResourceQueue7TraceManager{0};
std::atomic<uint32_t> g_vehicleResourceQueue7TraceRemaining{0};
std::atomic<uint32_t> g_vehicleResourceQueue7EnqueueHits{0};

using VehicleResourceQueuePumpFn =
    void (__thiscall*)(void* self, int updateFlag, char allowDrain);
VehicleResourceQueuePumpFn g_vehicleResourceQueuePump = nullptr;
std::atomic<uint32_t> g_vehicleResourceQueuePumpHits{0};
// Lightweight ADDON-only budget for tracing queue-7 component resolution while
// the matching manager is pumped. This remains separate from broad diagnostics.
std::atomic<uint32_t> g_vehicleResourceQueuePumpAddonTraceRemaining{0};
std::atomic<uint32_t> g_vehicleResourceQueuePumpAddonTraceHits{0};
using VehicleResourceQueue2ConsumeFn = int (__fastcall*)(void* self);
VehicleResourceQueue2ConsumeFn g_vehicleResourceQueue2Consume = nullptr;
std::atomic<uint32_t> g_vehicleResourceQueue2ConsumeHits{0};
std::atomic<uint32_t> g_vehicleResourceQueue2EnqueueHits{0};
std::atomic<uint32_t> g_vehicleResourceQueue2TraceRemaining{0};
std::atomic<uintptr_t> g_vehicleResourceQueue2TraceManager{0};
using VehicleResourceNameHashFn = uint32_t (__cdecl*)(const char* path);
VehicleResourceNameHashFn g_vehicleResourceNameHash = nullptr;
std::atomic<uint32_t> g_vehicleResourceNameHashHits{0};

using VehicleResourceQueue2KeyLookupFn =
    int (__thiscall*)(void* self, uint32_t key, uint32_t resourceType,
                      uint32_t* outContext, char allowInactive,
                      uint8_t mask, int* resourceIndex);
VehicleResourceQueue2KeyLookupFn g_vehicleResourceQueue2KeyLookup = nullptr;
std::atomic<uint32_t> g_vehicleResourceQueue2KeyLookupHits{0};
__declspec(thread) bool g_traceAddonQueue2ResourceLookup = false;

using VehicleResourceQueue3ConsumeFn = void (__thiscall*)(void* self);
VehicleResourceQueue3ConsumeFn g_vehicleResourceQueue3Consume = nullptr;
std::atomic<uint32_t> g_vehicleResourceQueue3ConsumeHits{0};
std::atomic<uint32_t> g_vehicleResourceQueue3TraceRemaining{0};
std::atomic<uintptr_t> g_vehicleResourceQueue3TraceManager{0};

using VehicleResourceDescriptorLookupFn =
    uint32_t (__thiscall*)(void* self, uint32_t key);
VehicleResourceDescriptorLookupFn g_vehicleResourceDescriptorLookup = nullptr;
std::atomic<uint32_t> g_vehicleResourceDescriptorLookupHits{0};
__declspec(thread) bool g_traceAddonResourceDescriptorLookup = false;
__declspec(thread) uintptr_t g_traceAddonResourceDescriptorManager = 0;

using VehicleResourceBundleParseFn = char (__fastcall*)(void* self);
VehicleResourceBundleParseFn g_vehicleResourceBundleParse = nullptr;
std::atomic<uint32_t> g_vehicleResourceBundleParseHits{0};

using VehicleResourceRecordInsertFn =
    int (__thiscall*)(void* self, const uint32_t* input, uint32_t* outputRecord,
                      int recordIndex, int mode);
VehicleResourceRecordInsertFn g_vehicleResourceRecordInsert = nullptr;
std::atomic<uint32_t> g_vehicleResourceRecordInsertHits{0};

using VehicleResourceSlotResolveFn =
    int (__thiscall*)(void* self, int inputList, int outputList,
                      uint32_t count, char cleanup);
VehicleResourceSlotResolveFn g_vehicleResourceSlotResolve = nullptr;
std::atomic<uint32_t> g_vehicleResourceSlotResolveHits{0};

using VehicleResourceFollowupEnqueueFn =
    char (__fastcall*)(void* self, void* edx, void* descriptor, int size, int ownerTag);
VehicleResourceFollowupEnqueueFn g_vehicleResourceFollowupEnqueue = nullptr;
std::atomic<uint32_t> g_vehicleResourceFollowupEnqueueHits{0};

uint32_t* __stdcall HookedChangeCarCandidateValue(uint32_t* outValue)
{
    if (!g_changeCarCandidateValue)
        return outValue;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t* result = g_changeCarCandidateValue(outValue);
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller == imageBase + kChangeCarCandidateCallerRva) {
        const uint32_t hit =
            g_changeCarCandidateValueHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t candidateId = 0;
        ReadU32(reinterpret_cast<uintptr_t>(outValue), candidateId);
        if (hit <= 128) {
            LOGF("[addon][change-car-candidate] hit=%u id=%u output=%p result=%p caller=%08X",
                 hit, candidateId, outValue, result, static_cast<uint32_t>(caller));
        }
    }
    return const_cast<uint32_t*>(result);
}

int __fastcall HookedVehicleResourceRequest(void* self, void* edx,
                                            int mode, int32_t vehicleId,
                                            int slot, int arg5,
                                            void* resourceManager)
{
    if (!g_vehicleResourceRequest)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const bool trace = slot == 0 ||
                       vehicleId == static_cast<int32_t>(kAddonTestVehicleId);
    if (vehicleId == static_cast<int32_t>(kAddonTestVehicleId) &&
        slot >= 0 && slot < 16 && resourceManager) {
        g_addonTestResourceManager.store(
            reinterpret_cast<uintptr_t>(resourceManager), std::memory_order_relaxed);
        g_addonTestPairAddress.store(
            object + 0x428 + static_cast<uintptr_t>(slot) * 8,
            std::memory_order_relaxed);
    }
    const uint32_t hit = trace
        ? g_vehicleResourceRequestHits.fetch_add(1, std::memory_order_relaxed) + 1
        : 0;

    uint32_t rootBefore = 0;
    uint32_t pairObjectBefore = 0;
    uint32_t pairOffsetBefore = 0;
    uint32_t rootAfter = 0;
    uint32_t pairObjectAfter = 0;
    uint32_t pairOffsetAfter = 0;
    const bool rootReadBefore = ReadU32(object + 0x28, rootBefore);
    bool pairReadBefore = false;
    bool rootReadAfter = false;
    bool pairReadAfter = false;
    uintptr_t pairAddress = 0;

    if (slot >= 0 && slot < 16) {
        pairAddress = object + 0x428 + static_cast<uintptr_t>(slot) * 8;
        pairReadBefore =
            ReadU32(pairAddress, pairObjectBefore) &&
            ReadU32(pairAddress + 4, pairOffsetBefore);
    }

    if (trace && hit <= 128) {
        LOGF("[addon][vehicle-resource-request] phase=before hit=%u mode=%d vehicleId=%d slot=%d arg5=%d self=%p manager=%p root=%08X rootRead=%u pair={%08X,%08X} pairRead=%u caller=%08X",
             hit, mode, vehicleId, slot, arg5, self, resourceManager,
             rootBefore, static_cast<unsigned>(rootReadBefore),
             pairObjectBefore, pairOffsetBefore,
             static_cast<unsigned>(pairReadBefore),
             static_cast<uint32_t>(caller));
    }

    const int result =
        g_vehicleResourceRequest(self, mode, vehicleId, slot, arg5, resourceManager);

    rootReadAfter = ReadU32(object + 0x28, rootAfter);
    if (pairAddress) {
        pairReadAfter =
            ReadU32(pairAddress, pairObjectAfter) &&
            ReadU32(pairAddress + 4, pairOffsetAfter);
    }
    if (trace && hit <= 128) {
        LOGF("[addon][vehicle-resource-request] phase=after hit=%u result=%d root=%08X rootRead=%u pair={%08X,%08X} pairRead=%u caller=%08X",
             hit, result, rootAfter, static_cast<unsigned>(rootReadAfter),
             pairObjectAfter, pairOffsetAfter,
             static_cast<unsigned>(pairReadAfter),
             static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedVehicleContextUpdate(void* self, void* edx, int slot)
{
    if (!g_vehicleContextUpdate)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t rootBefore = 0;
    uint32_t pairObjectBefore = 0;
    uint32_t pairOffsetBefore = 0;
    const bool rootReadBefore = ReadU32(object + 0x28, rootBefore);
    bool pairReadBefore = false;
    uintptr_t pairAddress = 0;

    if (slot >= 0 && slot < 16) {
        pairAddress = object + 0x428 + static_cast<uintptr_t>(slot) * 8;
        pairReadBefore =
            ReadU32(pairAddress, pairObjectBefore) &&
            ReadU32(pairAddress + 4, pairOffsetBefore);
    }

    // Slot 0 is the relevant crash context. Capture its first samples and
    // subsequent pointer-state transitions, avoiding a per-frame log flood.
    const bool traceSlot = slot == 0;
    const uint32_t hit = traceSlot
        ? g_vehicleContextUpdateHits.fetch_add(1, std::memory_order_relaxed) + 1
        : 0;
    static std::atomic<uint32_t> lastRoot{0xFFFFFFFFu};
    static std::atomic<uint32_t> lastPairObject{0xFFFFFFFFu};
    static std::atomic<uint32_t> lastPairOffset{0xFFFFFFFFu};
    const uint32_t previousRoot =
        traceSlot ? lastRoot.exchange(rootBefore, std::memory_order_relaxed) : rootBefore;
    const uint32_t previousPairObject =
        traceSlot ? lastPairObject.exchange(pairObjectBefore, std::memory_order_relaxed)
                  : pairObjectBefore;
    const uint32_t previousPairOffset =
        traceSlot ? lastPairOffset.exchange(pairOffsetBefore, std::memory_order_relaxed)
                  : pairOffsetBefore;
    const bool trace = traceSlot &&
        (hit <= 16 || previousRoot != rootBefore ||
         previousPairObject != pairObjectBefore ||
         previousPairOffset != pairOffsetBefore);

    if (trace) {
        LOGF("[addon][vehicle-context-update] phase=before hit=%u slot=%d self=%p root=%08X rootRead=%u pair={%08X,%08X} pairRead=%u caller=%08X",
             hit, slot, self, rootBefore,
             static_cast<unsigned>(rootReadBefore),
             pairObjectBefore, pairOffsetBefore,
             static_cast<unsigned>(pairReadBefore),
             static_cast<uint32_t>(caller));
    }

    const int result = g_vehicleContextUpdate(self, slot);
    if (traceSlot && pairAddress) {
        uint32_t rootAfter = 0;
        uint32_t pairObjectAfter = 0;
        uint32_t pairOffsetAfter = 0;
        const bool rootReadAfter = ReadU32(object + 0x28, rootAfter);
        const bool pairReadAfter =
            ReadU32(pairAddress, pairObjectAfter) &&
            ReadU32(pairAddress + 4, pairOffsetAfter);
        if (trace || rootAfter != rootBefore ||
            pairObjectAfter != pairObjectBefore ||
            pairOffsetAfter != pairOffsetBefore) {
            LOGF("[addon][vehicle-context-update] phase=after hit=%u result=%d root=%08X rootRead=%u pair={%08X,%08X} pairRead=%u caller=%08X",
                 hit, result, rootAfter, static_cast<unsigned>(rootReadAfter),
                 pairObjectAfter, pairOffsetAfter,
                 static_cast<unsigned>(pairReadAfter),
                 static_cast<uint32_t>(caller));
        }
    }
    return result;
}

struct VehicleLoadSchedulerSnapshot {
    uint32_t stage = 0xFFFFFFFFu;
    uint32_t currentIndex = 0xFFFFFFFFu;
    uint32_t rowCount = 0xFFFFFFFFu;
    uint32_t managerState = 0xFFFFFFFFu;
    uint32_t pendingCount = 0xFFFFFFFFu;
    uint32_t arg0 = 0xFFFFFFFFu;
    uint32_t vehicleId = 0xFFFFFFFFu;
    uint32_t arg2 = 0xFFFFFFFFu;
    uint8_t descriptorState = 0xFFu;
    bool descriptorStateRead = false;
};

VehicleLoadSchedulerSnapshot ReadVehicleLoadSchedulerSnapshot(
    uintptr_t object, uint32_t forcedIndex = 0xFFFFFFFFu)
{
    VehicleLoadSchedulerSnapshot snapshot{};
    uint32_t descriptorArray = 0;
    ReadU32(object + 0xC4, snapshot.stage);
    ReadU32(object + 0xD0, snapshot.currentIndex);
    ReadU32(object + 0x10, snapshot.rowCount);
    ReadU32(object + 0x1C, snapshot.managerState);
    ReadU32(object + 0xE4, snapshot.pendingCount);

    const uint32_t rowIndex =
        forcedIndex < snapshot.rowCount ? forcedIndex : snapshot.currentIndex;
    if (rowIndex < snapshot.rowCount &&
        ReadU32(object + 0x0C, descriptorArray) && descriptorArray) {
        const uintptr_t row =
            static_cast<uintptr_t>(descriptorArray) +
            static_cast<uintptr_t>(rowIndex) * 16;
        ReadU32(row + 0x00, snapshot.arg0);
        ReadU32(row + 0x04, snapshot.vehicleId);
        ReadU32(row + 0x08, snapshot.arg2);
        snapshot.descriptorStateRead = ReadU8(row + 0x0C, snapshot.descriptorState);
    }
    return snapshot;
}

char __fastcall HookedVehicleLoadScheduler(void* self, void* edx)
{
    if (!g_vehicleLoadScheduler)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const VehicleLoadSchedulerSnapshot before =
        ReadVehicleLoadSchedulerSnapshot(object);
    // sub_136DC0 forwards row[0], row[1], row[2] as its first three
    // arguments. For this callback, row[0] is the mode and row[1] is VehicleId.
    const bool trace = before.vehicleId == kAddonTestVehicleId;

    const uint32_t hit = trace
        ? g_vehicleLoadSchedulerHits.fetch_add(1, std::memory_order_relaxed) + 1
        : 0;

    const char result = g_vehicleLoadScheduler(self, edx);

    if (trace && hit <= 128) {
        const VehicleLoadSchedulerSnapshot after =
            ReadVehicleLoadSchedulerSnapshot(object, before.currentIndex);

        // At managerState==0, sub_136DC0 invokes vtable+0x14 (the success
        // callback). Resolve its target and inspect the destination pair
        // immediately after that callback has returned.
        const bool reachedSuccessCallback =
            before.stage == 1 && before.managerState == 0;
        if (reachedSuccessCallback) {
            uint32_t vtable = 0;
            uint32_t successCallback = 0;
            uint32_t failureCallback = 0;
            uint32_t destinationObject = 0;
            uint32_t destinationOffset = 0;
            bool vtableRead = ReadU32(object, vtable);
            bool successRead = false;
            bool failureRead = false;
            if (vtableRead && vtable) {
                successRead = ReadU32(static_cast<uintptr_t>(vtable) + 0x14,
                                      successCallback);
                failureRead = ReadU32(static_cast<uintptr_t>(vtable) + 0x20,
                                      failureCallback);
            }

            bool destinationPairRead = false;
            if (before.arg2 < 16) {
                const uintptr_t pair =
                    object + 0x428 + static_cast<uintptr_t>(before.arg2) * 8;
                destinationPairRead =
                    ReadU32(pair, destinationObject) &&
                    ReadU32(pair + 4, destinationOffset);
            }

            LOGF("[addon][vehicle-load-scheduler] phase=success-callback hit=%u self=%p vtable=%08X vtableRead=%u successFn=%08X successRead=%u failureFn=%08X failureRead=%u mode=%u vehicleId=%u slot=%u result=%d managerStateBefore=%u managerStateAfter=%u rowStateAfter=%u pair={%08X,%08X} pairRead=%u",
                 hit, self, vtable, static_cast<unsigned>(vtableRead),
                 successCallback, static_cast<unsigned>(successRead),
                 failureCallback, static_cast<unsigned>(failureRead),
                 before.arg0, before.vehicleId, before.arg2,
                 static_cast<int>(result), before.managerState,
                 after.managerState,
                 static_cast<unsigned>(after.descriptorState),
                 destinationObject, destinationOffset,
                 static_cast<unsigned>(destinationPairRead));
        }

        LOGF("[addon][vehicle-load-scheduler] phase=after hit=%u result=%d arg0=%u vehicleId=%u arg2=%u stage=%u index=%u rowCount=%u managerState=%u pending=%u rowState=%u rowStateRead=%u",
             hit, static_cast<int>(result), after.arg0, after.vehicleId, after.arg2,
             after.stage, after.currentIndex, after.rowCount,
             after.managerState, after.pendingCount,
             static_cast<unsigned>(after.descriptorState),
             static_cast<unsigned>(after.descriptorStateRead));
    }
    return result;
}

void CopyVehicleResourcePath(uintptr_t object, char mode,
                               char (&path)[160], bool& readable)
{
    const uintptr_t address = object + (mode ? 0x248 : 0x160);
    readable = false;
    for (size_t i = 0; i + 1 < sizeof(path); ++i) {
        uint8_t value = 0;
        if (!ReadU8(address + i, value))
            break;
        path[i] = static_cast<char>(value);
        readable = true;
        if (!value)
            break;
    }
    path[sizeof(path) - 1] = 0;
}

void LogVehicleResourceEventQueue(uintptr_t object, const char* queueName,
                                     uint32_t baseOffset, uint32_t capacityOffset,
                                     uint32_t countOffset, uint32_t cursorOffset)
{
    uint32_t queueBase = 0;
    uint32_t capacity = 0;
    uint32_t count = 0;
    uint32_t cursor = 0;
    const bool baseRead = ReadU32(object + baseOffset, queueBase);
    const bool capacityRead = ReadU32(object + capacityOffset, capacity);
    const bool countRead = ReadU32(object + countOffset, count);
    const bool cursorRead = ReadU32(object + cursorOffset, cursor);

    if (!baseRead || !capacityRead || !countRead || !cursorRead) {
        LOGF("[addon][vehicle-resource-event-queue] queue=%s readable={%u,%u,%u,%u}",
             queueName, static_cast<unsigned>(baseRead),
             static_cast<unsigned>(capacityRead), static_cast<unsigned>(countRead),
             static_cast<unsigned>(cursorRead));
        return;
    }

    if (!count || !capacity || !queueBase)
        return;

    const uint32_t sampleCount = count < 4 ? count : 4;
    LOGF("[addon][vehicle-resource-event-queue] queue=%s base=%08X capacity=%u count=%u cursor=%u sampled=%u",
         queueName, queueBase, capacity, count, cursor, sampleCount);

    for (uint32_t i = 0; i < sampleCount; ++i) {
        const uint32_t index = static_cast<uint32_t>(
            (static_cast<uint64_t>(cursor) + i) % capacity);
        const uintptr_t slot = static_cast<uintptr_t>(queueBase) +
                               static_cast<uintptr_t>(index) * 8;
        uint32_t node = 0;
        uint32_t slotAux = 0;
        const bool nodeRead = ReadU32(slot, node);
        const bool slotAuxRead = ReadU32(slot + 4, slotAux);

        uint32_t fields[5]{};
        bool fieldReads[5]{};
        if (nodeRead && node) {
            for (size_t field = 0; field < 5; ++field)
                fieldReads[field] = ReadU32(static_cast<uintptr_t>(node) + field * 4,
                                            fields[field]);
        }

        LOGF("[addon][vehicle-resource-event-queue-entry] queue=%s ordinal=%u index=%u slot={%08X,%08X} slotRead={%u,%u} node=%08X fields={%08X,%08X,%08X,%08X,%08X} fieldRead={%u,%u,%u,%u,%u}",
             queueName, i, index, node, slotAux,
             static_cast<unsigned>(nodeRead), static_cast<unsigned>(slotAuxRead),
             node, fields[0], fields[1], fields[2], fields[3], fields[4],
             static_cast<unsigned>(fieldReads[0]),
             static_cast<unsigned>(fieldReads[1]),
             static_cast<unsigned>(fieldReads[2]),
             static_cast<unsigned>(fieldReads[3]),
             static_cast<unsigned>(fieldReads[4]));
    }
}

int __fastcall HookedVehicleResourceEventPump(void* self, void* edx)
{
    if (!g_vehicleResourceEventPump)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint8_t mode = 0;
    ReadU8(object + 0x354, mode);

    char path[160]{};
    bool pathReadable = false;
    CopyVehicleResourcePath(object, static_cast<char>(mode), path, pathReadable);
    if (!std::strstr(path, "VEH_2000000001_"))
        return g_vehicleResourceEventPump(self, edx);

    const uint32_t hit =
        g_vehicleResourceEventPumpHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t stateBefore = 0;
    uint32_t primaryCountBefore = 0;
    uint32_t secondaryCountBefore = 0;
    uint32_t resultDataPointerBefore = 0;
    uint32_t resultDataIndexBefore = 0;
    uint8_t flag358Before = 0;
    uint8_t flag404Before = 0;
    uint8_t flag405Before = 0;
    uint8_t flag407Before = 0;
    uint8_t flag408Before = 0;
    ReadU32(object + 0x120, stateBefore);
    ReadU32(object + 0x0C, primaryCountBefore);
    ReadU32(object + 0x2C, secondaryCountBefore);
    ReadU32(object + 0x36C, resultDataPointerBefore);
    ReadU32(object + 0x370, resultDataIndexBefore);
    ReadU8(object + 0x358, flag358Before);
    ReadU8(object + 0x404, flag404Before);
    ReadU8(object + 0x405, flag405Before);
    ReadU8(object + 0x407, flag407Before);
    ReadU8(object + 0x408, flag408Before);

    if (hit <= 128) {
        LOGF("[addon][vehicle-resource-events] phase=before hit=%u self=%p pathReadable=%u path=%s mode=%u state=%u resultData={pointer:%08X,index:%u} flags={358:%u,404:%u,405:%u,407:%u,408:%u} queueCounts={primary:%u,secondary:%u}",
             hit, self, static_cast<unsigned>(pathReadable), path,
             static_cast<unsigned>(mode), stateBefore,
             resultDataPointerBefore, resultDataIndexBefore,
             static_cast<unsigned>(flag358Before),
             static_cast<unsigned>(flag404Before),
             static_cast<unsigned>(flag405Before),
             static_cast<unsigned>(flag407Before),
             static_cast<unsigned>(flag408Before),
             primaryCountBefore, secondaryCountBefore);
        LogVehicleResourceEventQueue(object, "primary", 0x04, 0x08, 0x0C, 0x10);
        LogVehicleResourceEventQueue(object, "events", 0x24, 0x28, 0x2C, 0x30);
    }

    const int result = g_vehicleResourceEventPump(self, edx);

    uint32_t stateAfter = 0;
    uint32_t primaryCountAfter = 0;
    uint32_t secondaryCountAfter = 0;
    uint32_t resultDataPointerAfter = 0;
    uint32_t resultDataIndexAfter = 0;
    uint8_t flag358After = 0;
    uint8_t flag404After = 0;
    uint8_t flag405After = 0;
    uint8_t flag407After = 0;
    uint8_t flag408After = 0;
    ReadU32(object + 0x120, stateAfter);
    ReadU32(object + 0x0C, primaryCountAfter);
    ReadU32(object + 0x2C, secondaryCountAfter);
    ReadU32(object + 0x36C, resultDataPointerAfter);
    ReadU32(object + 0x370, resultDataIndexAfter);
    ReadU8(object + 0x358, flag358After);
    ReadU8(object + 0x404, flag404After);
    ReadU8(object + 0x405, flag405After);
    ReadU8(object + 0x407, flag407After);
    ReadU8(object + 0x408, flag408After);

    if (hit <= 128) {
        LOGF("[addon][vehicle-resource-events] phase=after hit=%u result=%d state={%u,%u} resultData={pointer:%08X->%08X,index:%u->%u} flags={358:%u->%u,404:%u->%u,405:%u->%u,407:%u->%u,408:%u->%u} queueCounts={primary:%u->%u,secondary:%u->%u}",
             hit, result, stateBefore, stateAfter,
             resultDataPointerBefore, resultDataPointerAfter,
             resultDataIndexBefore, resultDataIndexAfter,
             static_cast<unsigned>(flag358Before), static_cast<unsigned>(flag358After),
             static_cast<unsigned>(flag404Before), static_cast<unsigned>(flag404After),
             static_cast<unsigned>(flag405Before), static_cast<unsigned>(flag405After),
             static_cast<unsigned>(flag407Before), static_cast<unsigned>(flag407After),
             static_cast<unsigned>(flag408Before), static_cast<unsigned>(flag408After),
             primaryCountBefore, primaryCountAfter,
             secondaryCountBefore, secondaryCountAfter);
    }
    return result;
}

// Minimal arming hook used by ResourceDescriptorLookupTrace. Unlike the full
// ADDON diagnostics wrapper, this performs only the path/header checks needed to
// identify the test bundle and does not snapshot or log the surrounding queues.
char __fastcall HookedVehicleResourceCommandEnqueueDescriptorTrace(
    void* self, void* edx, int queueId, void* descriptor)
{
    if (!g_vehicleResourceCommandEnqueue)
        return 0;

    if (queueId == 3 && descriptor) {
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        const uintptr_t command = reinterpret_cast<uintptr_t>(descriptor);
        uint32_t commandType = 0;
        uint32_t commandMarker = 0;
        if (ReadU32(command, commandType) && ReadU32(command + 4, commandMarker) &&
            commandType == 10 && commandMarker == 0xFFFFFFFE) {
            uint8_t mode = 0;
            ReadU8(object + 0x354, mode);
            char path[160]{};
            bool pathReadable = false;
            CopyVehicleResourcePath(object, static_cast<char>(mode), path, pathReadable);
            if (pathReadable && std::strstr(path, "VEH_2000000001_")) {
                uint32_t manager = 0;
                if (ReadU32(object + 0x48, manager) && manager) {
                    // Arm before enqueue publishes the command; queue 3 may be
                    // serviced immediately on another thread.
                    g_vehicleResourceQueue3TraceManager.store(
                        static_cast<uintptr_t>(manager), std::memory_order_relaxed);
                    g_vehicleResourceQueue3TraceRemaining.store(128, std::memory_order_relaxed);
                    g_vehicleResourceQueuePumpAddonTraceRemaining.store(
                        1024, std::memory_order_relaxed);
                }
            }
        }
    }

    return g_vehicleResourceCommandEnqueue(self, edx, queueId, descriptor);
}

// Minimal queue-3 wrapper: scope the descriptor lookup trace to a bounded
// number of calls for the manager armed by the matching ADDON command.
void __fastcall HookedVehicleResourceQueue3DescriptorTrace(void* self, void*)
{
    if (!g_vehicleResourceQueue3Consume)
        return;

    uint32_t managerValue = 0;
    ReadU32(reinterpret_cast<uintptr_t>(self) + 0x48, managerValue);
    const uintptr_t manager = static_cast<uintptr_t>(managerValue);
    const uintptr_t targetManager =
        g_vehicleResourceQueue3TraceManager.load(std::memory_order_relaxed);

    uint32_t remaining = g_vehicleResourceQueue3TraceRemaining.load(std::memory_order_relaxed);
    bool traceThisCall = false;
    while (manager && manager == targetManager && remaining != 0) {
        if (g_vehicleResourceQueue3TraceRemaining.compare_exchange_weak(
                remaining, remaining - 1, std::memory_order_relaxed)) {
            traceThisCall = true;
            break;
        }
    }

    if (!traceThisCall) {
        g_vehicleResourceQueue3Consume(self);
        return;
    }

    const bool previousTrace = g_traceAddonResourceDescriptorLookup;
    const uintptr_t previousManager = g_traceAddonResourceDescriptorManager;
    g_traceAddonResourceDescriptorLookup = true;
    g_traceAddonResourceDescriptorManager = manager;
    g_vehicleResourceQueue3Consume(self);
    g_traceAddonResourceDescriptorManager = previousManager;
    g_traceAddonResourceDescriptorLookup = previousTrace;
}

char __fastcall HookedVehicleResourceCommandEnqueue(
    void* self, void* edx, int queueId, void* descriptor)
{
    if (!g_vehicleResourceCommandEnqueue)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint8_t mode = 0;
    ReadU8(object + 0x354, mode);

    char path[160]{};
    bool pathReadable = false;
    CopyVehicleResourcePath(object, static_cast<char>(mode), path, pathReadable);

    uint32_t commandType = 0;
    uint32_t commandMarker = 0;
    const uintptr_t command = reinterpret_cast<uintptr_t>(descriptor);
    const bool commandTypeRead = descriptor && ReadU32(command, commandType);
    const bool commandMarkerRead = descriptor && ReadU32(command + 4, commandMarker);

    // sub_6DC1F0 submits this type-10, 56-byte descriptor to queue 3.
    if (queueId != 3 || !commandTypeRead || !commandMarkerRead ||
        commandType != 10 || commandMarker != 0xFFFFFFFE ||
        !std::strstr(path, "VEH_2000000001_")) {
        return g_vehicleResourceCommandEnqueue(self, edx, queueId, descriptor);
    }

    uint32_t words[12]{};
    bool wordReads[12]{};
    for (size_t i = 0; i < 12; ++i)
        wordReads[i] = ReadU32(command + i * 4, words[i]);

    uint8_t trailingFlag = 0;
    const bool trailingFlagRead = ReadU8(command + 0x30, trailingFlag);

    uint32_t state = 0;
    uint32_t managerTag = 0;
    uint32_t managerIndex = 0;
    uint32_t progress = 0;
    uint32_t resourceObject = 0;
    uint32_t resourceOffset = 0;
    uint32_t resourceIndex = 0;
    ReadU32(object + 0x120, state);
    ReadU32(object + 0x44, managerTag);
    ReadU32(object + 0x48, managerIndex);
    ReadU32(object + 0x3F0, progress);
    ReadU32(object + 0x3A8, resourceObject);
    ReadU32(object + 0x3AC, resourceOffset);
    ReadU32(object + 0x3B0, resourceIndex);

    const uint32_t hit =
        g_vehicleResourceCommandEnqueueHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t queueObjectBefore = 0;
    uint32_t ringTableBefore = 0;
    uint32_t ringCapacityBefore = 0;
    uint32_t ringCountBefore = 0;
    uint32_t ringReadBefore = 0;
    uint32_t ringWriteBefore = 0;
    uint32_t ringDataBaseBefore = 0;
    uint32_t ringDataSizeBefore = 0;
    uint32_t ringTailBefore = 0;
    if (queueId == 3 && managerIndex) {
        ReadU32(static_cast<uintptr_t>(managerIndex) + 0x27384, queueObjectBefore);
        if (queueObjectBefore) {
            const uintptr_t ring = static_cast<uintptr_t>(queueObjectBefore) + 4;
            ReadU32(ring + 0x00, ringTableBefore);
            ReadU32(ring + 0x04, ringCapacityBefore);
            ReadU32(ring + 0x08, ringCountBefore);
            ReadU32(ring + 0x0C, ringReadBefore);
            ReadU32(ring + 0x10, ringWriteBefore);
            ReadU32(ring + 0x14, ringDataBaseBefore);
            ReadU32(ring + 0x18, ringDataSizeBefore);
            ReadU32(ring + 0x1C, ringTailBefore);
        }
    }

    // Arm the consumer trace BEFORE publishing the command. Queue 3 can be
    // serviced by another thread immediately after the ring entry is committed,
    // before this enqueue wrapper returns to its caller.
    if (queueId == 3 && managerIndex) {
        g_vehicleResourceQueue3TraceManager.store(
            static_cast<uintptr_t>(managerIndex), std::memory_order_relaxed);
        g_vehicleResourceQueue3TraceRemaining.store(128, std::memory_order_relaxed);
    }

    const char result =
        g_vehicleResourceCommandEnqueue(self, edx, queueId, descriptor);

    if (queueId == 3 && queueObjectBefore) {
        uint32_t queueObjectAfter = 0;
        uint32_t ringTableAfter = 0;
        uint32_t ringCapacityAfter = 0;
        uint32_t ringCountAfter = 0;
        uint32_t ringReadAfter = 0;
        uint32_t ringWriteAfter = 0;
        uint32_t ringDataBaseAfter = 0;
        uint32_t ringDataSizeAfter = 0;
        uint32_t ringTailAfter = 0;
        ReadU32(static_cast<uintptr_t>(managerIndex) + 0x27384, queueObjectAfter);
        if (queueObjectAfter) {
            const uintptr_t ring = static_cast<uintptr_t>(queueObjectAfter) + 4;
            ReadU32(ring + 0x00, ringTableAfter);
            ReadU32(ring + 0x04, ringCapacityAfter);
            ReadU32(ring + 0x08, ringCountAfter);
            ReadU32(ring + 0x0C, ringReadAfter);
            ReadU32(ring + 0x10, ringWriteAfter);
            ReadU32(ring + 0x14, ringDataBaseAfter);
            ReadU32(ring + 0x18, ringDataSizeAfter);
            ReadU32(ring + 0x1C, ringTailAfter);
        }

        uint32_t insertedPayload = 0;
        uint32_t insertedSize = 0;
        uint32_t insertedType = 0;
        uint32_t insertedMarker = 0;
        bool insertedSlotRead = false;
        if (ringTableAfter && ringCapacityAfter) {
            const uint32_t slotIndex = ringWriteBefore % ringCapacityAfter;
            const uintptr_t slot = static_cast<uintptr_t>(ringTableAfter) +
                static_cast<uintptr_t>(slotIndex) * 8;
            insertedSlotRead = ReadU32(slot, insertedPayload) &&
                ReadU32(slot + 4, insertedSize);
            if (insertedPayload) {
                ReadU32(insertedPayload, insertedType);
                ReadU32(static_cast<uintptr_t>(insertedPayload) + 4, insertedMarker);
            }
        }

        LOGF("[addon][vehicle-resource-enqueue-ring] manager=%08X queue=%08X->%08X result=%d before={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} after={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} attemptedSlot=%u slotRead=%u payload=%08X size=%u copiedWords={%08X,%08X}",
             managerIndex, queueObjectBefore, queueObjectAfter,
             static_cast<int>(result),
             ringTableBefore, ringCapacityBefore, ringCountBefore,
             ringReadBefore, ringWriteBefore, ringDataBaseBefore,
             ringDataSizeBefore, ringTailBefore,
             ringTableAfter, ringCapacityAfter, ringCountAfter,
             ringReadAfter, ringWriteAfter, ringDataBaseAfter,
             ringDataSizeAfter, ringTailAfter,
             ringCapacityAfter ? ringWriteBefore % ringCapacityAfter : 0,
             static_cast<unsigned>(insertedSlotRead), insertedPayload,
             insertedSize, insertedType, insertedMarker);
    }


    if (hit <= 128) {
        LOGF("[addon][vehicle-resource-command-enqueue] hit=%u self=%p pathReadable=%u path=%s mode=%u queueId=%d command=%p words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} wordRead={%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u} trailingFlag=%02X trailingFlagRead=%u state=%u manager={%08X,%08X} progress=%08X resource={%08X,%08X,%08X} result=%d",
             hit, self, static_cast<unsigned>(pathReadable), path,
             static_cast<unsigned>(mode), queueId, descriptor,
             words[0], words[1], words[2], words[3], words[4], words[5],
             words[6], words[7], words[8], words[9], words[10], words[11],
             static_cast<unsigned>(wordReads[0]), static_cast<unsigned>(wordReads[1]),
             static_cast<unsigned>(wordReads[2]), static_cast<unsigned>(wordReads[3]),
             static_cast<unsigned>(wordReads[4]), static_cast<unsigned>(wordReads[5]),
             static_cast<unsigned>(wordReads[6]), static_cast<unsigned>(wordReads[7]),
             static_cast<unsigned>(wordReads[8]), static_cast<unsigned>(wordReads[9]),
             static_cast<unsigned>(wordReads[10]), static_cast<unsigned>(wordReads[11]),
             static_cast<unsigned>(trailingFlag),
             static_cast<unsigned>(trailingFlagRead), state,
             managerTag, managerIndex, progress, resourceObject, resourceOffset,
             resourceIndex, static_cast<int>(result));
    }

    return result;
}


char __fastcall HookedVehicleResourceRingAEnqueue(
    void* self, void* edx, void* descriptor, int size, int ownerTag)
{
    if (!g_vehicleResourceRingAEnqueue)
        return 0;

    const uintptr_t queueObject = reinterpret_cast<uintptr_t>(self);
    const uintptr_t command = reinterpret_cast<uintptr_t>(descriptor);
    uint32_t commandType = 0;
    uint32_t commandMarker = 0;
    const bool commandHeaderRead = descriptor &&
        ReadU32(command, commandType) &&
        ReadU32(command + 4, commandMarker);

    char commandPath[128]{};
    bool commandPathRead = false;
    if (commandHeaderRead && commandType == 5 && size == 0xD4 &&
        ReadableRange(command + 9, sizeof(commandPath) - 1)) {
        std::memcpy(commandPath,
                    reinterpret_cast<const void*>(command + 9),
                    sizeof(commandPath) - 1);
        commandPath[sizeof(commandPath) - 1] = '\0';
        commandPathRead = true;
    }

    uint32_t queueId = 0;
    uint32_t manager = 0;
    uint32_t vtable = 0;
    uint32_t method1 = 0;
    ReadU32(queueObject + 0x44, queueId);
    ReadU32(queueObject + 0x48, manager);

    // Queue 1 state 7 publishes a 40-byte type-0x10 handoff to manager slot 6
    // (manager + 0x27390). Trace this distinct path; it is not queue 3's type 10.
    const bool isAddonQueue6Handoff = manager && queueId == 6 &&
        commandHeaderRead && commandType == 0x10 &&
        commandMarker == 0xFFFFFFFE && size == 0x28;
    if (isAddonQueue6Handoff) {
        const uint32_t hit =
            g_vehicleResourceQueue6EnqueueHits.fetch_add(1, std::memory_order_relaxed) + 1;
        g_vehicleResourceQueue6TraceManager.store(
            static_cast<uintptr_t>(manager), std::memory_order_relaxed);
        g_vehicleResourceQueue6TraceRemaining.store(64, std::memory_order_relaxed);

        ReadU32(queueObject, vtable);
        if (vtable)
            ReadU32(static_cast<uintptr_t>(vtable) + 4, method1);

        uint32_t tableBefore = 0, capacityBefore = 0, countBefore = 0;
        uint32_t readBefore = 0, writeBefore = 0, dataBaseBefore = 0;
        uint32_t dataSizeBefore = 0, tailBefore = 0;
        const uintptr_t ring = queueObject + 4;
        const bool ringBeforeRead =
            ReadU32(ring + 0x00, tableBefore) &&
            ReadU32(ring + 0x04, capacityBefore) &&
            ReadU32(ring + 0x08, countBefore) &&
            ReadU32(ring + 0x0C, readBefore) &&
            ReadU32(ring + 0x10, writeBefore) &&
            ReadU32(ring + 0x14, dataBaseBefore) &&
            ReadU32(ring + 0x18, dataSizeBefore) &&
            ReadU32(ring + 0x1C, tailBefore);
        uint32_t words[10]{};
        for (size_t i = 0; i < 10; ++i)
            ReadU32(command + i * 4, words[i]);

        const char result =
            g_vehicleResourceRingAEnqueue(self, descriptor, size, ownerTag);

        uint32_t tableAfter = 0, capacityAfter = 0, countAfter = 0;
        uint32_t readAfter = 0, writeAfter = 0, dataBaseAfter = 0;
        uint32_t dataSizeAfter = 0, tailAfter = 0;
        const bool ringAfterRead =
            ReadU32(ring + 0x00, tableAfter) &&
            ReadU32(ring + 0x04, capacityAfter) &&
            ReadU32(ring + 0x08, countAfter) &&
            ReadU32(ring + 0x0C, readAfter) &&
            ReadU32(ring + 0x10, writeAfter) &&
            ReadU32(ring + 0x14, dataBaseAfter) &&
            ReadU32(ring + 0x18, dataSizeAfter) &&
            ReadU32(ring + 0x1C, tailAfter);
        LOGF("[addon][vehicle-resource-queue6-enqueue] hit=%u queue=%08X qid=%u manager=%08X vtable=%08X method1=%08X command=%08X type=%08X marker=%08X size=%d ownerTag=%08X words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} ringARead={%u,%u} before={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} after={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} result=%d",
             hit, static_cast<uint32_t>(queueObject), queueId, manager,
             vtable, method1, static_cast<uint32_t>(command), commandType,
             commandMarker, size, static_cast<uint32_t>(ownerTag),
             words[0], words[1], words[2], words[3], words[4],
             words[5], words[6], words[7], words[8], words[9],
             static_cast<unsigned>(ringBeforeRead),
             static_cast<unsigned>(ringAfterRead),
             tableBefore, capacityBefore, countBefore, readBefore,
             writeBefore, dataBaseBefore, dataSizeBefore, tailBefore,
             tableAfter, capacityAfter, countAfter, readAfter,
             writeAfter, dataBaseAfter, dataSizeAfter, tailAfter,
             static_cast<int>(result));
        return result;
    }

    // Queue 6's async reader publishes type-19 completion work to manager slot 7.
    const bool isAddonQueue7Completion = manager && queueId == 7 &&
        commandHeaderRead && commandType == 19 &&
        commandMarker == 0xFFFFFFFE && size == 0x28;
    if (isAddonQueue7Completion) {
        const uint32_t hit =
            g_vehicleResourceQueue7EnqueueHits.fetch_add(1, std::memory_order_relaxed) + 1;
        g_vehicleResourceQueue7TraceManager.store(
            static_cast<uintptr_t>(manager), std::memory_order_relaxed);
        g_vehicleResourceQueue7TraceRemaining.store(64, std::memory_order_relaxed);

        ReadU32(queueObject, vtable);
        if (vtable)
            ReadU32(static_cast<uintptr_t>(vtable) + 4, method1);

        uint32_t words[10]{};
        for (size_t i = 0; i < 10; ++i)
            ReadU32(command + i * 4, words[i]);

        const uintptr_t ring = queueObject + 4;
        uint32_t tableBefore=0, capBefore=0, countBefore=0, readBefore=0, writeBefore=0;
        const bool ringBeforeRead =
            ReadU32(ring, tableBefore) && ReadU32(ring+4, capBefore) &&
            ReadU32(ring+8, countBefore) && ReadU32(ring+0x0C, readBefore) &&
            ReadU32(ring+0x10, writeBefore);

        const char result =
            g_vehicleResourceRingAEnqueue(self, descriptor, size, ownerTag);

        uint32_t tableAfter=0, capAfter=0, countAfter=0, readAfter=0, writeAfter=0;
        const bool ringAfterRead =
            ReadU32(ring, tableAfter) && ReadU32(ring+4, capAfter) &&
            ReadU32(ring+8, countAfter) && ReadU32(ring+0x0C, readAfter) &&
            ReadU32(ring+0x10, writeAfter);

        LOGF("[addon][vehicle-resource-queue7-enqueue] hit=%u queue=%08X qid=%u manager=%08X vtable=%08X method1=%08X command=%08X type=%u marker=%08X size=%d ownerTag=%08X words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} ringARead={%u,%u} before={table:%08X capacity:%u count:%u read:%u write:%u} after={table:%08X capacity:%u count:%u read:%u write:%u} result=%d",
             hit, static_cast<uint32_t>(queueObject), queueId, manager,
             vtable, method1, static_cast<uint32_t>(command), commandType,
             commandMarker, size, static_cast<uint32_t>(ownerTag),
             words[0],words[1],words[2],words[3],words[4],
             words[5],words[6],words[7],words[8],words[9],
             static_cast<unsigned>(ringBeforeRead),
             static_cast<unsigned>(ringAfterRead),
             tableBefore,capBefore,countBefore,readBefore,writeBefore,
             tableAfter,capAfter,countAfter,readAfter,writeAfter,
             static_cast<int>(result));
        return result;
    }

    // Queue 2 receives the 0x98-byte type-23 task events emitted while the
    // target secondary stream drains its asynchronous work nodes.
    uint32_t workManager = 0;
    if (command && size >= 0x94)
        ReadU32(command + 0x8C, workManager);
    const uintptr_t targetSecondaryStream =
        g_addonTestSecondaryStream.load(std::memory_order_relaxed);
    const bool isAddonQueue2Work = manager && queueId == 2 &&
        commandHeaderRead && commandType == 23 &&
        commandMarker == 0xFFFFFFFE && size == 0x98 &&
        targetSecondaryStream &&
        static_cast<uintptr_t>(workManager) == targetSecondaryStream + 0x38;
    if (isAddonQueue2Work) {
        const uint32_t hit =
            g_vehicleResourceQueue2EnqueueHits.fetch_add(1, std::memory_order_relaxed) + 1;
        // Arm before publishing the entry: the queue consumer may run on another
        // thread as soon as the ring insertion commits.
        g_vehicleResourceQueue2TraceManager.store(
            static_cast<uintptr_t>(manager), std::memory_order_relaxed);
        g_vehicleResourceQueue2TraceRemaining.store(128, std::memory_order_relaxed);

        uint32_t eventWords[5]{};
        ReadU32(command + 0x80, eventWords[0]);
        ReadU32(command + 0x84, eventWords[1]);
        ReadU32(command + 0x88, eventWords[2]);
        ReadU32(command + 0x8C, eventWords[3]);
        ReadU32(command + 0x90, eventWords[4]);

        uint32_t workState = 0, workCompleted = 0, workArray = 0;
        uint32_t workAux = 0, workCount = 0, taskNode = 0, taskDestination = 0;
        uint32_t destination0 = 0, destination1 = 0;
        if (workManager) {
            ReadU32(static_cast<uintptr_t>(workManager) + 0x04, workState);
            ReadU32(static_cast<uintptr_t>(workManager) + 0x08, workCompleted);
            ReadU32(static_cast<uintptr_t>(workManager) + 0x18, workArray);
            ReadU32(static_cast<uintptr_t>(workManager) + 0x1C, workAux);
            ReadU32(static_cast<uintptr_t>(workManager) + 0x20, workCount);
        }
        const uint32_t taskIndex = eventWords[4];
        if (workArray && taskIndex < workCount && taskIndex < 64 &&
            ReadU32(static_cast<uintptr_t>(workArray) + taskIndex * sizeof(uint32_t), taskNode) &&
            taskNode) {
            ReadU32(static_cast<uintptr_t>(taskNode) + 0x24, taskDestination);
            if (taskDestination) {
                ReadU32(taskDestination, destination0);
                ReadU32(static_cast<uintptr_t>(taskDestination) + 4, destination1);
            }
        }

        const uintptr_t ring = queueObject + 4;
        uint32_t tableBefore = 0, capacityBefore = 0, countBefore = 0;
        uint32_t readBefore = 0, writeBefore = 0;
        const bool ringBeforeRead =
            ReadU32(ring + 0x00, tableBefore) &&
            ReadU32(ring + 0x04, capacityBefore) &&
            ReadU32(ring + 0x08, countBefore) &&
            ReadU32(ring + 0x0C, readBefore) &&
            ReadU32(ring + 0x10, writeBefore);

        const char result =
            g_vehicleResourceRingAEnqueue(self, descriptor, size, ownerTag);

        uint32_t tableAfter = 0, capacityAfter = 0, countAfter = 0;
        uint32_t readAfter = 0, writeAfter = 0;
        const bool ringAfterRead =
            ReadU32(ring + 0x00, tableAfter) &&
            ReadU32(ring + 0x04, capacityAfter) &&
            ReadU32(ring + 0x08, countAfter) &&
            ReadU32(ring + 0x0C, readAfter) &&
            ReadU32(ring + 0x10, writeAfter);

        LOGF("[addon][vehicle-resource-queue2-enqueue] hit=%u queue=%08X manager=%08X qid=%u event=%08X size=%d ownerTag=%08X header={%08X,%08X} payload={key:%08X,type:%08X,slot:%08X,work:%08X,index:%08X} work={state:%u,completed:%u,aux:%u,count:%u,array:%08X,node:%08X,destination:%08X,values:{%08X,%08X}} ringRead={%u,%u} before={table:%08X,capacity:%u,count:%u,read:%u,write:%u} after={table:%08X,capacity:%u,count:%u,read:%u,write:%u} result=%d",
             hit, static_cast<uint32_t>(queueObject), manager, queueId,
             static_cast<uint32_t>(command), size, static_cast<uint32_t>(ownerTag),
             commandType, commandMarker,
             eventWords[0], eventWords[1], eventWords[2], eventWords[3],
             eventWords[4], workState, workCompleted, workAux, workCount,
             workArray, taskNode, taskDestination, destination0, destination1,
             static_cast<unsigned>(ringBeforeRead),
             static_cast<unsigned>(ringAfterRead),
             tableBefore, capacityBefore, countBefore, readBefore, writeBefore,
             tableAfter, capacityAfter, countAfter, readAfter, writeAfter,
             static_cast<int>(result));
        return result;
    }

    const bool isAddonTarget = commandHeaderRead &&
        commandType == 5 && commandMarker == 0xFFFFFFFE &&
        size == 0xD4 && commandPathRead &&
        std::strstr(commandPath, "VEH_2000000001_") != nullptr;
    if (!isAddonTarget)
        return g_vehicleResourceRingAEnqueue(self, descriptor, size, ownerTag);
    if (ReadU32(queueObject, vtable) && vtable)
        ReadU32(static_cast<uintptr_t>(vtable) + 4, method1);

    // Arm the manager-pump trace before publishing the entry, so a fast
    // consumer cannot race the trace setup.
    if (manager) {
        g_vehicleResourceQueue5TraceManager.store(
            static_cast<uintptr_t>(manager), std::memory_order_relaxed);
        g_vehicleResourceQueue5TraceRemaining.store(48, std::memory_order_relaxed);
    }

    const uintptr_t ring = queueObject + 4;
    uint32_t tableBefore = 0, capacityBefore = 0, countBefore = 0;
    uint32_t readBefore = 0, writeBefore = 0, dataBaseBefore = 0;
    uint32_t dataSizeBefore = 0, tailBefore = 0;
    const bool ringBeforeRead =
        ReadU32(ring + 0x00, tableBefore) &&
        ReadU32(ring + 0x04, capacityBefore) &&
        ReadU32(ring + 0x08, countBefore) &&
        ReadU32(ring + 0x0C, readBefore) &&
        ReadU32(ring + 0x10, writeBefore) &&
        ReadU32(ring + 0x14, dataBaseBefore) &&
        ReadU32(ring + 0x18, dataSizeBefore) &&
        ReadU32(ring + 0x1C, tailBefore);

    const uint32_t hit =
        g_vehicleResourceRingAEnqueueHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const char result =
        g_vehicleResourceRingAEnqueue(self, descriptor, size, ownerTag);

    uint32_t tableAfter = 0, capacityAfter = 0, countAfter = 0;
    uint32_t readAfter = 0, writeAfter = 0, dataBaseAfter = 0;
    uint32_t dataSizeAfter = 0, tailAfter = 0;
    const bool ringAfterRead =
        ReadU32(ring + 0x00, tableAfter) &&
        ReadU32(ring + 0x04, capacityAfter) &&
        ReadU32(ring + 0x08, countAfter) &&
        ReadU32(ring + 0x0C, readAfter) &&
        ReadU32(ring + 0x10, writeAfter) &&
        ReadU32(ring + 0x14, dataBaseAfter) &&
        ReadU32(ring + 0x18, dataSizeAfter) &&
        ReadU32(ring + 0x1C, tailAfter);

    uint32_t insertedPayload = 0;
    uint32_t insertedSize = 0;
    uint32_t words[14]{};
    bool insertedSlotRead = false;
    if (ringAfterRead && tableAfter && capacityAfter && ringBeforeRead) {
        const uint32_t slotIndex = writeBefore % capacityAfter;
        const uintptr_t slot = static_cast<uintptr_t>(tableAfter) +
            static_cast<uintptr_t>(slotIndex) * 8;
        insertedSlotRead = ReadU32(slot, insertedPayload) &&
            ReadU32(slot + 4, insertedSize);
        if (insertedPayload) {
            const size_t wordCount =
                insertedSize / 4 < 14 ? insertedSize / 4 : 14;
            for (size_t i = 0; i < wordCount; ++i)
                ReadU32(static_cast<uintptr_t>(insertedPayload) + i * 4, words[i]);
        }
    }

    LOGF("[addon][vehicle-resource-ringA-enqueue] hit=%u queue=%08X qid=%u manager=%08X vtable=%08X method1=%08X command=%08X type=%08X marker=%08X size=%d ownerTag=%08X pathRead=%u path=%s result=%d ringARead={%u,%u} before={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} after={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} attemptedSlot=%u slotRead=%u payload=%08X payloadSize=%u words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}",
         hit, static_cast<uint32_t>(queueObject), queueId, manager,
         vtable, method1, static_cast<uint32_t>(command),
         commandType, commandMarker, size, static_cast<uint32_t>(ownerTag),
         static_cast<unsigned>(commandPathRead), commandPath,
         static_cast<int>(result),
         static_cast<unsigned>(ringBeforeRead),
         static_cast<unsigned>(ringAfterRead),
         tableBefore, capacityBefore, countBefore, readBefore, writeBefore,
         dataBaseBefore, dataSizeBefore, tailBefore,
         tableAfter, capacityAfter, countAfter, readAfter, writeAfter,
         dataBaseAfter, dataSizeAfter, tailAfter,
         capacityAfter ? writeBefore % capacityAfter : 0,
         static_cast<unsigned>(insertedSlotRead), insertedPayload, insertedSize,
         words[0], words[1], words[2], words[3], words[4], words[5], words[6],
         words[7], words[8], words[9], words[10], words[11], words[12], words[13]);

    return result;
}

struct VehicleResourceQueueSnapshot {
    uint32_t queueObject = 0;
    uint32_t vtable = 0;
    uint32_t vtableMethod1 = 0;
    uint32_t dispatchGate = 0;
    uint32_t table = 0;
    uint32_t capacity = 0;
    uint32_t count = 0;
    uint32_t readIndex = 0;
    uint32_t writeIndex = 0;
    uint32_t dataBase = 0;
    uint32_t dataSize = 0;
    uint32_t tail = 0;
    bool readable = false;
    bool targetCommandFound = false;
};

VehicleResourceQueueSnapshot ReadVehicleResourceQueue3(uintptr_t manager)
{
    VehicleResourceQueueSnapshot snapshot{};

    // sub_6D06A0 stores queue index 3 at manager + 0x27384.
    ReadU32(manager + 0x27384, snapshot.queueObject);
    ReadU32(manager + 0x218A0, snapshot.dispatchGate);

    if (!snapshot.queueObject)
        return snapshot;

    ReadU32(snapshot.queueObject, snapshot.vtable);
    if (snapshot.vtable)
        ReadU32(static_cast<uintptr_t>(snapshot.vtable) + 4,
                snapshot.vtableMethod1);

    // sub_6D6CE0 enqueues through the first ring at queueObject + 4.
    const uintptr_t ring = static_cast<uintptr_t>(snapshot.queueObject) + 4;
    const bool tableRead = ReadU32(ring + 0x00, snapshot.table);
    const bool capacityRead = ReadU32(ring + 0x04, snapshot.capacity);
    const bool countRead = ReadU32(ring + 0x08, snapshot.count);
    const bool readIndexRead = ReadU32(ring + 0x0C, snapshot.readIndex);
    const bool writeIndexRead = ReadU32(ring + 0x10, snapshot.writeIndex);
    const bool dataBaseRead = ReadU32(ring + 0x14, snapshot.dataBase);
    const bool dataSizeRead = ReadU32(ring + 0x18, snapshot.dataSize);
    const bool tailRead = ReadU32(ring + 0x1C, snapshot.tail);

    snapshot.readable = tableRead && capacityRead && countRead &&
        readIndexRead && writeIndexRead && dataBaseRead && dataSizeRead && tailRead;

    if (!snapshot.readable || !snapshot.count || !snapshot.capacity ||
        !snapshot.table)
        return snapshot;

    const uint32_t sampleCount = snapshot.count < 5 ? snapshot.count : 5;
    for (uint32_t ordinal = 0; ordinal < sampleCount; ++ordinal) {
        const uint32_t index = static_cast<uint32_t>(
            (static_cast<uint64_t>(snapshot.readIndex) + ordinal) %
            snapshot.capacity);
        const uintptr_t slot = static_cast<uintptr_t>(snapshot.table) +
            static_cast<uintptr_t>(index) * 8;

        uint32_t payload = 0;
        uint32_t payloadSize = 0;
        if (!ReadU32(slot, payload) || !ReadU32(slot + 4, payloadSize) ||
            !payload || payloadSize < 24 || payloadSize > 256)
            continue;

        uint32_t words[14]{};
        const size_t wordCount = payloadSize / 4 < 14 ? payloadSize / 4 : 14;
        for (size_t i = 0; i < wordCount; ++i)
            ReadU32(static_cast<uintptr_t>(payload) + i * 4, words[i]);

        // This is the type-10, 56-byte command observed for VEH_2000000001_HI.
        if (payloadSize == 56 && words[0] == 10 && words[2] == 4 &&
            words[4] == 0x6B3D8137 && words[5] == 0x80000000) {
            snapshot.targetCommandFound = true;
            LOGF("[addon][vehicle-resource-queue3-item] queue=%08X ordinal=%u index=%u payload=%08X size=%u words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}",
                 snapshot.queueObject, ordinal, index, payload, payloadSize,
                 words[0], words[1], words[2], words[3], words[4], words[5],
                 words[6], words[7], words[8], words[9], words[10], words[11],
                 words[12], words[13]);
        }
    }

    return snapshot;
}

VehicleResourceQueueSnapshot ReadVehicleResourceQueue4(uintptr_t manager)
{
    VehicleResourceQueueSnapshot snapshot{};

    // Queue index 4 is stored next to queue index 3 in the manager table.
    ReadU32(manager + 0x27388, snapshot.queueObject);
    ReadU32(manager + 0x218A0, snapshot.dispatchGate);

    if (!snapshot.queueObject)
        return snapshot;

    ReadU32(snapshot.queueObject, snapshot.vtable);
    if (snapshot.vtable)
        ReadU32(static_cast<uintptr_t>(snapshot.vtable) + 4,
                snapshot.vtableMethod1);

    // All manager queues use the same ring header at queueObject + 4.
    const uintptr_t ring = static_cast<uintptr_t>(snapshot.queueObject) + 4;
    const bool tableRead = ReadU32(ring + 0x00, snapshot.table);
    const bool capacityRead = ReadU32(ring + 0x04, snapshot.capacity);
    const bool countRead = ReadU32(ring + 0x08, snapshot.count);
    const bool readIndexRead = ReadU32(ring + 0x0C, snapshot.readIndex);
    const bool writeIndexRead = ReadU32(ring + 0x10, snapshot.writeIndex);
    const bool dataBaseRead = ReadU32(ring + 0x14, snapshot.dataBase);
    const bool dataSizeRead = ReadU32(ring + 0x18, snapshot.dataSize);
    const bool tailRead = ReadU32(ring + 0x1C, snapshot.tail);

    snapshot.readable = tableRead && capacityRead && countRead &&
        readIndexRead && writeIndexRead && dataBaseRead && dataSizeRead && tailRead;
    return snapshot;
}

struct VehicleResourceQueue6Snapshot {
    uint32_t queueObject = 0;
    uint32_t vtable = 0;
    uint32_t method1 = 0;
    uint32_t queueId = 0;
    uint32_t ownerManager = 0;
    uint32_t state120 = 0;
    uint32_t field124 = 0;
    uint32_t field128 = 0;
    uint32_t field12C = 0;
    uint32_t field130 = 0;
    uint32_t field134 = 0;
    uint32_t field138 = 0;
    uint32_t table = 0;
    uint32_t capacity = 0;
    uint32_t count = 0;
    uint32_t readIndex = 0;
    uint32_t writeIndex = 0;
    uint32_t dataBase = 0;
    uint32_t dataSize = 0;
    uint32_t tail = 0;
    bool readable = false;
    uint32_t ringBTable=0, ringBCapacity=0, ringBCount=0, ringBRead=0, ringBWrite=0;
    uint32_t ringBPayload=0, ringBPayloadSize=0, ringBWords[10]{};
    bool ringBReadable=false;
};

VehicleResourceQueue6Snapshot ReadVehicleResourceQueue6(uintptr_t manager)
{
    VehicleResourceQueue6Snapshot snapshot{};
    ReadU32(manager + 0x27390, snapshot.queueObject);
    if (!snapshot.queueObject)
        return snapshot;

    const uintptr_t queue = static_cast<uintptr_t>(snapshot.queueObject);
    ReadU32(queue, snapshot.vtable);
    if (snapshot.vtable)
        ReadU32(static_cast<uintptr_t>(snapshot.vtable) + 4, snapshot.method1);
    ReadU32(queue + 0x44, snapshot.queueId);
    ReadU32(queue + 0x48, snapshot.ownerManager);
    ReadU32(queue + 0x120, snapshot.state120);
    ReadU32(queue + 0x124, snapshot.field124);
    ReadU32(queue + 0x128, snapshot.field128);
    ReadU32(queue + 0x12C, snapshot.field12C);
    ReadU32(queue + 0x130, snapshot.field130);
    ReadU32(queue + 0x134, snapshot.field134);
    ReadU32(queue + 0x138, snapshot.field138);

    const uintptr_t ring = queue + 4;
    const bool tableRead = ReadU32(ring + 0x00, snapshot.table);
    const bool capacityRead = ReadU32(ring + 0x04, snapshot.capacity);
    const bool countRead = ReadU32(ring + 0x08, snapshot.count);
    const bool readRead = ReadU32(ring + 0x0C, snapshot.readIndex);
    const bool writeRead = ReadU32(ring + 0x10, snapshot.writeIndex);
    const bool dataBaseRead = ReadU32(ring + 0x14, snapshot.dataBase);
    const bool dataSizeRead = ReadU32(ring + 0x18, snapshot.dataSize);
    const bool tailRead = ReadU32(ring + 0x1C, snapshot.tail);
    snapshot.readable = tableRead && capacityRead && countRead && readRead &&
        writeRead && dataBaseRead && dataSizeRead && tailRead;

    const uintptr_t ringB=queue+0x24;
    const bool bt=ReadU32(ringB,snapshot.ringBTable);
    const bool bc=ReadU32(ringB+4,snapshot.ringBCapacity);
    const bool bn=ReadU32(ringB+8,snapshot.ringBCount);
    const bool br=ReadU32(ringB+0x0C,snapshot.ringBRead);
    const bool bw=ReadU32(ringB+0x10,snapshot.ringBWrite);
    snapshot.ringBReadable=bt&&bc&&bn&&br&&bw;
    if(snapshot.ringBReadable&&snapshot.ringBCount&&snapshot.ringBCapacity&&snapshot.ringBTable) {
        const uintptr_t slot=static_cast<uintptr_t>(snapshot.ringBTable)+
            static_cast<uintptr_t>(snapshot.ringBRead%snapshot.ringBCapacity)*8;
        if(ReadU32(slot,snapshot.ringBPayload)&&
           ReadU32(slot+4,snapshot.ringBPayloadSize)&&snapshot.ringBPayload&&
           snapshot.ringBPayloadSize>=8&&snapshot.ringBPayloadSize<=64) {
            const size_t n=snapshot.ringBPayloadSize/4<10?
                snapshot.ringBPayloadSize/4:10;
            for(size_t i=0;i<n;++i)
                ReadU32(static_cast<uintptr_t>(snapshot.ringBPayload)+i*4,
                        snapshot.ringBWords[i]);
        }
    }
    return snapshot;
}

void LogVehicleResourceQueue6Snapshot(
    const char* phase, uint32_t hit, uintptr_t manager,
    uintptr_t targetManager, bool traceArmed,
    const VehicleResourceQueue6Snapshot& snapshot)
{
    LOGF("[addon][vehicle-resource-queue6-pump] phase=%s hit=%u manager=%08X targetManager=%08X managerMatch=%u traceArmed=%u queue=%08X qid=%u owner=%08X vtable=%08X method1=%08X readable=%u ringA={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} ringB={readable:%u table:%08X cap:%u count:%u read:%u write:%u payload:%08X size:%u words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}} state={%08X,%08X,%08X,%08X,%08X,%08X,%08X}",
         phase, hit, static_cast<uint32_t>(manager),
         static_cast<uint32_t>(targetManager),
         static_cast<unsigned>(targetManager == manager),
         static_cast<unsigned>(traceArmed), snapshot.queueObject,
         snapshot.queueId, snapshot.ownerManager, snapshot.vtable,
         snapshot.method1, static_cast<unsigned>(snapshot.readable),
         snapshot.table, snapshot.capacity, snapshot.count,
         snapshot.readIndex, snapshot.writeIndex, snapshot.dataBase,
         snapshot.dataSize, snapshot.tail,
         static_cast<unsigned>(snapshot.ringBReadable),snapshot.ringBTable,
         snapshot.ringBCapacity,snapshot.ringBCount,snapshot.ringBRead,
         snapshot.ringBWrite,snapshot.ringBPayload,snapshot.ringBPayloadSize,
         snapshot.ringBWords[0],snapshot.ringBWords[1],snapshot.ringBWords[2],
         snapshot.ringBWords[3],snapshot.ringBWords[4],snapshot.ringBWords[5],
         snapshot.ringBWords[6],snapshot.ringBWords[7],snapshot.ringBWords[8],
         snapshot.ringBWords[9],snapshot.state120,snapshot.field124,
         snapshot.field128,snapshot.field12C,snapshot.field130,
         snapshot.field134,snapshot.field138);
}

struct VehicleResourceQueue7Snapshot {
    uint32_t queueObject=0,vtable=0,method1=0,queueId=0,ownerManager=0;
    uint32_t state120=0,field124=0,field128=0,field12C=0,field130=0,field134=0,field138=0;
    uint32_t aTable=0,aCapacity=0,aCount=0,aRead=0,aWrite=0,aPayload=0,aPayloadSize=0,aWords[10]{};
    uint32_t bTable=0,bCapacity=0,bCount=0,bRead=0,bWrite=0,bPayload=0,bPayloadSize=0,bWords[10]{};
    bool aReadable=false,bReadable=false;
};

VehicleResourceQueue7Snapshot ReadVehicleResourceQueue7(uintptr_t manager)
{
    VehicleResourceQueue7Snapshot s{};
    ReadU32(manager+0x27394,s.queueObject);
    if(!s.queueObject) return s;
    const uintptr_t q=static_cast<uintptr_t>(s.queueObject);
    ReadU32(q,s.vtable);
    if(s.vtable) ReadU32(static_cast<uintptr_t>(s.vtable)+4,s.method1);
    ReadU32(q+0x44,s.queueId); ReadU32(q+0x48,s.ownerManager);
    ReadU32(q+0x120,s.state120); ReadU32(q+0x124,s.field124);
    ReadU32(q+0x128,s.field128); ReadU32(q+0x12C,s.field12C);
    ReadU32(q+0x130,s.field130); ReadU32(q+0x134,s.field134);
    ReadU32(q+0x138,s.field138);
    const auto readRing=[](uintptr_t ring,uint32_t& table,uint32_t& cap,
        uint32_t& count,uint32_t& rd,uint32_t& wr,uint32_t& payload,
        uint32_t& payloadSize,uint32_t* words,bool& readable) {
        const bool t=ReadU32(ring,table),c=ReadU32(ring+4,cap);
        const bool n=ReadU32(ring+8,count),r=ReadU32(ring+0x0C,rd);
        const bool w=ReadU32(ring+0x10,wr);
        readable=t&&c&&n&&r&&w;
        if(readable&&count&&cap&&table) {
            const uintptr_t slot=static_cast<uintptr_t>(table)+
                static_cast<uintptr_t>(rd%cap)*8;
            if(ReadU32(slot,payload)&&ReadU32(slot+4,payloadSize)&&
               payload&&payloadSize>=8&&payloadSize<=64) {
                const size_t nw=payloadSize/4<10?payloadSize/4:10;
                for(size_t i=0;i<nw;++i)
                    ReadU32(static_cast<uintptr_t>(payload)+i*4,words[i]);
            }
        }
    };
    readRing(q+4,s.aTable,s.aCapacity,s.aCount,s.aRead,s.aWrite,
             s.aPayload,s.aPayloadSize,s.aWords,s.aReadable);
    readRing(q+0x24,s.bTable,s.bCapacity,s.bCount,s.bRead,s.bWrite,
             s.bPayload,s.bPayloadSize,s.bWords,s.bReadable);
    return s;
}

void LogVehicleResourceQueue7Snapshot(const char* phase,uint32_t hit,
    uintptr_t manager,const VehicleResourceQueue7Snapshot& s)
{
    LOGF("[addon][vehicle-resource-queue7-pump] phase=%s hit=%u manager=%08X queue=%08X qid=%u owner=%08X vtable=%08X method1=%08X state={%08X,%08X,%08X,%08X,%08X,%08X,%08X} ringA={readable:%u table:%08X cap:%u count:%u read:%u write:%u payload:%08X size:%u words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}} ringB={readable:%u table:%08X cap:%u count:%u read:%u write:%u payload:%08X size:%u words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}}",
        phase,hit,static_cast<uint32_t>(manager),s.queueObject,s.queueId,
        s.ownerManager,s.vtable,s.method1,s.state120,s.field124,s.field128,
        s.field12C,s.field130,s.field134,s.field138,
        static_cast<unsigned>(s.aReadable),s.aTable,s.aCapacity,s.aCount,
        s.aRead,s.aWrite,s.aPayload,s.aPayloadSize,
        s.aWords[0],s.aWords[1],s.aWords[2],s.aWords[3],s.aWords[4],
        s.aWords[5],s.aWords[6],s.aWords[7],s.aWords[8],s.aWords[9],
        static_cast<unsigned>(s.bReadable),s.bTable,s.bCapacity,s.bCount,
        s.bRead,s.bWrite,s.bPayload,s.bPayloadSize,
        s.bWords[0],s.bWords[1],s.bWords[2],s.bWords[3],s.bWords[4],
        s.bWords[5],s.bWords[6],s.bWords[7],s.bWords[8],s.bWords[9]);
}

struct VehicleResourceQueue1Snapshot {
    uint32_t queueObject = 0;
    uint32_t vtable = 0;
    uint32_t vtableMethod1 = 0;
    uint32_t queueId = 0;
    uint32_t ownerManager = 0;
    uint32_t ringACapacity = 0;
    uint32_t ringACount = 0;
    uint32_t ringAReadIndex = 0;
    uint32_t ringAWriteIndex = 0;
    uint32_t ringBCapacity = 0;
    uint32_t ringBCount = 0;
    uint32_t ringBReadIndex = 0;
    uint32_t ringBWriteIndex = 0;
    uint32_t state120 = 0;
    uint32_t index124 = 0;
    uint32_t offset128 = 0;
    uint32_t descriptor12C = 0;
    uint32_t total130 = 0;
    uint32_t stream134 = 0;
    uint32_t streamFlags138 = 0;
    uint32_t worker180 = 0;
    bool ringAReadable = false;
    bool ringBReadable = false;
};

VehicleResourceQueue1Snapshot ReadVehicleResourceQueue1(uintptr_t manager)
{
    VehicleResourceQueue1Snapshot snapshot{};

    // sub_6D06A0 stores queue index 1 at manager + 0x2737C.
    ReadU32(manager + 0x2737C, snapshot.queueObject);
    if (!snapshot.queueObject)
        return snapshot;

    ReadU32(snapshot.queueObject, snapshot.vtable);
    if (snapshot.vtable)
        ReadU32(static_cast<uintptr_t>(snapshot.vtable) + 4,
                snapshot.vtableMethod1);
    ReadU32(static_cast<uintptr_t>(snapshot.queueObject) + 0x44,
            snapshot.queueId);
    ReadU32(static_cast<uintptr_t>(snapshot.queueObject) + 0x48,
            snapshot.ownerManager);

    const auto readRing = [](uintptr_t ring, uint32_t& capacity,
                             uint32_t& count, uint32_t& readIndex,
                             uint32_t& writeIndex) {
        uint32_t table = 0;
        const bool tableRead = ReadU32(ring, table);
        const bool capacityRead = ReadU32(ring + 4, capacity);
        const bool countRead = ReadU32(ring + 8, count);
        const bool readRead = ReadU32(ring + 0x0C, readIndex);
        const bool writeRead = ReadU32(ring + 0x10, writeIndex);
        return tableRead && capacityRead && countRead && readRead && writeRead;
    };

    const uintptr_t queue = static_cast<uintptr_t>(snapshot.queueObject);
    snapshot.ringAReadable = readRing(
        queue + 4, snapshot.ringACapacity, snapshot.ringACount,
        snapshot.ringAReadIndex, snapshot.ringAWriteIndex);
    snapshot.ringBReadable = readRing(
        queue + 0x24, snapshot.ringBCapacity, snapshot.ringBCount,
        snapshot.ringBReadIndex, snapshot.ringBWriteIndex);

    // sub_6DD000 reads these stream/task fields from the queue-1 object.
    ReadU32(queue + 0x120, snapshot.state120);
    ReadU32(queue + 0x124, snapshot.index124);
    ReadU32(queue + 0x128, snapshot.offset128);
    ReadU32(queue + 0x12C, snapshot.descriptor12C);
    ReadU32(queue + 0x130, snapshot.total130);
    ReadU32(queue + 0x134, snapshot.stream134);
    ReadU32(queue + 0x138, snapshot.streamFlags138);
    ReadU32(queue + 0x180, snapshot.worker180);

    return snapshot;
}

void LogVehicleResourceQueue1Snapshot(
    const char* phase, const VehicleResourceQueue1Snapshot& snapshot)
{
    LOGF("[addon][vehicle-resource-queue1] phase=%s queue=%08X qid=%u owner=%08X vtable=%08X method1=%08X ringA={readable:%u capacity:%u count:%u read:%u write:%u} ringB={readable:%u capacity:%u count:%u read:%u write:%u} stream={state120:%08X index124:%08X offset128:%08X descriptor12C:%08X total130:%08X stream134:%08X flags138:%08X worker180:%08X}",
         phase, snapshot.queueObject, snapshot.queueId, snapshot.ownerManager,
         snapshot.vtable, snapshot.vtableMethod1,
         static_cast<unsigned>(snapshot.ringAReadable),
         snapshot.ringACapacity, snapshot.ringACount,
         snapshot.ringAReadIndex, snapshot.ringAWriteIndex,
         static_cast<unsigned>(snapshot.ringBReadable),
         snapshot.ringBCapacity, snapshot.ringBCount,
         snapshot.ringBReadIndex, snapshot.ringBWriteIndex,
         snapshot.state120, snapshot.index124, snapshot.offset128,
         snapshot.descriptor12C, snapshot.total130, snapshot.stream134,
         snapshot.streamFlags138, snapshot.worker180);
}

void LogVehicleResourceQueue3ConsumeSnapshot(
    const char* phase, uint32_t hit, uintptr_t self, uintptr_t manager,
    uintptr_t targetManager, uint32_t state, uint32_t activeDescriptor,
    uint32_t pendingCommands, uint32_t progressF8, uint32_t progress114,
    uint32_t progress118, const uint32_t* descriptorWords,
    const VehicleResourceQueueSnapshot& queue3,
    const VehicleResourceQueueSnapshot& queue4)
{
    LOGF("[addon][vehicle-resource-queue3-consume] phase=%s hit=%u self=%08X manager=%08X targetManager=%08X managerMatch=%u state=%u activeDescriptor=%08X pendingCommands=%u progress={%08X,%08X,%08X} descriptor={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} q3={queue:%08X count:%u read:%u write:%u method1:%08X} q4={queue:%08X count:%u read:%u write:%u method1:%08X}",
         phase, hit, static_cast<uint32_t>(self),
         static_cast<uint32_t>(manager), static_cast<uint32_t>(targetManager),
         static_cast<unsigned>(manager == targetManager), state,
         activeDescriptor, pendingCommands,
         progressF8, progress114, progress118,
         descriptorWords[0], descriptorWords[1], descriptorWords[2],
         descriptorWords[3], descriptorWords[4], descriptorWords[5],
         descriptorWords[6], descriptorWords[7], descriptorWords[8],
         descriptorWords[9], descriptorWords[10], descriptorWords[11],
         descriptorWords[12], descriptorWords[13],
         queue3.queueObject, queue3.count, queue3.readIndex,
         queue3.writeIndex, queue3.vtableMethod1,
         queue4.queueObject, queue4.count, queue4.readIndex,
         queue4.writeIndex, queue4.vtableMethod1);
}

uint32_t __fastcall HookedVehicleResourceDescriptorLookup(
    void* self, void*, uint32_t key)
{
    if (!g_vehicleResourceDescriptorLookup)
        return 0;

    if (!g_traceAddonResourceDescriptorLookup)
        return g_vehicleResourceDescriptorLookup(self, key);

    const uint32_t result = g_vehicleResourceDescriptorLookup(self, key);
    const uint32_t hit =
        g_vehicleResourceDescriptorLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 256) {
        const uintptr_t table = reinterpret_cast<uintptr_t>(self);
        uint32_t count = 0;
        uint32_t pairs = 0;
        uint32_t resultKey = 0;
        const bool countRead = ReadU32(table + 4, count);
        const bool pairsRead = ReadU32(table + 8, pairs);
        const uintptr_t descriptor = static_cast<uintptr_t>(result);
        const bool resultKeyRead =
            result && descriptor <= std::numeric_limits<uintptr_t>::max() - 0x24 &&
            ReadU32(descriptor + 0x24, resultKey);
        const uintptr_t caller =
            reinterpret_cast<uintptr_t>(_ReturnAddress());

        LOGF("[addon][vehicle-resource-descriptor-lookup] hit=%u manager=%08X key=%08X result=%08X table={self:%08X,count:%u,pairs:%08X,reads:%u%u} resultKey={%08X,read:%u} caller=%08X",
             hit, static_cast<uint32_t>(g_traceAddonResourceDescriptorManager),
             key, result, static_cast<uint32_t>(table), count, pairs,
             static_cast<unsigned>(countRead), static_cast<unsigned>(pairsRead),
             resultKey, static_cast<unsigned>(resultKeyRead),
             static_cast<uint32_t>(caller));
    }
    return result;
}

char __fastcall HookedVehicleResourceBundleParse(void* self, void*)
{
    if (!g_vehicleResourceBundleParse)
        return 0;

    if (!g_traceAddonResourceDescriptorLookup)
        return g_vehicleResourceBundleParse(self);

    const char result = g_vehicleResourceBundleParse(self);
    const uint32_t hit =
        g_vehicleResourceBundleParseHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 8) {
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        uint32_t bundle = 0;
        uint32_t groupCount = 0;
        uint32_t entryCount = 0;
        uint32_t inputRecords = 0;
        uint32_t slotIndexMap = 0;
        const bool bundleRead = ReadU32(object + 0x12C, bundle);
        const bool groupRead = bundleRead && bundle &&
            ReadU32(static_cast<uintptr_t>(bundle) + 8, groupCount);
        const bool entryRead = bundleRead && bundle &&
            ReadU32(static_cast<uintptr_t>(bundle) + 0x24, entryCount);
        const bool inputRecordsRead = bundleRead && bundle &&
            ReadU32(static_cast<uintptr_t>(bundle) + 0x0C, inputRecords);
        const bool slotIndexMapRead = ReadU32(object + 0x2F4, slotIndexMap);

        LOGF("[addon][vehicle-resource-bundle-parse] hit=%u manager=%08X result=%u bundle=%08X readable={bundle:%u,groups:%u,entries:%u,inputRecords:%u,slotMap:%u} groupCount=%u entryCount=%u inputRecords=%08X slotIndexMap=%08X",
             hit, static_cast<uint32_t>(g_traceAddonResourceDescriptorManager),
             static_cast<unsigned>(static_cast<uint8_t>(result)), bundle,
             static_cast<unsigned>(bundleRead), static_cast<unsigned>(groupRead),
             static_cast<unsigned>(entryRead), static_cast<unsigned>(inputRecordsRead),
             static_cast<unsigned>(slotIndexMapRead), groupCount, entryCount,
             inputRecords, slotIndexMap);
    }
    return result;
}

int __fastcall HookedVehicleResourceRecordInsert(
    void* self, void*, const uint32_t* input, uint32_t* outputRecord,
    int recordIndex, int mode)
{
    if (!g_vehicleResourceRecordInsert)
        return 2;

    if (!g_traceAddonResourceDescriptorLookup)
        return g_vehicleResourceRecordInsert(self, input, outputRecord, recordIndex, mode);

    const uintptr_t context = reinterpret_cast<uintptr_t>(self);
    uint32_t recordsBase = 0;
    uint32_t activeBytes = 0;
    uint32_t referenceCounts = 0;
    uint32_t resourceCounts = 0;
    const bool recordsBaseRead = ReadU32(context + 0x140, recordsBase);
    const bool activeBytesRead = ReadU32(context + 0x148, activeBytes);
    const bool referenceCountsRead = ReadU32(context + 0x150, referenceCounts);
    const bool resourceCountsRead = ReadU32(context + 0x160, resourceCounts);

    uint32_t resourceKey = 0;
    uint32_t resourceType = 0;
    uint32_t sourceDescriptor = 0;
    uint32_t sourceTail = 0;
    const bool inputReadable = input &&
        ReadableRange(reinterpret_cast<uintptr_t>(input), 13 * sizeof(uint32_t));
    if (inputReadable) {
        // sub_6D17F0 copies input[0]/input[1] into the slot record and inserts
        // this exact (key, resource type) pair into the map at context + 0x198.
        resourceKey = input[0];
        resourceType = input[1];
        sourceDescriptor = input[11];
        sourceTail = input[12];
    }

    const int result =
        g_vehicleResourceRecordInsert(self, input, outputRecord, recordIndex, mode);

    uint32_t outputPointer = 0;
    const bool outputPointerRead = outputRecord &&
        ReadU32(reinterpret_cast<uintptr_t>(outputRecord), outputPointer);

    uint32_t storedDescriptor = 0;
    uint32_t storedTail = 0;
    uint32_t handle28 = 0;
    uint32_t handle2C = 0;
    uint32_t handle30 = 0;
    uint32_t handle34 = 0;
    uint8_t active = 0;
    uint16_t referenceCount = 0;
    uint32_t resourceCount = 0;
    bool recordReadable = false;
    bool recordFieldsRead = false;
    bool activeRead = false;
    bool referenceCountRead = false;
    bool resourceCountRead = false;
    uintptr_t record = 0;

    if (recordIndex >= 0 && recordIndex < 4096 && recordsBase) {
        const uintptr_t offset = static_cast<uintptr_t>(recordIndex) * 72;
        if (static_cast<uintptr_t>(recordsBase) <=
            std::numeric_limits<uintptr_t>::max() - offset) {
            record = static_cast<uintptr_t>(recordsBase) + offset;
            recordReadable = ReadableRange(record, 0x40);
            if (recordReadable) {
                const bool r0 = ReadU32(record + 0x28, handle28);
                const bool r1 = ReadU32(record + 0x2C, handle2C);
                const bool r2 = ReadU32(record + 0x30, handle30);
                const bool r3 = ReadU32(record + 0x34, handle34);
                const bool r4 = ReadU32(record + 0x38, storedDescriptor);
                const bool r5 = ReadU32(record + 0x3C, storedTail);
                recordFieldsRead = r0 && r1 && r2 && r3 && r4 && r5;
            }
        }
        activeRead = activeBytes &&
            ReadU8(static_cast<uintptr_t>(activeBytes) +
                   static_cast<uintptr_t>(recordIndex), active);
        referenceCountRead = referenceCounts &&
            ReadU16(static_cast<uintptr_t>(referenceCounts) +
                    static_cast<uintptr_t>(recordIndex) * 2, referenceCount);
        resourceCountRead = resourceCounts &&
            ReadU32(static_cast<uintptr_t>(resourceCounts) +
                    static_cast<uintptr_t>(recordIndex) * 4, resourceCount);
    }

    const uint32_t hit =
        g_vehicleResourceRecordInsertHits.fetch_add(1, std::memory_order_relaxed) + 1;
    // The first pass captured only 512 records overall. Keep those samples,
    // but continue tracing every type-0 insertion: queue 2's remaining miss
    // uses key 6D718E48 with resourceType 0 and slot 10.
    if (hit <= 512 || resourceType == 0 || resourceKey == 0x6D718E48u) {
        LOGF("[addon][vehicle-resource-record-insert] hit=%u manager=%08X context=%08X index=%d mode=%d result=%d input=%08X inputRead=%u key=%08X resourceType=%08X sourceDescriptor=%08X sourceTail=%08X arrays={records:%08X,active:%08X,refs:%08X,resourceCounts:%08X} arrayReads={%u,%u,%u,%u} record=%08X recordReadable=%u stored={descriptor38:%08X,tail3C:%08X,handles:{%08X,%08X,%08X,%08X}} fieldReads=%u active={%u,read:%u} refs={%u,read:%u} resourceCount={%u,read:%u} output={%08X,read:%u}",
             hit, static_cast<uint32_t>(g_traceAddonResourceDescriptorManager),
             static_cast<uint32_t>(context), recordIndex, mode, result,
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(input)),
             static_cast<unsigned>(inputReadable), resourceKey, resourceType,
             sourceDescriptor, sourceTail,
             recordsBase, activeBytes, referenceCounts, resourceCounts,
             static_cast<unsigned>(recordsBaseRead), static_cast<unsigned>(activeBytesRead),
             static_cast<unsigned>(referenceCountsRead), static_cast<unsigned>(resourceCountsRead),
             static_cast<uint32_t>(record), static_cast<unsigned>(recordReadable),
             storedDescriptor, storedTail, handle28, handle2C, handle30, handle34,
             static_cast<unsigned>(recordFieldsRead), active,
             static_cast<unsigned>(activeRead), referenceCount,
             static_cast<unsigned>(referenceCountRead), resourceCount,
             static_cast<unsigned>(resourceCountRead), outputPointer,
             static_cast<unsigned>(outputPointerRead));
    }
    return result;
}

int __fastcall HookedVehicleResourceSlotResolve(
    void* self, void*, int inputList, int outputList,
    uint32_t count, char cleanup)
{
    if (!g_vehicleResourceSlotResolve)
        return 0;

    if (!g_traceAddonResourceDescriptorLookup)
        return g_vehicleResourceSlotResolve(self, inputList, outputList, count, cleanup);

    const int result =
        g_vehicleResourceSlotResolve(self, inputList, outputList, count, cleanup);
    const uint32_t hit =
        g_vehicleResourceSlotResolveHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        const uintptr_t inputs = static_cast<uintptr_t>(static_cast<uint32_t>(inputList));
        const uintptr_t outputs = static_cast<uintptr_t>(static_cast<uint32_t>(outputList));
        uint32_t in0[3]{}, in1[3]{}, in2[3]{}, in3[3]{};
        uint32_t out0 = 0, out1 = 0, out2 = 0, out3 = 0;
        uint16_t out0Index = 0, out1Index = 0, out2Index = 0, out3Index = 0;
        if (count > 0) {
            ReadU32(inputs, in0[0]); ReadU32(inputs + 4, in0[1]); ReadU32(inputs + 8, in0[2]);
            ReadU32(outputs, out0); ReadU16(outputs + 4, out0Index);
        }
        if (count > 1) {
            ReadU32(inputs + 12, in1[0]); ReadU32(inputs + 16, in1[1]); ReadU32(inputs + 20, in1[2]);
            ReadU32(outputs + 8, out1); ReadU16(outputs + 12, out1Index);
        }
        if (count > 2) {
            ReadU32(inputs + 24, in2[0]); ReadU32(inputs + 28, in2[1]); ReadU32(inputs + 32, in2[2]);
            ReadU32(outputs + 16, out2); ReadU16(outputs + 20, out2Index);
        }
        if (count > 3) {
            ReadU32(inputs + 36, in3[0]); ReadU32(inputs + 40, in3[1]); ReadU32(inputs + 44, in3[2]);
            ReadU32(outputs + 24, out3); ReadU16(outputs + 28, out3Index);
        }
        LOGF("[addon][vehicle-resource-slot-resolve] hit=%u manager=%08X self=%08X input=%08X output=%08X count=%u cleanup=%u result=%d requests={{%08X,%08X,%08X},{%08X,%08X,%08X},{%08X,%08X,%08X},{%08X,%08X,%08X}} outputs={{%08X,%04X},{%08X,%04X},{%08X,%04X},{%08X,%04X}}",
             hit, static_cast<uint32_t>(g_traceAddonResourceDescriptorManager),
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             static_cast<uint32_t>(inputs), static_cast<uint32_t>(outputs),
             count, static_cast<unsigned>(static_cast<uint8_t>(cleanup)), result,
             in0[0], in0[1], in0[2], in1[0], in1[1], in1[2],
             in2[0], in2[1], in2[2], in3[0], in3[1], in3[2],
             out0, out0Index, out1, out1Index, out2, out2Index, out3, out3Index);
    }
    return result;
}

struct VehicleResourceQueue2EventSnapshot {
    uint32_t message = 0;
    uint32_t size = 0;
    uint32_t type = 0;
    uint32_t marker = 0;
    uint32_t key = 0;
    uint32_t resourceType = 0;
    uint32_t slot = 0;
    uint32_t workManager = 0;
    uint32_t taskIndex = 0;
    uint32_t workState = 0;
    uint32_t workCompleted = 0;
    uint32_t workArray = 0;
    uint32_t workAux = 0;
    uint32_t workCount = 0;
    uint32_t taskNode = 0;
    uint32_t taskDestination = 0;
    uint32_t destination0 = 0;
    uint32_t destination1 = 0;
    uint32_t workVtable = 0;
    uint32_t workMethod0 = 0;
    uint32_t workObserver = 0;
    uint32_t workObserverVtable = 0;
    uint32_t workObserverMethod0 = 0;
    bool readable = false;
};

struct VehicleResourceQueue2Snapshot {
    uint32_t queueObject = 0;
    uint32_t vtable = 0;
    uint32_t queueId = 0;
    uint32_t ownerManager = 0;
    uint32_t ringTable = 0;
    uint32_t ringCapacity = 0;
    uint32_t ringCount = 0;
    uint32_t ringRead = 0;
    uint32_t ringWrite = 0;
    uint32_t ringDataBase = 0;
    uint32_t ringDataSize = 0;
    uint32_t ringTail = 0;
    uint32_t eventsRead = 0;
    VehicleResourceQueue2EventSnapshot events[8]{};
};

VehicleResourceQueue2Snapshot ReadVehicleResourceQueue2Snapshot(uintptr_t queueObject)
{
    VehicleResourceQueue2Snapshot s{};
    s.queueObject = static_cast<uint32_t>(queueObject);
    ReadU32(queueObject, s.vtable);
    ReadU32(queueObject + 0x44, s.queueId);
    ReadU32(queueObject + 0x48, s.ownerManager);

    const uintptr_t ring = queueObject + 4;
    const bool ringReadable =
        ReadU32(ring + 0x00, s.ringTable) &&
        ReadU32(ring + 0x04, s.ringCapacity) &&
        ReadU32(ring + 0x08, s.ringCount) &&
        ReadU32(ring + 0x0C, s.ringRead) &&
        ReadU32(ring + 0x10, s.ringWrite) &&
        ReadU32(ring + 0x14, s.ringDataBase) &&
        ReadU32(ring + 0x18, s.ringDataSize) &&
        ReadU32(ring + 0x1C, s.ringTail);
    if (!ringReadable || !s.ringTable || !s.ringCapacity)
        return s;

    const uint32_t count = s.ringCount < 8 ? s.ringCount : 8;
    for (uint32_t i = 0; i < count; ++i) {
        VehicleResourceQueue2EventSnapshot& e = s.events[i];
        const uint32_t slotIndex = (s.ringRead + i) % s.ringCapacity;
        const uintptr_t entry = static_cast<uintptr_t>(s.ringTable) +
            static_cast<uintptr_t>(slotIndex) * 8;
        if (!ReadU32(entry, e.message) || !ReadU32(entry + 4, e.size) ||
            !e.message || e.size < 0x94 ||
            !ReadableRange(static_cast<uintptr_t>(e.message), 0x94))
            continue;

        const uintptr_t message = static_cast<uintptr_t>(e.message);
        const bool headerRead =
            ReadU32(message, e.type) && ReadU32(message + 4, e.marker);
        const bool payloadRead =
            ReadU32(message + 0x80, e.key) &&
            ReadU32(message + 0x84, e.resourceType) &&
            ReadU32(message + 0x88, e.slot) &&
            ReadU32(message + 0x8C, e.workManager) &&
            ReadU32(message + 0x90, e.taskIndex);
        e.readable = headerRead && payloadRead;
        if (!e.readable)
            continue;

        if (!e.workManager)
            continue;

        const uintptr_t work = static_cast<uintptr_t>(e.workManager);
        ReadU32(work, e.workVtable);
        if (e.workVtable)
            ReadU32(static_cast<uintptr_t>(e.workVtable), e.workMethod0);
        ReadU32(work + 0x0C, e.workObserver);
        if (e.workObserver) {
            ReadU32(static_cast<uintptr_t>(e.workObserver), e.workObserverVtable);
            if (e.workObserverVtable)
                ReadU32(static_cast<uintptr_t>(e.workObserverVtable),
                        e.workObserverMethod0);
        }
        ReadU32(work + 0x04, e.workState);
        ReadU32(work + 0x08, e.workCompleted);
        ReadU32(work + 0x18, e.workArray);
        ReadU32(work + 0x1C, e.workAux);
        ReadU32(work + 0x20, e.workCount);
        if (e.workArray && e.taskIndex < e.workCount && e.taskIndex < 64 &&
            ReadU32(static_cast<uintptr_t>(e.workArray) + e.taskIndex * 4,
                    e.taskNode) && e.taskNode) {
            ReadU32(static_cast<uintptr_t>(e.taskNode) + 0x24,
                    e.taskDestination);
            if (e.taskDestination) {
                ReadU32(e.taskDestination, e.destination0);
                ReadU32(static_cast<uintptr_t>(e.taskDestination) + 4,
                        e.destination1);
            }
        }
        ++s.eventsRead;
    }
    return s;
}

void LogVehicleResourceQueue2Snapshot(
    const char* phase, uint32_t hit, const VehicleResourceQueue2Snapshot& s)
{
    LOGF("[addon][vehicle-resource-queue2-consume] phase=%s hit=%u queue=%08X qid=%u owner=%08X vtable=%08X ring={table:%08X,capacity:%u,count:%u,read:%u,write:%u,dataBase:%08X,dataSize:%u,tail:%08X} eventsRead=%u",
         phase, hit, s.queueObject, s.queueId, s.ownerManager, s.vtable,
         s.ringTable, s.ringCapacity, s.ringCount, s.ringRead, s.ringWrite,
         s.ringDataBase, s.ringDataSize, s.ringTail, s.eventsRead);
    for (uint32_t i = 0; i < s.eventsRead; ++i) {
        const VehicleResourceQueue2EventSnapshot& e = s.events[i];
        LOGF("[addon][vehicle-resource-queue2-event] phase=%s hit=%u index=%u message=%08X size=%u header={%08X,%08X} payload={key:%08X,type:%08X,slot:%08X,work:%08X,task:%08X} work={state:%u,completed:%u,aux:%u,count:%u,array:%08X,node:%08X,destination:%08X,values:{%08X,%08X}} callback={vtable:%08X,method:%08X,observer:%08X,observerVtable:%08X,observerMethod:%08X} ",
             phase, hit, i, e.message, e.size, e.type, e.marker,
             e.key, e.resourceType, e.slot, e.workManager, e.taskIndex,
             e.workState, e.workCompleted, e.workAux, e.workCount,
             e.workArray, e.taskNode, e.taskDestination,
             e.destination0, e.destination1, e.workVtable, e.workMethod0,
             e.workObserver, e.workObserverVtable, e.workObserverMethod0);
    }
}


uint32_t __cdecl HookedVehicleResourceNameHash(const char* path)
{
    if (!g_vehicleResourceNameHash)
        return 0;

    const uint32_t hash = g_vehicleResourceNameHash(path);
    if (hash == 0x6D718E48u) {
        char pathCopy[121]{};
        bool pathReadable = path != nullptr;
        if (pathReadable) {
            const uintptr_t address = reinterpret_cast<uintptr_t>(path);
            for (size_t i = 0; i + 1 < sizeof(pathCopy); ++i) {
                uint8_t ch = 0;
                if (!ReadU8(address + i, ch)) {
                    pathReadable = false;
                    break;
                }
                pathCopy[i] = static_cast<char>(ch);
                if (!ch)
                    break;
            }
            pathCopy[sizeof(pathCopy) - 1] = '\\0';
        }
        const uint32_t hit =
            g_vehicleResourceNameHashHits.fetch_add(1, std::memory_order_relaxed) + 1;
        LOGF("[addon][vehicle-resource-name-hash] hit=%u hash=%08X pathReadable=%u path=\"%s\"",
             hit, hash, pathReadable ? 1u : 0u, pathCopy);
    }
    return hash;
}

int __fastcall HookedVehicleResourceQueue2KeyLookup(
    void* self, void* edx, uint32_t key, uint32_t resourceType,
    uint32_t* outContext, char allowInactive, uint8_t mask,
    int* resourceIndex)
{
    (void)edx;
    if (!g_vehicleResourceQueue2KeyLookup)
        return 0;

    const int primaryResult = g_vehicleResourceQueue2KeyLookup(
        self, key, resourceType, outContext, allowInactive, mask, resourceIndex);
    int result = primaryResult;
    uint32_t lookupKey = key;
    bool donorFallbackTried = false;

    // The test ADDON reuses the donor's original model bundle. Its resource
    // records therefore remain keyed by the donor vehicle ID, while the
    // queue-2 work items correctly carry the new ADDON ID. Retry only inside
    // the targeted ADDON queue-2 consumer, and only when the ADDON-key lookup
    // misses; ordinary game lookups are left untouched.
    if (!result && g_traceAddonQueue2ResourceLookup &&
        key == kAddonTestVehicleId) {
        donorFallbackTried = true;
        lookupKey = kDonorVehicleId;
        result = g_vehicleResourceQueue2KeyLookup(
            self, lookupKey, resourceType, outContext, allowInactive, mask,
            resourceIndex);
    }

    if (g_traceAddonQueue2ResourceLookup) {
        const uint32_t hit =
            g_vehicleResourceQueue2KeyLookupHits.fetch_add(
                1, std::memory_order_relaxed) + 1;
        uint32_t resolvedContext = 0;
        uint32_t resolvedIndex = 0xFFFFFFFF;
        const bool contextRead = outContext &&
            ReadU32(reinterpret_cast<uintptr_t>(outContext), resolvedContext);
        const bool indexRead = resourceIndex &&
            ReadU32(reinterpret_cast<uintptr_t>(resourceIndex), resolvedIndex);
        LOGF("[addon][vehicle-resource-queue2-key-lookup] hit=%u slotContext=%08X key=%08X lookupKey=%08X type=%08X donorFallbackTried=%u primaryResult=%08X allowInactive=%u mask=%02X outPtr=%08X out={%08X,read:%u} indexPtr=%08X index={%08X,read:%u} result=%08X",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             key, lookupKey, resourceType,
             donorFallbackTried ? 1u : 0u,
             static_cast<uint32_t>(primaryResult),
             static_cast<unsigned>(static_cast<uint8_t>(allowInactive)),
             static_cast<unsigned>(mask),
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(outContext)),
             resolvedContext, contextRead ? 1u : 0u,
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(resourceIndex)),
             resolvedIndex, indexRead ? 1u : 0u,
             static_cast<uint32_t>(result));
    }
    return result;
}

void LogVehicleResourceQueue2Results(
    uint32_t hit, const VehicleResourceQueue2Snapshot& before)
{
    for (uint32_t i = 0; i < before.eventsRead; ++i) {
        const VehicleResourceQueue2EventSnapshot& e = before.events[i];
        if (!e.readable || !e.workManager)
            continue;

        const uintptr_t work = static_cast<uintptr_t>(e.workManager);
        uint32_t state = 0, completed = 0, aux = 0, count = 0, array = 0;
        uint32_t node = 0, destination = 0, value0 = 0, value1 = 0;
        uint32_t observer = 0, vtable = 0, method0 = 0;
        uint32_t observerState14 = 0, observerState60 = 0;
        uint32_t observerList64 = 0, observerList6C = 0, observerList70 = 0;
        uint8_t observerFlag7C = 0;
        uint32_t observerWorkState = 0, observerWorkCompleted = 0;
        uint32_t observerWorkHead = 0, observerWorkArray = 0;
        uint32_t observerWorkAux = 0, observerWorkCount = 0;
        ReadU32(work + 0x04, state);
        ReadU32(work + 0x08, completed);
        ReadU32(work + 0x1C, aux);
        ReadU32(work + 0x20, count);
        ReadU32(work + 0x18, array);
        ReadU32(work + 0x0C, observer);
        if (array && e.taskIndex < count && e.taskIndex < 64 &&
            ReadU32(static_cast<uintptr_t>(array) + e.taskIndex * 4, node) &&
            node)
            ReadU32(static_cast<uintptr_t>(node) + 0x24, destination);
        if (!destination)
            destination = e.taskDestination;
        const bool valuesRead = destination &&
            ReadU32(static_cast<uintptr_t>(destination), value0) &&
            ReadU32(static_cast<uintptr_t>(destination) + 4, value1);
        if (observer) {
            const uintptr_t observerObject = static_cast<uintptr_t>(observer);
            ReadU32(observerObject, vtable);
            if (vtable)
                ReadU32(static_cast<uintptr_t>(vtable), method0);
            ReadU32(observerObject + 0x14, observerState14);
            ReadU32(observerObject + 0x60, observerState60);
            ReadU32(observerObject + 0x64, observerList64);
            ReadU32(observerObject + 0x6C, observerList6C);
            ReadU32(observerObject + 0x70, observerList70);
            ReadU8(observerObject + 0x7C, observerFlag7C);
            const uintptr_t observerWork = observerObject + 0x38;
            ReadU32(observerWork + 0x04, observerWorkState);
            ReadU32(observerWork + 0x08, observerWorkCompleted);
            ReadU32(observerWork + 0x10, observerWorkHead);
            ReadU32(observerWork + 0x18, observerWorkArray);
            ReadU32(observerWork + 0x1C, observerWorkAux);
            ReadU32(observerWork + 0x20, observerWorkCount);
        }
        LOGF("[addon][vehicle-resource-queue2-result] hit=%u task=%u key=%08X type=%08X slot=%08X work=%08X workState=%u completed=%u aux=%u count=%u node={before:%08X,after:%08X} destination={before:%08X,after:%08X} valuesBefore={%08X,%08X} valuesAfter={%08X,%08X} valuesRead=%u observer={%08X,vtable:%08X,method:%08X,state14:%u,state60:%u,list64:%08X,list6C:%08X,list70:%08X,flag7C:%u,work:{state:%u,completed:%u,head:%08X,array:%08X,aux:%08X,count:%u}}",
             hit, e.taskIndex, e.key, e.resourceType, e.slot, e.workManager,
             state, completed, aux, count, e.taskNode, node,
             e.taskDestination, destination, e.destination0, e.destination1,
             value0, value1, valuesRead ? 1u : 0u, observer, vtable, method0,
             observerState14, observerState60, observerList64,
             observerList6C, observerList70, static_cast<unsigned>(observerFlag7C),
             observerWorkState, observerWorkCompleted, observerWorkHead,
             observerWorkArray, observerWorkAux, observerWorkCount);
    }
}

int __fastcall HookedVehicleResourceQueue2Consume(void* self)
{
    if (!g_vehicleResourceQueue2Consume)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t queueId = 0;
    uint32_t managerValue = 0;
    uint32_t pending = 0;
    ReadU32(object + 0x44, queueId);
    ReadU32(object + 0x48, managerValue);
    ReadU32(object + 0x0C, pending);
    const uintptr_t manager = static_cast<uintptr_t>(managerValue);
    const uintptr_t targetManager =
        g_vehicleResourceQueue2TraceManager.load(std::memory_order_relaxed);
    const uint32_t remaining =
        g_vehicleResourceQueue2TraceRemaining.load(std::memory_order_relaxed);
    if (queueId != 2 || !manager || manager != targetManager ||
        !pending || !remaining)
        return g_vehicleResourceQueue2Consume(self);

    const uint32_t hit =
        g_vehicleResourceQueue2ConsumeHits.fetch_add(1, std::memory_order_relaxed) + 1;
    g_vehicleResourceQueue2TraceRemaining.fetch_sub(1, std::memory_order_relaxed);
    const VehicleResourceQueue2Snapshot before =
        ReadVehicleResourceQueue2Snapshot(object);
    LogVehicleResourceQueue2Snapshot("before", hit, before);

    const bool previousLookupTrace = g_traceAddonQueue2ResourceLookup;
    g_traceAddonQueue2ResourceLookup = true;
    const int result = g_vehicleResourceQueue2Consume(self);
    g_traceAddonQueue2ResourceLookup = previousLookupTrace;

    const VehicleResourceQueue2Snapshot after =
        ReadVehicleResourceQueue2Snapshot(object);
    LogVehicleResourceQueue2Snapshot("after", hit, after);
    LogVehicleResourceQueue2Results(hit, before);
    return result;
}

void __fastcall HookedVehicleResourceQueue3Consume(void* self, void* edx)
{
    if (!g_vehicleResourceQueue3Consume)
        return;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t managerValue = 0;
    ReadU32(object + 0x48, managerValue);
    const uintptr_t manager = static_cast<uintptr_t>(managerValue);
    const uintptr_t targetManager =
        g_vehicleResourceQueue3TraceManager.load(std::memory_order_relaxed);
    const bool traceArmed =
        g_vehicleResourceQueue3TraceRemaining.load(std::memory_order_relaxed) != 0;
    const bool traceThisCall =
        traceArmed && targetManager != 0 && manager == targetManager;
    if (!traceThisCall) {
        g_vehicleResourceQueue3Consume(self);
        return;
    }

    const uint32_t hit =
        g_vehicleResourceQueue3ConsumeHits.fetch_add(1, std::memory_order_relaxed) + 1;

    if (traceThisCall) {
        uint32_t state = 0;
        uint32_t activeDescriptor = 0;
        uint32_t pendingCommands = 0;
        uint32_t progressF8 = 0;
        uint32_t progress114 = 0;
        uint32_t progress118 = 0;
        uint32_t words[14]{};
        ReadU32(object + 0x128, state);
        ReadU32(object + 0x12C, activeDescriptor);
        ReadU32(object + 0x2FC, pendingCommands);
        ReadU32(object + 0x0F8, progressF8);
        ReadU32(object + 0x114, progress114);
        ReadU32(object + 0x118, progress118);
        if (activeDescriptor) {
            for (size_t i = 0; i < 14; ++i)
                ReadU32(static_cast<uintptr_t>(activeDescriptor) + i * 4, words[i]);
        }
        const VehicleResourceQueueSnapshot queue3 = ReadVehicleResourceQueue3(manager);
        const VehicleResourceQueueSnapshot queue4 = ReadVehicleResourceQueue4(manager);
        const VehicleResourceQueue1Snapshot queue1 = ReadVehicleResourceQueue1(manager);
        LogVehicleResourceQueue1Snapshot("before-q3-consume", queue1);
        LogVehicleResourceQueue3ConsumeSnapshot(
            "before", hit, object, manager, targetManager, state,
            activeDescriptor, pendingCommands, progressF8, progress114,
            progress118, words, queue3, queue4);
    }

    const bool previousDescriptorLookupTrace =
        g_traceAddonResourceDescriptorLookup;
    const uintptr_t previousDescriptorLookupManager =
        g_traceAddonResourceDescriptorManager;
    g_traceAddonResourceDescriptorLookup = traceThisCall;
    g_traceAddonResourceDescriptorManager = traceThisCall ? manager : 0;
    g_vehicleResourceQueue3Consume(self);
    g_traceAddonResourceDescriptorManager = previousDescriptorLookupManager;
    g_traceAddonResourceDescriptorLookup = previousDescriptorLookupTrace;

    if (traceThisCall) {
        uint32_t state = 0;
        uint32_t activeDescriptor = 0;
        uint32_t pendingCommands = 0;
        uint32_t progressF8 = 0;
        uint32_t progress114 = 0;
        uint32_t progress118 = 0;
        uint32_t words[14]{};
        ReadU32(object + 0x128, state);
        ReadU32(object + 0x12C, activeDescriptor);
        ReadU32(object + 0x2FC, pendingCommands);
        ReadU32(object + 0x0F8, progressF8);
        ReadU32(object + 0x114, progress114);
        ReadU32(object + 0x118, progress118);
        if (activeDescriptor) {
            for (size_t i = 0; i < 14; ++i)
                ReadU32(static_cast<uintptr_t>(activeDescriptor) + i * 4, words[i]);
        }
        const VehicleResourceQueueSnapshot queue3 = ReadVehicleResourceQueue3(manager);
        const VehicleResourceQueueSnapshot queue4 = ReadVehicleResourceQueue4(manager);
        const VehicleResourceQueue1Snapshot queue1 = ReadVehicleResourceQueue1(manager);
        LogVehicleResourceQueue1Snapshot("after-q3-consume", queue1);
        LogVehicleResourceQueue3ConsumeSnapshot(
            "after", hit, object, manager, targetManager, state,
            activeDescriptor, pendingCommands, progressF8, progress114,
            progress118, words, queue3, queue4);
    }
}

void LogVehicleResourceQueue3Snapshot(
    const char* phase, uint32_t hit, uintptr_t manager,
    uintptr_t targetManager, bool traceArmed,
    const VehicleResourceQueueSnapshot& snapshot, int updateFlag,
    char allowDrain)
{
    LOGF("[addon][vehicle-resource-queue3-pump] phase=%s hit=%u manager=%p targetManager=%08X managerMatch=%u traceArmed=%u updateFlag=%d allowDrain=%u gate218A0=%u queue=%08X vtable=%08X method1=%08X readable=%u ringA={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} targetCommand=%u",
         phase, hit, reinterpret_cast<void*>(manager),
         static_cast<uint32_t>(targetManager),
         static_cast<unsigned>(targetManager == manager),
         static_cast<unsigned>(traceArmed), updateFlag,
         static_cast<unsigned>(static_cast<uint8_t>(allowDrain)),
         snapshot.dispatchGate, snapshot.queueObject, snapshot.vtable,
         snapshot.vtableMethod1, static_cast<unsigned>(snapshot.readable),
         snapshot.table, snapshot.capacity, snapshot.count, snapshot.readIndex,
         snapshot.writeIndex, snapshot.dataBase, snapshot.dataSize, snapshot.tail,
         static_cast<unsigned>(snapshot.targetCommandFound));
}

char __fastcall HookedVehicleResourceFollowupEnqueue(
    void* self, void* edx, void* descriptor, int size, int ownerTag)
{
    if (!g_vehicleResourceFollowupEnqueue)
        return 0;

    const uintptr_t queueObject = reinterpret_cast<uintptr_t>(self);
    const uintptr_t command = reinterpret_cast<uintptr_t>(descriptor);
    uint32_t commandType = 0;
    uint32_t commandMarker = 0;
    const bool commandReadable = descriptor &&
        ReadU32(command, commandType) &&
        ReadU32(command + 4, commandMarker);

    // Queue 3 emits its 24-byte type-11 parser follow-up (source queue id 3).
    // Queue 5's two workers emit type 7 / 9 completion follow-ups (source queue id 5)
    // to the manager's reserved destination slot -2 through this same ring-B helper.
    const bool isQueue3Type11 =
        commandReadable && size == 0x18 && ownerTag == 3 &&
        commandType == 11 && commandMarker == 0xFFFFFFFE;
    const bool isQueue5WorkerFollowup =
        commandReadable && commandMarker == 0xFFFFFFFE && ownerTag == 5 &&
        ((commandType == 7 && size == 0x10) ||
         (commandType == 9 && size == 0x08));
    if (!isQueue3Type11 && !isQueue5WorkerFollowup) {
        return g_vehicleResourceFollowupEnqueue(self, edx, descriptor, size, ownerTag);
    }

    uint32_t queueId = 0;
    uint32_t manager = 0;
    uint32_t vtable = 0;
    uint32_t method1 = 0;
    ReadU32(queueObject + 0x44, queueId);
    ReadU32(queueObject + 0x48, manager);
    ReadU32(queueObject, vtable);
    if (vtable)
        ReadU32(static_cast<uintptr_t>(vtable) + 4, method1);

    // sub_6D6DF0 enqueues through the secondary ring at queueObject + 0x24.
    const uintptr_t ring = queueObject + 0x24;
    uint32_t tableBefore = 0;
    uint32_t capacityBefore = 0;
    uint32_t countBefore = 0;
    uint32_t readBefore = 0;
    uint32_t writeBefore = 0;
    uint32_t dataBaseBefore = 0;
    uint32_t dataSizeBefore = 0;
    uint32_t tailBefore = 0;
    ReadU32(ring + 0x00, tableBefore);
    ReadU32(ring + 0x04, capacityBefore);
    ReadU32(ring + 0x08, countBefore);
    ReadU32(ring + 0x0C, readBefore);
    ReadU32(ring + 0x10, writeBefore);
    ReadU32(ring + 0x14, dataBaseBefore);
    ReadU32(ring + 0x18, dataSizeBefore);
    ReadU32(ring + 0x1C, tailBefore);

    uint32_t words[6]{};
    for (size_t i = 0; i < 6; ++i)
        ReadU32(command + i * 4, words[i]);

    const uint32_t hit =
        g_vehicleResourceFollowupEnqueueHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const char result =
        g_vehicleResourceFollowupEnqueue(self, edx, descriptor, size, ownerTag);

    uint32_t tableAfter = 0;
    uint32_t capacityAfter = 0;
    uint32_t countAfter = 0;
    uint32_t readAfter = 0;
    uint32_t writeAfter = 0;
    uint32_t dataBaseAfter = 0;
    uint32_t dataSizeAfter = 0;
    uint32_t tailAfter = 0;
    ReadU32(ring + 0x00, tableAfter);
    ReadU32(ring + 0x04, capacityAfter);
    ReadU32(ring + 0x08, countAfter);
    ReadU32(ring + 0x0C, readAfter);
    ReadU32(ring + 0x10, writeAfter);
    ReadU32(ring + 0x14, dataBaseAfter);
    ReadU32(ring + 0x18, dataSizeAfter);
    ReadU32(ring + 0x1C, tailAfter);

    uint32_t insertedPayload = 0;
    uint32_t insertedSize = 0;
    uint32_t insertedType = 0;
    uint32_t insertedMarker = 0;
    bool insertedSlotRead = false;
    if (tableAfter && capacityAfter) {
        const uint32_t slotIndex = writeBefore % capacityAfter;
        const uintptr_t slot = static_cast<uintptr_t>(tableAfter) +
            static_cast<uintptr_t>(slotIndex) * 8;
        insertedSlotRead = ReadU32(slot, insertedPayload) &&
            ReadU32(slot + 4, insertedSize);
        if (insertedPayload) {
            ReadU32(insertedPayload, insertedType);
            ReadU32(static_cast<uintptr_t>(insertedPayload) + 4, insertedMarker);
        }
    }

    if (isQueue5WorkerFollowup) {
        LOGF("[addon][vehicle-resource-worker-ringB-enqueue] hit=%u destinationQueue=%08X destinationQid=%d destinationOwner=%08X vtable=%08X method1=%08X sourceQueueId=%d descriptor=%08X type=%u marker=%08X size=%d words={%08X,%08X,%08X,%08X,%08X,%08X} result=%d ringB-before={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} ringB-after={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} attemptedSlot=%u slotRead=%u payload=%08X payloadSize=%u copiedWords={%08X,%08X}",
             hit, static_cast<uint32_t>(queueObject), static_cast<int32_t>(queueId),
             manager, vtable, method1, ownerTag, static_cast<uint32_t>(command),
             commandType, commandMarker, size,
             words[0], words[1], words[2], words[3], words[4], words[5],
             static_cast<int>(result),
             tableBefore, capacityBefore, countBefore, readBefore, writeBefore,
             dataBaseBefore, dataSizeBefore, tailBefore,
             tableAfter, capacityAfter, countAfter, readAfter, writeAfter,
             dataBaseAfter, dataSizeAfter, tailAfter,
             capacityAfter ? writeBefore % capacityAfter : 0,
             static_cast<unsigned>(insertedSlotRead), insertedPayload, insertedSize,
             insertedType, insertedMarker);
    } else {
        LOGF("[addon][vehicle-resource-followup-enqueue] hit=%u queue=%08X manager=%08X queueId=%u vtable=%08X method1=%08X sourceQueueId=%d descriptor=%08X size=%d words={%08X,%08X,%08X,%08X,%08X,%08X} result=%d ringB-before={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} ringB-after={table:%08X capacity:%u count:%u read:%u write:%u dataBase:%08X dataSize:%u tail:%08X} attemptedSlot=%u slotRead=%u payload=%08X payloadSize=%u copiedWords={%08X,%08X}",
             hit, static_cast<uint32_t>(queueObject), manager, queueId,
             vtable, method1, ownerTag, static_cast<uint32_t>(command), size,
             words[0], words[1], words[2], words[3], words[4], words[5],
             static_cast<int>(result),
             tableBefore, capacityBefore, countBefore, readBefore, writeBefore,
             dataBaseBefore, dataSizeBefore, tailBefore,
             tableAfter, capacityAfter, countAfter, readAfter, writeAfter,
             dataBaseAfter, dataSizeAfter, tailAfter,
             capacityAfter ? writeBefore % capacityAfter : 0,
             static_cast<unsigned>(insertedSlotRead), insertedPayload, insertedSize,
             insertedType, insertedMarker);
    }

    return result;
}


void LogVehicleResourceQueue5Snapshot(const char* phase, uintptr_t manager)
{
    uint32_t queueObject = 0;
    uint32_t queueId = 0;
    uint32_t ownerManager = 0;
    uint32_t vtable = 0;
    uint32_t method1 = 0;
    if (!ReadU32(manager + 0x2738C, queueObject) || !queueObject) {
        LOGF("[addon][vehicle-resource-queue5] phase=%s manager=%08X queueReadable=0",
             phase, static_cast<uint32_t>(manager));
        return;
    }

    ReadU32(static_cast<uintptr_t>(queueObject) + 0x44, queueId);
    ReadU32(static_cast<uintptr_t>(queueObject) + 0x48, ownerManager);
    if (ReadU32(queueObject, vtable) && vtable)
        ReadU32(static_cast<uintptr_t>(vtable) + 4, method1);

    const uintptr_t ringA = static_cast<uintptr_t>(queueObject) + 4;
    const uintptr_t ringB = static_cast<uintptr_t>(queueObject) + 0x24;
    uint32_t tableA = 0, capacityA = 0, countA = 0;
    uint32_t readA = 0, writeA = 0;
    uint32_t tableB = 0, capacityB = 0, countB = 0;
    uint32_t readB = 0, writeB = 0;
    const bool ringARead =
        ReadU32(ringA + 0x00, tableA) &&
        ReadU32(ringA + 0x04, capacityA) &&
        ReadU32(ringA + 0x08, countA) &&
        ReadU32(ringA + 0x0C, readA) &&
        ReadU32(ringA + 0x10, writeA);
    const bool ringBRead =
        ReadU32(ringB + 0x00, tableB) &&
        ReadU32(ringB + 0x04, capacityB) &&
        ReadU32(ringB + 0x08, countB) &&
        ReadU32(ringB + 0x0C, readB) &&
        ReadU32(ringB + 0x10, writeB);

    uint32_t payload = 0;
    uint32_t payloadSize = 0;
    uint32_t words[12]{};
    bool itemRead = false;
    if (ringARead && countA && capacityA && tableA) {
        const uint32_t index = readA % capacityA;
        const uintptr_t slot = static_cast<uintptr_t>(tableA) +
            static_cast<uintptr_t>(index) * 8;
        itemRead = ReadU32(slot, payload) && ReadU32(slot + 4, payloadSize);
        if (itemRead && payload) {
            const size_t wordCount = payloadSize / 4 < 12 ? payloadSize / 4 : 12;
            for (size_t i = 0; i < wordCount; ++i)
                ReadU32(static_cast<uintptr_t>(payload) + i * 4, words[i]);
        }
    }

    LOGF("[addon][vehicle-resource-queue5] phase=%s manager=%08X queue=%08X qid=%u owner=%08X vtable=%08X method1=%08X ringA={readable:%u capacity:%u count:%u read:%u write:%u} ringB={readable:%u capacity:%u count:%u read:%u write:%u} head={read:%u slotRead:%u payload:%08X size:%u words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}}",
         phase, static_cast<uint32_t>(manager), queueObject, queueId,
         ownerManager, vtable, method1,
         static_cast<unsigned>(ringARead), capacityA, countA, readA, writeA,
         static_cast<unsigned>(ringBRead), capacityB, countB, readB, writeB,
         ringARead && capacityA ? readA % capacityA : 0,
         static_cast<unsigned>(itemRead), payload, payloadSize,
         words[0], words[1], words[2], words[3], words[4], words[5],
         words[6], words[7], words[8], words[9], words[10], words[11]);

    // sub_6DD830 maintains two worker records beginning at queue+0x128,
    // separated by 0xDE0. sub_6DBB20 reads state +4, destination queue id +8,
    // completion status +0xDC8, and emits the output-field address +0xDD0.
    uint32_t workerSelector = 0;
    const bool selectorRead = ReadU32(static_cast<uintptr_t>(queueObject) + 0x53A8,
                                      workerSelector);
    uint32_t workerIndex[2]{};
    uint32_t workerState[2]{};
    uint32_t workerRoute[2]{};
    uint32_t workerStatus[2]{};
    uint32_t workerOutputValue[2]{};
    bool workerReads[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        const uintptr_t slot = static_cast<uintptr_t>(queueObject) +
            static_cast<uintptr_t>(i) * 0xDE0;
        workerReads[i] =
            ReadU32(slot + 0x128, workerIndex[i]) &&
            ReadU32(slot + 0x12C, workerState[i]) &&
            ReadU32(slot + 0x130, workerRoute[i]) &&
            ReadU32(slot + 0xEF0, workerStatus[i]) &&
            ReadU32(slot + 0xEF8, workerOutputValue[i]);
    }
    LOGF("[addon][vehicle-resource-queue5-workers] phase=%s queue=%08X selector=%u selectorRead=%u slot0={read:%u index:%u state:%u route:%d status:%u outputValue:%08X outputField:%08X} slot1={read:%u index:%u state:%u route:%d status:%u outputValue:%08X outputField:%08X}",
         phase, queueObject, workerSelector, static_cast<unsigned>(selectorRead),
         static_cast<unsigned>(workerReads[0]), workerIndex[0], workerState[0],
         static_cast<int32_t>(workerRoute[0]), workerStatus[0], workerOutputValue[0],
         queueObject + 0xEF8,
         static_cast<unsigned>(workerReads[1]), workerIndex[1], workerState[1],
         static_cast<int32_t>(workerRoute[1]), workerStatus[1], workerOutputValue[1],
         queueObject + 0x1CD8);

    // sub_6DBB20 routes worker follow-ups using *(worker+2), an index into
    // the owning manager's eight-entry queue table at manager+0x27378.
    for (uint32_t i = 0; i < 2; ++i) {
        const int32_t route = static_cast<int32_t>(workerRoute[i]);
        uint32_t destinationQueue = 0;
        bool destinationRead = false;
        uint32_t destinationId = 0;
        uint32_t destinationOwner = 0;
        uint32_t destinationVtable = 0;
        uint32_t destinationMethod1 = 0;
        uint32_t ringBTable = 0;
        uint32_t ringBCapacity = 0;
        uint32_t ringBCount = 0;
        uint32_t ringBRead = 0;
        uint32_t ringBWrite = 0;
        if (workerReads[i] && route >= 0 && route < 8) {
            destinationRead = ReadU32(manager + 0x27378 +
                                      static_cast<uintptr_t>(route) * 4,
                                      destinationQueue);
            if (destinationRead && destinationQueue) {
                ReadU32(static_cast<uintptr_t>(destinationQueue) + 0x44, destinationId);
                ReadU32(static_cast<uintptr_t>(destinationQueue) + 0x48, destinationOwner);
                if (ReadU32(destinationQueue, destinationVtable) && destinationVtable)
                    ReadU32(static_cast<uintptr_t>(destinationVtable) + 4,
                            destinationMethod1);
                const uintptr_t ringB = static_cast<uintptr_t>(destinationQueue) + 0x24;
                ReadU32(ringB + 0x00, ringBTable);
                ReadU32(ringB + 0x04, ringBCapacity);
                ReadU32(ringB + 0x08, ringBCount);
                ReadU32(ringB + 0x0C, ringBRead);
                ReadU32(ringB + 0x10, ringBWrite);
            }
        }
        LOGF("[addon][vehicle-resource-worker-route] phase=%s sourceQueue=%08X worker=%u route=%d managerSlotRead=%u destinationQueue=%08X destinationQid=%u destinationOwner=%08X vtable=%08X method1=%08X ringB={table:%08X capacity:%u count:%u read:%u write:%u}",
             phase, queueObject, i, route, static_cast<unsigned>(destinationRead),
             destinationQueue, destinationId, destinationOwner,
             destinationVtable, destinationMethod1, ringBTable, ringBCapacity,
             ringBCount, ringBRead, ringBWrite);
    }
}
// Lightweight ADDON-only wrapper for the manager's per-frame queue pump.
// sub_6DB980 (queue 7 completion) reaches sub_6D99D0 -> sub_6D5520 ->
// sub_6D19C0. Enable the existing component-resolver trace only while the
// manager armed by the ADDON queue-3 command is being pumped.
void __fastcall HookedVehicleResourceQueuePumpAddonTrace(
    void* self, void* edx, int updateFlag, char allowDrain)
{
    if (!g_vehicleResourceQueuePump)
        return;

    const uintptr_t manager = reinterpret_cast<uintptr_t>(self);
    const uintptr_t targetManager =
        g_vehicleResourceQueue3TraceManager.load(std::memory_order_relaxed);
    if (!manager || manager != targetManager) {
        g_vehicleResourceQueuePump(self, updateFlag, allowDrain);
        return;
    }

    uint32_t remaining =
        g_vehicleResourceQueuePumpAddonTraceRemaining.load(std::memory_order_relaxed);
    bool traceThisCall = false;
    while (remaining != 0) {
        if (g_vehicleResourceQueuePumpAddonTraceRemaining.compare_exchange_weak(
                remaining, remaining - 1, std::memory_order_relaxed)) {
            traceThisCall = true;
            break;
        }
    }

    if (!traceThisCall) {
        g_vehicleResourceQueuePump(self, updateFlag, allowDrain);
        return;
    }

    const uint32_t hit =
        g_vehicleResourceQueuePumpAddonTraceHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const VehicleResourceQueue7Snapshot before = ReadVehicleResourceQueue7(manager);
    const uint32_t resolverBefore =
        g_vehicleResourceRecordResolveHits.load(std::memory_order_relaxed);
    const uint32_t resolverSuccessBefore =
        g_vehicleResourceRecordResolveSuccesses.load(std::memory_order_relaxed);
    const uint32_t resolverFailureBefore =
        g_vehicleResourceRecordResolveFailures.load(std::memory_order_relaxed);

    const bool previousComponentTrace = g_traceAddonResourceRecordResolve;
    g_traceAddonResourceRecordResolve = true;
    g_vehicleResourceQueuePump(self, updateFlag, allowDrain);
    g_traceAddonResourceRecordResolve = previousComponentTrace;

    const uint32_t resolverAfter =
        g_vehicleResourceRecordResolveHits.load(std::memory_order_relaxed);
    const uint32_t resolverSuccessAfter =
        g_vehicleResourceRecordResolveSuccesses.load(std::memory_order_relaxed);
    const uint32_t resolverFailureAfter =
        g_vehicleResourceRecordResolveFailures.load(std::memory_order_relaxed);
    const VehicleResourceQueue7Snapshot after = ReadVehicleResourceQueue7(manager);
    const bool queue7PendingBefore =
        (before.aReadable && before.aCount != 0) ||
        (before.bReadable && before.bCount != 0);
    const bool queue7PendingAfter =
        (after.aReadable && after.aCount != 0) ||
        (after.bReadable && after.bCount != 0);
    const uint32_t resolverDelta = resolverAfter - resolverBefore;

    // Keep idle output bounded, but retain every pump with queued work or
    // actual component-resolver activity.
    if (hit <= 12 || queue7PendingBefore || queue7PendingAfter || resolverDelta != 0) {
        LOGF("[addon][vehicle-resource-queue7-pump] hit=%u manager=%08X updateFlag=%d allowDrain=%u q7Before={queue:%08X,qid:%u,owner:%08X,method1:%08X,a:{readable:%u,count:%u,rd:%u,wr:%u},b:{readable:%u,count:%u,rd:%u,wr:%u}} q7After={queue:%08X,qid:%u,owner:%08X,method1:%08X,a:{readable:%u,count:%u,rd:%u,wr:%u},b:{readable:%u,count:%u,rd:%u,wr:%u}} componentResolve={before:%u,after:%u,delta:%u} resolveOutcome={okBefore:%u,okAfter:%u,okDelta:%u,failBefore:%u,failAfter:%u,failDelta:%u}",
             hit, static_cast<uint32_t>(manager), updateFlag,
             static_cast<unsigned>(allowDrain),
             before.queueObject, before.queueId, before.ownerManager, before.method1,
             static_cast<unsigned>(before.aReadable), before.aCount, before.aRead, before.aWrite,
             static_cast<unsigned>(before.bReadable), before.bCount, before.bRead, before.bWrite,
             after.queueObject, after.queueId, after.ownerManager, after.method1,
             static_cast<unsigned>(after.aReadable), after.aCount, after.aRead, after.aWrite,
             static_cast<unsigned>(after.bReadable), after.bCount, after.bRead, after.bWrite,
             resolverBefore, resolverAfter, resolverDelta,
              resolverSuccessBefore, resolverSuccessAfter,
              resolverSuccessAfter - resolverSuccessBefore,
              resolverFailureBefore, resolverFailureAfter,
              resolverFailureAfter - resolverFailureBefore);
    }
}

// Full queue diagnostics wrapper used only when AddonDiagnostics is enabled.
void __fastcall HookedVehicleResourceQueuePump(
    void* self, void* edx, int updateFlag, char allowDrain)
{
    if (!g_vehicleResourceQueuePump)
        return;

    const uintptr_t manager = reinterpret_cast<uintptr_t>(self);
    const uint32_t traceRemaining =
        g_vehicleResourceQueue3TraceRemaining.load(std::memory_order_relaxed);
    const bool traceArmed = traceRemaining != 0;
    const uintptr_t targetManager =
        g_vehicleResourceQueue3TraceManager.load(std::memory_order_relaxed);
    const bool traceThisManager =
        traceArmed && targetManager != 0 && manager == targetManager;

    const uintptr_t queue5TraceManager =
        g_vehicleResourceQueue5TraceManager.load(std::memory_order_relaxed);
    const bool traceQueue5 =
        manager == queue5TraceManager && queue5TraceManager != 0 &&
        g_vehicleResourceQueue5TraceRemaining.load(std::memory_order_relaxed) != 0;
    const uintptr_t queue6TraceManager =
        g_vehicleResourceQueue6TraceManager.load(std::memory_order_relaxed);
    const bool traceQueue6 =
        manager == queue6TraceManager && queue6TraceManager != 0 &&
        g_vehicleResourceQueue6TraceRemaining.load(std::memory_order_relaxed) != 0;
    const uintptr_t queue7TraceManager =
        g_vehicleResourceQueue7TraceManager.load(std::memory_order_relaxed);
    const bool traceQueue7 =
        manager == queue7TraceManager && queue7TraceManager != 0 &&
        g_vehicleResourceQueue7TraceRemaining.load(std::memory_order_relaxed) != 0;

    if (!traceThisManager && !traceQueue5 && !traceQueue6 && !traceQueue7) {
        g_vehicleResourceQueuePump(self, updateFlag, allowDrain);
        return;
    }

    const VehicleResourceQueueSnapshot before = ReadVehicleResourceQueue3(manager);
    const VehicleResourceQueue6Snapshot beforeQueue6 = ReadVehicleResourceQueue6(manager);
    const VehicleResourceQueue7Snapshot beforeQueue7 = ReadVehicleResourceQueue7(manager);
    const uint32_t hit =
        g_vehicleResourceQueuePumpHits.fetch_add(1, std::memory_order_relaxed) + 1;

    if (traceQueue5)
        LogVehicleResourceQueue5Snapshot("before-manager-pump", manager);

    if (traceQueue6)
        LogVehicleResourceQueue6Snapshot(
            "before-manager-pump", hit, manager, queue6TraceManager, true,
            beforeQueue6);

    if (traceQueue7)
        LogVehicleResourceQueue7Snapshot("before-manager-pump", hit, manager, beforeQueue7);

    const bool logThisCall = traceThisManager || before.targetCommandFound ||
        (before.readable && before.count != 0) || traceQueue6 || traceQueue7 ||
        (beforeQueue6.readable && beforeQueue6.count != 0) ||
        (beforeQueue7.aReadable && beforeQueue7.aCount != 0) ||
        (beforeQueue7.bReadable && beforeQueue7.bCount != 0);
    if (logThisCall && (traceThisManager || hit <= 256))
        LogVehicleResourceQueue3Snapshot(
            "before", hit, manager, targetManager, traceArmed,
            before, updateFlag, allowDrain);

    // Queue 7's sub_6DB980 path calls sub_6D99D0, which can resolve
    // bundle components outside the main sub_6DC1F0 state-machine hook.
    // Reuse the existing thread-local resolver trace only while the targeted
    // addon queue-7 completion is being pumped.
    const bool previousComponentTrace = g_traceAddonResourceRecordResolve;
    if (traceQueue7)
        g_traceAddonResourceRecordResolve = true;

    g_vehicleResourceQueuePump(self, updateFlag, allowDrain);

    g_traceAddonResourceRecordResolve = previousComponentTrace;

    if (traceQueue5) {
        LogVehicleResourceQueue5Snapshot("after-manager-pump", manager);
        uint32_t remaining =
            g_vehicleResourceQueue5TraceRemaining.load(std::memory_order_relaxed);
        while (remaining != 0 &&
               !g_vehicleResourceQueue5TraceRemaining.compare_exchange_weak(
                   remaining, remaining - 1, std::memory_order_relaxed)) {
        }
    }

    if (traceQueue6) {
        const VehicleResourceQueue6Snapshot afterQueue6 =
            ReadVehicleResourceQueue6(manager);
        LogVehicleResourceQueue6Snapshot(
            "after-manager-pump", hit, manager, queue6TraceManager, true,
            afterQueue6);
        uint32_t remaining =
            g_vehicleResourceQueue6TraceRemaining.load(std::memory_order_relaxed);
        while (remaining != 0 &&
               !g_vehicleResourceQueue6TraceRemaining.compare_exchange_weak(
                   remaining, remaining - 1, std::memory_order_relaxed)) {
        }
    }

    if (traceQueue7) {
        const VehicleResourceQueue7Snapshot afterQueue7 = ReadVehicleResourceQueue7(manager);
        LogVehicleResourceQueue7Snapshot("after-manager-pump", hit, manager, afterQueue7);
        uint32_t remaining =
            g_vehicleResourceQueue7TraceRemaining.load(std::memory_order_relaxed);
        while (remaining != 0 &&
               !g_vehicleResourceQueue7TraceRemaining.compare_exchange_weak(
                   remaining, remaining - 1, std::memory_order_relaxed)) {
        }
    }

    if (logThisCall && (traceThisManager || traceQueue6 || traceQueue7 || hit <= 256)) {
        const VehicleResourceQueueSnapshot after = ReadVehicleResourceQueue3(manager);
        LogVehicleResourceQueue3Snapshot(
            "after", hit, manager, targetManager, traceArmed,
            after, updateFlag, allowDrain);
    }

    if (traceThisManager) {
        uint32_t remaining =
            g_vehicleResourceQueue3TraceRemaining.load(std::memory_order_relaxed);
        while (remaining != 0 &&
               !g_vehicleResourceQueue3TraceRemaining.compare_exchange_weak(
                   remaining, remaining - 1, std::memory_order_relaxed)) {
        }
    }
}

int __fastcall HookedVehicleResourceLookup(
    void* self, void* edx, char mode, uint32_t* outValue)
{
    if (!g_vehicleResourceLookup)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    char path[160]{};
    bool pathReadable = false;
    CopyVehicleResourcePath(object, mode, path, pathReadable);

    uint32_t outBefore = 0;
    uint32_t outAfter = 0;
    const bool outReadBefore = outValue &&
        ReadU32(reinterpret_cast<uintptr_t>(outValue), outBefore);

    uint32_t sequenceLow = 0;
    uint32_t sequenceHigh = 0;
    uint32_t keyLow = 0;
    uint32_t keyHigh = 0;
    uint32_t resourceIndex = 0;
    uint32_t state = 0;
    uint32_t lookupTable = 0;
    uint32_t lookupFlags = 0;
    uint32_t lookupCallback = 0;
    uint32_t lookupContext = 0;
    uint32_t lookupTableFirst = 0;
    const uintptr_t lookupTableOffset = mode ? 0x33C : 0x22C;
    const uintptr_t lookupFlagsOffset = mode ? 0x348 : 0x234;
    const uintptr_t lookupCallbackOffset = mode ? 0x34C : 0x238;
    const uintptr_t lookupContextOffset = mode ? 0x350 : 0x23C;
    const bool sequenceLowRead = ReadU32(object + 0x378, sequenceLow);
    const bool sequenceHighRead = ReadU32(object + 0x37C, sequenceHigh);
    const bool keyLowRead = ReadU32(object + 0x3A8, keyLow);
    const bool keyHighRead = ReadU32(object + 0x3AC, keyHigh);
    const bool resourceIndexRead = ReadU32(object + 0x3B0, resourceIndex);
    const bool stateRead = ReadU32(object + 0x120, state);
    const bool lookupTableRead = ReadU32(object + lookupTableOffset, lookupTable);
    const bool lookupFlagsRead = ReadU32(object + lookupFlagsOffset, lookupFlags);
    const bool lookupCallbackRead = ReadU32(object + lookupCallbackOffset, lookupCallback);
    const bool lookupContextRead = ReadU32(object + lookupContextOffset, lookupContext);
    const bool lookupTableFirstRead = lookupTable &&
        ReadU32(static_cast<uintptr_t>(lookupTable), lookupTableFirst);

    const uint32_t hit =
        g_vehicleResourceLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const int result = g_vehicleResourceLookup(self, mode, outValue);

    const bool outReadAfter = outValue &&
        ReadU32(reinterpret_cast<uintptr_t>(outValue), outAfter);
    if (hit <= 256) {
        LOGF("[addon][vehicle-resource-lookup] hit=%u self=%p mode=%u pathReadable=%u path=%s caller=%08X result=%d out=%p outBefore=%08X outAfter=%08X outRead={%u,%u} sequence={%08X,%08X} sequenceRead={%u,%u} resourceHandleFields={%08X,%08X} fieldsRead={%u,%u} resourceIndex=%u resourceIndexRead=%u state=%u stateRead=%u lookupConfig={table:%08X flags:%08X callback:%08X context:%08X first:%08X} configRead={%u,%u,%u,%u,%u} flagBits={40:%u,80:%u}",
             hit, self, static_cast<unsigned>(static_cast<uint8_t>(mode)),
             static_cast<unsigned>(pathReadable), path,
             static_cast<uint32_t>(caller), result, outValue,
             outBefore, outAfter,
             static_cast<unsigned>(outReadBefore),
             static_cast<unsigned>(outReadAfter),
             sequenceLow, sequenceHigh,
             static_cast<unsigned>(sequenceLowRead),
             static_cast<unsigned>(sequenceHighRead),
             keyLow, keyHigh,
             static_cast<unsigned>(keyLowRead),
             static_cast<unsigned>(keyHighRead),
             resourceIndex, static_cast<unsigned>(resourceIndexRead),
             state, static_cast<unsigned>(stateRead),
             lookupTable, lookupFlags, lookupCallback, lookupContext, lookupTableFirst,
             static_cast<unsigned>(lookupTableRead),
             static_cast<unsigned>(lookupFlagsRead),
             static_cast<unsigned>(lookupCallbackRead),
             static_cast<unsigned>(lookupContextRead),
             static_cast<unsigned>(lookupTableFirstRead),
             static_cast<unsigned>((lookupFlags & 0x40u) != 0),
             static_cast<unsigned>((lookupFlags & 0x80u) != 0));
    }
    return result;
}

void __fastcall HookedVehicleResourceCallback(
    void* self, void* edx, const uint32_t* descriptor,
    uint32_t descriptorSize, uint32_t owner, uint32_t slot)
{
    if (!g_vehicleResourceCallback)
        return;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t targetCallback =
        g_addonTestResourceCallback.load(std::memory_order_relaxed);
    const bool targetPointerMatch = targetCallback && object == targetCallback;
    // The ADDON state-machine wrapper sets this thread-local flag around its
    // own processing. Use it as a fallback because the dispatch entrypoint
    // has not yet been identified reliably on this executable.
    const bool addonStateMachineTrace = g_traceAddonResourceRecordResolve;
    if (!targetPointerMatch && !addonStateMachineTrace) {
        g_vehicleResourceCallback(self, descriptor, descriptorSize, owner, slot);
        return;
    }

    uint32_t words[8]{};
    uint32_t wordsReadMask = 0;
    const uintptr_t descriptorAddress =
        reinterpret_cast<uintptr_t>(descriptor);
    for (uint32_t i = 0; i < 8; ++i) {
        if (ReadU32(descriptorAddress + i * sizeof(uint32_t), words[i]))
            wordsReadMask |= (1u << i);
    }

    uint32_t table = 0;
    uint32_t expectedCount = 0;
    uint32_t completedBefore = 0;
    uint32_t stateBefore = 0;
    const bool tableRead = ReadU32(object + 0x18, table);
    const bool expectedCountRead = ReadU32(object + 0x20, expectedCount);
    const bool completedBeforeRead = ReadU32(object + 0x24, completedBefore);
    const bool stateBeforeRead = ReadU32(object + 0x1C, stateBefore);

    uint32_t slotEntry = 0;
    bool slotEntryRead = false;
    if (tableRead && table && slot < expectedCount)
        slotEntryRead = ReadU32(static_cast<uintptr_t>(table) + slot * 4,
                                slotEntry);

    uint32_t scalarDestination = 0;
    uint32_t pairDestination = 0;
    uint32_t indexDestination = 0;
    bool scalarDestinationRead = false;
    bool pairDestinationRead = false;
    bool indexDestinationRead = false;
    if (slotEntryRead && slotEntry) {
        scalarDestinationRead =
            ReadU32(static_cast<uintptr_t>(slotEntry) + 0x38,
                    scalarDestination);
        pairDestinationRead =
            ReadU32(static_cast<uintptr_t>(slotEntry) + 0x48,
                    pairDestination);
        indexDestinationRead =
            ReadU32(static_cast<uintptr_t>(slotEntry) + 0x4C,
                    indexDestination);
    }

    uint32_t scalarBefore = 0;
    uint32_t pairLowBefore = 0;
    uint32_t pairHighBefore = 0;
    uint32_t indexBefore = 0;
    const bool scalarBeforeRead = scalarDestination &&
        ReadU32(static_cast<uintptr_t>(scalarDestination), scalarBefore);
    const bool pairLowBeforeRead = pairDestination &&
        ReadU32(static_cast<uintptr_t>(pairDestination), pairLowBefore);
    const bool pairHighBeforeRead = pairDestination &&
        ReadU32(static_cast<uintptr_t>(pairDestination) + 4, pairHighBefore);
    const bool indexBeforeRead = indexDestination &&
        ReadU32(static_cast<uintptr_t>(indexDestination), indexBefore);

    const uint32_t hit =
        g_vehicleResourceCallbackHits.fetch_add(1, std::memory_order_relaxed) + 1;
    g_vehicleResourceCallback(self, descriptor, descriptorSize, owner, slot);

    uint32_t scalarAfter = 0;
    uint32_t pairLowAfter = 0;
    uint32_t pairHighAfter = 0;
    uint32_t indexAfter = 0;
    uint32_t expectedCountAfter = 0;
    uint32_t completedAfter = 0;
    uint32_t stateAfter = 0;
    const bool scalarAfterRead = scalarDestination &&
        ReadU32(static_cast<uintptr_t>(scalarDestination), scalarAfter);
    const bool pairLowAfterRead = pairDestination &&
        ReadU32(static_cast<uintptr_t>(pairDestination), pairLowAfter);
    const bool pairHighAfterRead = pairDestination &&
        ReadU32(static_cast<uintptr_t>(pairDestination) + 4, pairHighAfter);
    const bool indexAfterRead = indexDestination &&
        ReadU32(static_cast<uintptr_t>(indexDestination), indexAfter);
    const bool expectedCountAfterRead =
        ReadU32(object + 0x20, expectedCountAfter);
    const bool completedAfterRead = ReadU32(object + 0x24, completedAfter);
    const bool stateAfterRead = ReadU32(object + 0x1C, stateAfter);

    LOGF("[addon][vehicle-resource-callback] hit=%u scope=%s targetMatch=%u self=%p descriptor=%p size=%u owner=%08X slot=%u wordsRead=%02X words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} table={%08X,%u,%u->%u,state:%u->%u,reads:%u%u%u%u} slotEntry={%08X,read:%u} destinations={scalar:%08X,pair:%08X,index:%08X,reads:%u%u%u} valuesBefore={%08X,{%08X,%08X},%08X} valuesAfter={%08X,{%08X,%08X},%08X} valueReads={%u%u%u%u,%u%u%u%u}",
         hit, targetPointerMatch ? "target-pointer" : "addon-state-machine",
         static_cast<unsigned>(targetPointerMatch), self, descriptor, descriptorSize, owner, slot,
         wordsReadMask, words[0], words[1], words[2], words[3],
         words[4], words[5], words[6], words[7],
         table, expectedCount, completedBefore, completedAfter,
         stateBefore, stateAfter,
         static_cast<unsigned>(tableRead),
         static_cast<unsigned>(expectedCountRead),
         static_cast<unsigned>(completedBeforeRead),
         static_cast<unsigned>(stateBeforeRead),
         slotEntry, static_cast<unsigned>(slotEntryRead),
         scalarDestination, pairDestination, indexDestination,
         static_cast<unsigned>(scalarDestinationRead),
         static_cast<unsigned>(pairDestinationRead),
         static_cast<unsigned>(indexDestinationRead),
         scalarBefore, pairLowBefore, pairHighBefore, indexBefore,
         scalarAfter, pairLowAfter, pairHighAfter, indexAfter,
         static_cast<unsigned>(scalarBeforeRead),
         static_cast<unsigned>(pairLowBeforeRead),
         static_cast<unsigned>(pairHighBeforeRead),
         static_cast<unsigned>(indexBeforeRead),
         static_cast<unsigned>(scalarAfterRead),
         static_cast<unsigned>(pairLowAfterRead),
         static_cast<unsigned>(pairHighAfterRead),
         static_cast<unsigned>(indexAfterRead));
}

void __fastcall HookedVehicleSecondaryStreamCallback(
    void* self, void* edx, const uint32_t* descriptor,
    uint32_t descriptorSize, uint32_t owner, uint32_t slot)
{
    if (!g_vehicleSecondaryStreamCallback)
        return;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t target =
        g_addonTestSecondaryStream.load(std::memory_order_relaxed);
    if (!target || object != target) {
        g_vehicleSecondaryStreamCallback(self, descriptor, descriptorSize, owner, slot);
        return;
    }

    uint32_t words[8]{};
    uint32_t wordsReadMask = 0;
    const uintptr_t descriptorAddress = reinterpret_cast<uintptr_t>(descriptor);
    for (uint32_t i = 0; i < 8; ++i) {
        if (ReadU32(descriptorAddress + i * sizeof(uint32_t), words[i]))
            wordsReadMask |= (1u << i);
    }

    struct Snapshot {
        uint32_t state14 = 0;
        uint32_t state60 = 0;
        uint32_t list64 = 0;
        uint32_t list6C = 0;
        uint32_t list70 = 0;
        uint8_t flag7C = 0;
        uint32_t workState = 0;
        uint32_t workCompleted = 0;
        uint32_t workHead = 0;
        uint32_t workArray = 0;
        uint32_t workAux = 0;
        uint32_t workCount = 0;
        uint32_t slotPairAddress = 0;
        uint32_t slotPairObject = 0;
        uint32_t slotPairOffset = 0;
        uint8_t slotPairRead = 0;
        uint32_t workNodeAddresses[4]{};
        uint32_t workNodeValues[4][8]{};
        uint8_t workNodeReadMasks[4]{};
        uint32_t workNodeCountRead = 0;
    };
    auto readSnapshot = [object]() {
        Snapshot value{};
        ReadU32(object + 0x14, value.state14);
        ReadU32(object + 0x60, value.state60);
        ReadU32(object + 0x64, value.list64);
        ReadU32(object + 0x6C, value.list6C);
        ReadU32(object + 0x70, value.list70);
        ReadU8(object + 0x7C, value.flag7C);

        const uintptr_t work = object + 0x38;
        ReadU32(work + 0x04, value.workState);
        ReadU32(work + 0x08, value.workCompleted);
        ReadU32(work + 0x10, value.workHead);
        ReadU32(work + 0x18, value.workArray);
        ReadU32(work + 0x1C, value.workAux);
        ReadU32(work + 0x20, value.workCount);

        const uintptr_t slotPairAddress =
            g_addonTestPairAddress.load(std::memory_order_relaxed);
        value.slotPairAddress = static_cast<uint32_t>(slotPairAddress);
        if (slotPairAddress) {
            value.slotPairRead = static_cast<uint8_t>(
                ReadU32(slotPairAddress, value.slotPairObject) &&
                ReadU32(slotPairAddress + 4, value.slotPairOffset));
        }

        // sub_6DA450 drains the work list rooted at work+0x10. Each
        // sub_6D9EF0 node is 0x30 bytes; +0x28 links to the next node.
        // Capture the first four task nodes, not object+0x64 (a separate list).
        static constexpr uintptr_t kWorkNodeOffsets[8] = {
            0x00, 0x10, 0x18, 0x1C, 0x20, 0x24, 0x28, 0x2C
        };
        uintptr_t node = static_cast<uintptr_t>(value.workHead);
        for (uint32_t i = 0; i < 4 && node; ++i) {
            value.workNodeAddresses[i] = static_cast<uint32_t>(node);
            for (uint32_t field = 0; field < 8; ++field) {
                if (ReadU32(node + kWorkNodeOffsets[field],
                            value.workNodeValues[i][field])) {
                    value.workNodeReadMasks[i] |= static_cast<uint8_t>(1u << field);
                }
            }
            ++value.workNodeCountRead;
            node = static_cast<uintptr_t>(value.workNodeValues[i][6]);
        }
        return value;
    };

    const Snapshot before = readSnapshot();
    const uint32_t hit =
        g_vehicleSecondaryStreamCallbackHits.fetch_add(1, std::memory_order_relaxed) + 1;
    g_vehicleSecondaryStreamCallback(self, descriptor, descriptorSize, owner, slot);
    const Snapshot after = readSnapshot();

    LOGF("[addon][vehicle-secondary-stream-callback] hit=%u self=%p descriptor=%p size=%u owner=%08X slot=%u wordsRead=%02X words={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} state14={%u,%u} state60={%u,%u} list64={%08X,%08X} list6C={%08X,%08X} list70={%08X,%08X} flag7C={%u,%u} work={state:%u->%u,completed:%u->%u,head:%08X->%08X,array:%08X->%08X,aux:%08X->%08X,count:%u->%u,nodesRead:%u->%u} slotPair={%08X,{%08X,%08X},%u}->{%08X,{%08X,%08X},%u}",
         hit, self, descriptor, descriptorSize, owner, slot,
         wordsReadMask, words[0], words[1], words[2], words[3],
         words[4], words[5], words[6], words[7],
         before.state14, after.state14, before.state60, after.state60,
         before.list64, after.list64, before.list6C, after.list6C,
         before.list70, after.list70, static_cast<unsigned>(before.flag7C),
         static_cast<unsigned>(after.flag7C),
         before.workState, after.workState,
         before.workCompleted, after.workCompleted,
         before.workHead, after.workHead,
         before.workArray, after.workArray,
         before.workAux, after.workAux,
         before.workCount, after.workCount,
         before.workNodeCountRead, after.workNodeCountRead,
         before.slotPairAddress, before.slotPairObject, before.slotPairOffset,
         static_cast<unsigned>(before.slotPairRead),
         after.slotPairAddress, after.slotPairObject, after.slotPairOffset,
         static_cast<unsigned>(after.slotPairRead));

    for (uint32_t i = 0; i < 4; ++i) {
        if (!before.workNodeAddresses[i] && !after.workNodeAddresses[i])
            continue;
        LOGF("[addon][vehicle-secondary-work-node] hit=%u index=%u before={node:%08X,read:%02X,fields:{%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}} after={node:%08X,read:%02X,fields:{%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}}",
             hit, i,
             before.workNodeAddresses[i], before.workNodeReadMasks[i],
             before.workNodeValues[i][0], before.workNodeValues[i][1],
             before.workNodeValues[i][2], before.workNodeValues[i][3],
             before.workNodeValues[i][4], before.workNodeValues[i][5],
             before.workNodeValues[i][6], before.workNodeValues[i][7],
             after.workNodeAddresses[i], after.workNodeReadMasks[i],
             after.workNodeValues[i][0], after.workNodeValues[i][1],
             after.workNodeValues[i][2], after.workNodeValues[i][3],
             after.workNodeValues[i][4], after.workNodeValues[i][5],
             after.workNodeValues[i][6], after.workNodeValues[i][7]);
    }
}

char __fastcall HookedVehicleResourceRequestQueueDequeue(
    void* self, void*, void* outRequest)
{
    if (!g_vehicleResourceRequestQueueDequeue)
        return 0;

    uint32_t queueCapacity = 0;
    uint32_t queueCountBefore = 0;
    uint32_t queueData = 0;
    const uintptr_t queueAddress = reinterpret_cast<uintptr_t>(self);
    const bool queueCapacityRead = ReadU32(queueAddress, queueCapacity);
    const bool queueCountBeforeRead = ReadU32(queueAddress + 4, queueCountBefore);
    const bool queueDataRead = ReadU32(queueAddress + 0x14, queueData);

    const char result =
        g_vehicleResourceRequestQueueDequeue(self, outRequest);

    const uintptr_t requestAddress = reinterpret_cast<uintptr_t>(outRequest);
    const bool requestReadable = result && requestAddress &&
        requestAddress <= std::numeric_limits<uintptr_t>::max() - 0xE8 &&
        ReadableRange(requestAddress, 0xE8);
    char path[160]{};
    uint32_t requestFlags = 0;
    bool requestFlagsRead = false;
    if (requestReadable) {
        for (size_t i = 0; i + 1 < sizeof(path); ++i) {
            uint8_t value = 0;
            if (!ReadU8(requestAddress + 0x08 + i, value))
                break;
            path[i] = static_cast<char>(value);
            if (!value)
                break;
        }
        requestFlagsRead = ReadU32(requestAddress + 0xDC, requestFlags);
    }

    const bool vehiclePath =
        std::strstr(path, "VEHICLES\\VEH_") != nullptr;
    const bool addonPath =
        std::strstr(path, "VEH_2000000001_") != nullptr;
    if (vehiclePath) {
        const uint32_t hit = addonPath
            ? g_vehicleResourceRequestQueueDequeueAddonHits.fetch_add(
                  1, std::memory_order_relaxed) + 1
            : g_vehicleResourceRequestQueueDequeueNativeHits.fetch_add(
                  1, std::memory_order_relaxed) + 1;
        if (hit <= 32) {
            LOGF("[addon][vehicle-resource-request-dequeue] kind=%s hit=%u queue=%p output=%p path=%s requestReadable=%u flagsDC=%08X flagsRead=%u mask20=%u mask40=%u queue={capacity:%u,countBefore:%u,data:%08X} queueReads={%u,%u,%u} result=%u",
                 addonPath ? "addon" : "native", hit, self, outRequest, path,
                 static_cast<unsigned>(requestReadable), requestFlags,
                 static_cast<unsigned>(requestFlagsRead),
                 static_cast<unsigned>((requestFlags & 0x20u) != 0),
                 static_cast<unsigned>((requestFlags & 0x40u) != 0),
                 queueCapacity, queueCountBefore, queueData,
                 static_cast<unsigned>(queueCapacityRead),
                 static_cast<unsigned>(queueCountBeforeRead),
                 static_cast<unsigned>(queueDataRead),
                 static_cast<unsigned>(static_cast<uint8_t>(result)));
        }
    }

    return result;
}

char __fastcall HookedVehicleResourceRequestQueueEnqueue(
    void* self, void*, const void* request, int priority)
{
    if (!g_vehicleResourceRequestQueueEnqueue)
        return 0;

    const uintptr_t requestAddress = reinterpret_cast<uintptr_t>(request);
    const bool requestReadable = requestAddress &&
        requestAddress <= std::numeric_limits<uintptr_t>::max() - 0xE8 &&
        ReadableRange(requestAddress, 0xE8);

    char path[160]{};
    uint32_t requestFlags = 0;
    bool requestFlagsRead = false;
    if (requestReadable) {
        std::memcpy(path, reinterpret_cast<const void*>(requestAddress + 0x08),
                    sizeof(path) - 1);
        path[sizeof(path) - 1] = 0;
        requestFlagsRead = ReadU32(requestAddress + 0xDC, requestFlags);
    }

    const bool vehiclePath =
        std::strstr(path, "VEHICLES\\VEH_") != nullptr;
    const bool addonPath =
        std::strstr(path, "VEH_2000000001_") != nullptr;

    uint32_t queueCapacity = 0;
    uint32_t queueCount = 0;
    uint32_t queueData = 0;
    const uintptr_t queueAddress = reinterpret_cast<uintptr_t>(self);
    const bool queueCapacityRead = ReadU32(queueAddress, queueCapacity);
    const bool queueCountRead = ReadU32(queueAddress + 4, queueCount);
    const bool queueDataRead = ReadU32(queueAddress + 0x14, queueData);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());

    const char result =
        g_vehicleResourceRequestQueueEnqueue(self, request, priority);

    if (!vehiclePath)
        return result;

    const uint32_t hit = addonPath
        ? g_vehicleResourceRequestQueueEnqueueAddonHits.fetch_add(
              1, std::memory_order_relaxed) + 1
        : g_vehicleResourceRequestQueueEnqueueNativeHits.fetch_add(
              1, std::memory_order_relaxed) + 1;
    if (hit <= 32) {
        LOGF("[addon][vehicle-resource-request-queue] kind=%s hit=%u queue=%p request=%p caller=%p priority=%d path=%s requestReadable=%u flagsDC=%08X flagsRead=%u mask20=%u mask40=%u queue={capacity:%u,count:%u,data:%08X} queueReads={%u,%u,%u} result=%u",
             addonPath ? "addon" : "native", hit, self, request,
             reinterpret_cast<void*>(caller), priority, path,
             static_cast<unsigned>(requestReadable), requestFlags,
             static_cast<unsigned>(requestFlagsRead),
             static_cast<unsigned>((requestFlags & 0x20u) != 0),
             static_cast<unsigned>((requestFlags & 0x40u) != 0),
             queueCapacity, queueCount, queueData,
             static_cast<unsigned>(queueCapacityRead),
             static_cast<unsigned>(queueCountRead),
             static_cast<unsigned>(queueDataRead),
             static_cast<unsigned>(static_cast<uint8_t>(result)));
    }
    return result;
}

int __fastcall HookedVehicleResourcePrepare(
    void* self, void*, char mode, uint32_t* outRequest)
{
    if (!g_vehicleResourcePrepare)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    char pathBefore[160]{};
    char pathAfter[160]{};
    bool pathBeforeReadable = false;
    bool pathAfterReadable = false;
    CopyVehicleResourcePath(object, mode, pathBefore, pathBeforeReadable);

    uint32_t sourceFlagsBefore = 0;
    uint32_t requestPtrBefore = 0;
    uint8_t derivedFlagBefore = 0;
    const bool sourceFlagsBeforeRead = ReadU32(object + 0x234, sourceFlagsBefore);
    const bool requestPtrBeforeRead = ReadU32(object + 0x22C, requestPtrBefore);
    const bool derivedFlagBeforeRead = ReadU8(object + 0x355, derivedFlagBefore);

    uint32_t outBefore = 0;
    const bool outBeforeRead = outRequest &&
        ReadU32(reinterpret_cast<uintptr_t>(outRequest), outBefore);

    const int result = g_vehicleResourcePrepare(self, mode, outRequest);

    CopyVehicleResourcePath(object, mode, pathAfter, pathAfterReadable);
    uint32_t sourceFlagsAfter = 0;
    uint32_t requestPtrAfter = 0;
    uint8_t derivedFlagAfter = 0;
    const bool sourceFlagsAfterRead = ReadU32(object + 0x234, sourceFlagsAfter);
    const bool requestPtrAfterRead = ReadU32(object + 0x22C, requestPtrAfter);
    const bool derivedFlagAfterRead = ReadU8(object + 0x355, derivedFlagAfter);
    uint32_t outAfter = 0;
    const bool outAfterRead = outRequest &&
        ReadU32(reinterpret_cast<uintptr_t>(outRequest), outAfter);

    const bool targetPath =
        std::strstr(pathBefore, "VEH_2000000001_") != nullptr ||
        std::strstr(pathAfter, "VEH_2000000001_") != nullptr;
    if (!targetPath)
        return result;

    const uint32_t hit =
        g_vehicleResourcePrepareHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        LOGF("[addon][vehicle-resource-prepare] hit=%u self=%p mode=%u path=%s pathReadable={%u,%u} sourceFlags={%08X,%08X} sourceFlagsRead={%u,%u} requestPtr={%08X,%08X} requestPtrRead={%u,%u} derived355={%u,%u} derivedRead={%u,%u} out={%08X,%08X} outRead={%u,%u} result=%d",
             hit, self, static_cast<unsigned>(static_cast<uint8_t>(mode)),
             pathAfter[0] ? pathAfter : pathBefore,
             static_cast<unsigned>(pathBeforeReadable),
             static_cast<unsigned>(pathAfterReadable),
             sourceFlagsBefore, sourceFlagsAfter,
             static_cast<unsigned>(sourceFlagsBeforeRead),
             static_cast<unsigned>(sourceFlagsAfterRead),
             requestPtrBefore, requestPtrAfter,
             static_cast<unsigned>(requestPtrBeforeRead),
             static_cast<unsigned>(requestPtrAfterRead),
             static_cast<unsigned>(derivedFlagBefore),
             static_cast<unsigned>(derivedFlagAfter),
             static_cast<unsigned>(derivedFlagBeforeRead),
             static_cast<unsigned>(derivedFlagAfterRead),
             outBefore, outAfter,
             static_cast<unsigned>(outBeforeRead),
             static_cast<unsigned>(outAfterRead), result);
    }
    return result;
}

char __fastcall HookedVehicleResourceRecordResolve(
    void* self, void* edx, int resourceRecord, int* component,
    int arg4, void* fallbackManager, int arg6, int arg7, int arg8)
{
    if (!g_vehicleResourceRecordResolve)
        return 0;

    if (!g_traceAddonResourceRecordResolve) {
        return g_vehicleResourceRecordResolve(
            self, resourceRecord, component, arg4, fallbackManager, arg6, arg7, arg8);
    }

    const uintptr_t record = static_cast<uintptr_t>(static_cast<uint32_t>(resourceRecord));
    uint32_t componentKey0 = 0;
    uint32_t componentKey1 = 0;
    uint32_t componentModeOffset = 0;
    uint32_t outputBase = 0;
    uint32_t outputBefore0 = 0;
    uint32_t outputBefore1 = 0;
    uintptr_t outputSlot = 0;
    bool componentReadable = component &&
        ReadableRange(reinterpret_cast<uintptr_t>(component), 3 * sizeof(uint32_t));
    if (componentReadable) {
        componentKey0 = static_cast<uint32_t>(component[0]);
        componentKey1 = static_cast<uint32_t>(component[1]);
        componentModeOffset = static_cast<uint32_t>(component[2]);
    }

    bool outputSlotReadable = false;
    if (record && componentReadable &&
        ReadU32(record + 0x28, outputBase) && outputBase) {
        const uintptr_t offset = componentModeOffset & 0x7FFFFFFFu;
        if (static_cast<uintptr_t>(outputBase) <=
            std::numeric_limits<uintptr_t>::max() - offset) {
            outputSlot = static_cast<uintptr_t>(outputBase) + offset;
            outputSlotReadable = ReadU32(outputSlot, outputBefore0);
            if (componentModeOffset & 0x80000000u)
                outputSlotReadable = outputSlotReadable &&
                    ReadU32(outputSlot + 4, outputBefore1);
        }
    }

    const char result = g_vehicleResourceRecordResolve(
        self, resourceRecord, component, arg4, fallbackManager, arg6, arg7, arg8);

    uint32_t outputAfter0 = 0;
    uint32_t outputAfter1 = 0;
    bool outputAfterReadable = outputSlot && ReadU32(outputSlot, outputAfter0);
    if (outputAfterReadable && (componentModeOffset & 0x80000000u))
        outputAfterReadable = ReadU32(outputSlot + 4, outputAfter1);

    const uint32_t hit =
        g_vehicleResourceRecordResolveHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t outcomeHit = result
        ? g_vehicleResourceRecordResolveSuccesses.fetch_add(1, std::memory_order_relaxed) + 1
        : g_vehicleResourceRecordResolveFailures.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 256 || (!result && outcomeHit <= 32)) {
        LOGF("[addon][vehicle-resource-component-resolve] hit=%u manager=%p record=%08X component=%08X componentRead=%u keys={%08X,%08X} mode=%s encoded=%08X outputBase=%08X outputSlot=%08X before={%08X,%08X} beforeRead=%u after={%08X,%08X} afterRead=%u fallback=%p args={%08X,%08X,%08X,%08X} result=%u",
             hit, self, static_cast<uint32_t>(record),
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(component)),
             static_cast<unsigned>(componentReadable),
             componentKey0, componentKey1,
             (componentModeOffset & 0x80000000u) ? "pair" : "scalar",
             componentModeOffset, outputBase, static_cast<uint32_t>(outputSlot),
             outputBefore0, outputBefore1,
             static_cast<unsigned>(outputSlotReadable),
             outputAfter0, outputAfter1,
             static_cast<unsigned>(outputAfterReadable),
             fallbackManager, static_cast<uint32_t>(arg4),
             static_cast<uint32_t>(arg6), static_cast<uint32_t>(arg7),
             static_cast<uint32_t>(arg8),
             static_cast<unsigned>(static_cast<uint8_t>(result)));
    }
    return result;
}

int __fastcall HookedVehicleResourceCompletion(void* self, void* edx)
{
    if (!g_vehicleResourceCompletion)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint8_t modeBefore = 0;
    const bool modeBeforeRead = ReadU8(object + 0x354, modeBefore);

    char pathBefore[160]{};
    bool pathBeforeReadable = false;
    CopyVehicleResourcePath(object, static_cast<char>(modeBefore),
                            pathBefore, pathBeforeReadable);
    const bool targetPath =
        std::strstr(pathBefore, "VEH_2000000001_") != nullptr;
    if (!targetPath)
        return g_vehicleResourceCompletion(self, edx);

    const uint32_t hit =
        g_vehicleResourceCompletionHits.fetch_add(1, std::memory_order_relaxed) + 1;

    uint32_t stateBefore = 0;
    uint32_t ownerTag = 0;
    uint32_t objectVtable = 0;
    uint32_t objectCallback = 0;
    uint32_t primaryStream = 0;
    uint32_t primaryContext = 0;
    uint32_t alternateStream = 0;
    uint32_t alternateContext = 0;
    uint32_t resourceObject = 0;
    uint32_t resourceOffset = 0;
    uint32_t resourceIndex = 0;
    uint8_t flag405Before = 0;
    uint8_t flag408Before = 0;

    ReadU32(object + 0x120, stateBefore);
    ReadU32(object + 0x044, ownerTag);
    ReadU32(object + 0x238, primaryStream);
    ReadU32(object + 0x23C, primaryContext);
    ReadU32(object + 0x34C, alternateStream);
    ReadU32(object + 0x350, alternateContext);
    ReadU32(object + 0x3A8, resourceObject);
    ReadU32(object + 0x3AC, resourceOffset);
    ReadU32(object + 0x3B0, resourceIndex);
    ReadU8(object + 0x405, flag405Before);
    ReadU8(object + 0x408, flag408Before);
    ReadU32(object, objectVtable);
    if (objectVtable && objectVtable <=
        std::numeric_limits<uintptr_t>::max() - sizeof(uint32_t))
        ReadU32(static_cast<uintptr_t>(objectVtable) + sizeof(uint32_t), objectCallback);

    const uint32_t stream = modeBefore ? alternateStream : primaryStream;
    uint32_t streamVtable = 0;
    uint32_t streamMethod0 = 0;
    uint32_t secondaryStream = 0;
    uint32_t secondaryVtable = 0;
    uint32_t secondaryMethod0 = 0;
    if (stream) {
        ReadU32(stream, streamVtable);
        ReadU32(static_cast<uintptr_t>(stream) + 0x0C, secondaryStream);
    }
    if (streamVtable)
        ReadU32(streamVtable, streamMethod0);
    if (secondaryStream)
        ReadU32(secondaryStream, secondaryVtable);
    if (secondaryVtable)
        ReadU32(secondaryVtable, secondaryMethod0);

    // In this build, the primary stream's first virtual method matches the
    // installed resource-callback probe (PE RVA 0x006D7640). Scope that object
    // while finalization runs so the callback can be traced without relying
    // on the unresolved dispatch-entrypoint probe.
    const uintptr_t callbackTarget =
        reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)) +
        kVehicleResourceCallbackRva;
    const bool callbackScopeMatch =
        stream && streamMethod0 == callbackTarget;
    const uintptr_t secondaryCallbackTarget =
        reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)) +
        kVehicleSecondaryStreamCallbackRva;
    const bool secondaryScopeMatch =
        secondaryStream && secondaryMethod0 == secondaryCallbackTarget;

    const uint32_t streamContext = modeBefore ? alternateContext : primaryContext;
    LOGF("[addon][vehicle-resource-complete] phase=before hit=%u self=%08X path=%s pathReadable=%u mode={%u,read:%u} state=%u flags={405:%u,408:%u} objectVtable=%08X objectCallback=%08X owner=%08X stream={%08X,ctx:%08X,vtable:%08X,method0:%08X} secondary={%08X,vtable:%08X,method0:%08X} callbackScope={match:%u,target:%08X} secondaryScope={match:%u,target:%08X} metadata={%08X,%08X,%08X}",
         hit, static_cast<uint32_t>(object), pathBefore,
         static_cast<unsigned>(pathBeforeReadable),
         static_cast<unsigned>(modeBefore), static_cast<unsigned>(modeBeforeRead),
         stateBefore, static_cast<unsigned>(flag405Before),
         static_cast<unsigned>(flag408Before), objectVtable, objectCallback,
         ownerTag, stream, streamContext, streamVtable, streamMethod0,
         secondaryStream, secondaryVtable, secondaryMethod0,
         static_cast<unsigned>(callbackScopeMatch),
         static_cast<uint32_t>(callbackTarget),
         static_cast<unsigned>(secondaryScopeMatch),
         static_cast<uint32_t>(secondaryCallbackTarget),
         resourceObject, resourceOffset, resourceIndex);

    uintptr_t previousTargetCallback = 0;
    if (callbackScopeMatch) {
        previousTargetCallback =
            g_addonTestResourceCallback.exchange(
                static_cast<uintptr_t>(stream), std::memory_order_relaxed);
    }
    uintptr_t previousSecondaryStream = 0;
    if (secondaryScopeMatch) {
        previousSecondaryStream =
            g_addonTestSecondaryStream.exchange(
                static_cast<uintptr_t>(secondaryStream), std::memory_order_relaxed);
    }
    const int result = g_vehicleResourceCompletion(self, edx);
    if (secondaryScopeMatch) {
        g_addonTestSecondaryStream.store(previousSecondaryStream,
                                         std::memory_order_relaxed);
    }
    if (callbackScopeMatch) {
        g_addonTestResourceCallback.store(previousTargetCallback,
                                          std::memory_order_relaxed);
    }

    uint32_t stateAfter = 0;
    uint8_t modeAfter = 0;
    uint8_t flag405After = 0;
    uint8_t flag408After = 0;
    ReadU32(object + 0x120, stateAfter);
    ReadU8(object + 0x354, modeAfter);
    ReadU8(object + 0x405, flag405After);
    ReadU8(object + 0x408, flag408After);
    LOGF("[addon][vehicle-resource-complete] phase=after hit=%u self=%08X state={%u,%u} mode354=%u flags={405:%u,408:%u} result=%d",
         hit, static_cast<uint32_t>(object), stateBefore, stateAfter,
         static_cast<unsigned>(modeAfter),
         static_cast<unsigned>(flag405After),
         static_cast<unsigned>(flag408After), result);
    return result;
}

uint32_t __fastcall HookedVehicleResourceStateMachine(void* self, void* edx)
{
    if (!g_vehicleResourceStateMachine)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint8_t modeBefore = 0;
    uint8_t modeAfter = 0;
    ReadU8(object + 0x354, modeBefore);

    char pathBefore[160]{};
    bool pathBeforeReadable = false;
    CopyVehicleResourcePath(object, static_cast<char>(modeBefore),
                            pathBefore, pathBeforeReadable);

    // In the lightweight trace mode, keep unrelated resource objects on a
    // minimal path: one path check and the original state-machine call. Only
    // the target ADDON gets snapshots and component-resolution tracing.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        if (std::strstr(pathBefore, "VEH_2000000001_") == nullptr)
            return g_vehicleResourceStateMachine(self, edx);

        uint32_t stateBefore = 0;
        uint32_t stateAfter = 0;
        uint32_t sourceFlagsBefore = 0;
        uint32_t sourceFlagsAfter = 0;
        uint8_t flag355Before = 0;
        uint8_t flag357Before = 0;
        uint8_t flag405Before = 0;
        uint8_t flag407Before = 0;
        uint8_t flag408Before = 0;
        uint8_t flag355After = 0;
        uint8_t flag357After = 0;
        uint8_t flag405After = 0;
        uint8_t flag407After = 0;
        uint8_t flag408After = 0;
        const bool sourceFlagsBeforeRead = ReadU32(object + 0x234, sourceFlagsBefore);
        ReadU32(object + 0x120, stateBefore);
        ReadU8(object + 0x355, flag355Before);
        ReadU8(object + 0x357, flag357Before);
        ReadU8(object + 0x405, flag405Before);
        ReadU8(object + 0x407, flag407Before);
        ReadU8(object + 0x408, flag408Before);

        const bool previousComponentTrace = g_traceAddonResourceRecordResolve;
        g_traceAddonResourceRecordResolve = true;
        const uint32_t result = g_vehicleResourceStateMachine(self, edx);
        g_traceAddonResourceRecordResolve = previousComponentTrace;

        const bool sourceFlagsAfterRead = ReadU32(object + 0x234, sourceFlagsAfter);
        ReadU32(object + 0x120, stateAfter);
        ReadU8(object + 0x355, flag355After);
        ReadU8(object + 0x357, flag357After);
        ReadU8(object + 0x405, flag405After);
        ReadU8(object + 0x407, flag407After);
        ReadU8(object + 0x408, flag408After);

        const uint32_t hit =
            g_vehicleResourceStateMachineHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 128) {
            LOGF("[addon][vehicle-resource-state] hit=%u probe=light self=%p path=%s pathReadable=%u mode=%u state={%u,%u} source234={%08X,%08X} source234Read={%u,%u} flags355={%02X,%02X} flags357={%02X,%02X} flags405={%02X,%02X} flags407={%02X,%02X} flags408={%02X,%02X} result=%u",
                 hit, self, pathBefore,
                 static_cast<unsigned>(pathBeforeReadable),
                 static_cast<unsigned>(modeBefore),
                 stateBefore, stateAfter,
                 sourceFlagsBefore, sourceFlagsAfter,
                 static_cast<unsigned>(sourceFlagsBeforeRead),
                 static_cast<unsigned>(sourceFlagsAfterRead),
                 flag355Before, flag355After,
                 flag357Before, flag357After,
                  flag405Before, flag405After,
                  flag407Before, flag407After,
                  flag408Before, flag408After, result);
        }
        return result;
    }

    uint32_t stateBefore = 0;
    uint32_t streamBefore = 0;
    uint32_t streamAuxBefore = 0;
    uint32_t progressBefore = 0;
    uint32_t bufferBefore = 0;
    uint32_t resourceObjectBefore = 0;
    uint32_t resourceOffsetBefore = 0;
    uint32_t resourceIndexBefore = 0;
    ReadU32(object + 0x120, stateBefore);
    ReadU32(object + 0x36C, streamBefore);
    ReadU32(object + 0x370, streamAuxBefore);
    ReadU32(object + 0x3F0, progressBefore);
    ReadU32(object + 0x400, bufferBefore);
    ReadU32(object + 0x3A8, resourceObjectBefore);
    ReadU32(object + 0x3AC, resourceOffsetBefore);
    ReadU32(object + 0x3B0, resourceIndexBefore);

    uint8_t flagsBefore[9]{};
    const uintptr_t flagOffsets[9] = {
        0x355, 0x356, 0x357, 0x358, 0x404, 0x405, 0x406, 0x407, 0x408
    };
    for (size_t i = 0; i < 9; ++i)
        ReadU8(object + flagOffsets[i], flagsBefore[i]);

    const bool targetPathBefore =
        std::strstr(pathBefore, "VEH_2000000001_") != nullptr;
    const bool previousComponentTrace = g_traceAddonResourceRecordResolve;
    if (targetPathBefore)
        g_traceAddonResourceRecordResolve = true;
    const uint32_t result = g_vehicleResourceStateMachine(self, edx);
    g_traceAddonResourceRecordResolve = previousComponentTrace;

    ReadU8(object + 0x354, modeAfter);
    char pathAfter[160]{};
    bool pathAfterReadable = false;
    CopyVehicleResourcePath(object, static_cast<char>(modeAfter),
                            pathAfter, pathAfterReadable);

    const bool targetPath =
        std::strstr(pathBefore, "VEH_2000000001_") != nullptr ||
        std::strstr(pathAfter, "VEH_2000000001_") != nullptr;
    if (!targetPath)
        return result;

    uint32_t stateAfter = 0;
    uint32_t streamAfter = 0;
    uint32_t streamAuxAfter = 0;
    uint32_t progressAfter = 0;
    uint32_t bufferAfter = 0;
    uint32_t resourceObjectAfter = 0;
    uint32_t resourceOffsetAfter = 0;
    uint32_t resourceIndexAfter = 0;
    ReadU32(object + 0x120, stateAfter);
    ReadU32(object + 0x36C, streamAfter);
    ReadU32(object + 0x370, streamAuxAfter);
    ReadU32(object + 0x3F0, progressAfter);
    ReadU32(object + 0x400, bufferAfter);
    ReadU32(object + 0x3A8, resourceObjectAfter);
    ReadU32(object + 0x3AC, resourceOffsetAfter);
    ReadU32(object + 0x3B0, resourceIndexAfter);

    uint8_t flagsAfter[9]{};
    for (size_t i = 0; i < 9; ++i)
        ReadU8(object + flagOffsets[i], flagsAfter[i]);

    const uint32_t hit =
        g_vehicleResourceStateMachineHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][vehicle-resource-state] hit=%u self=%p path=%s pathReadable={%u,%u} mode={%u,%u} state={%u,%u} stream={%08X,%08X} streamAux={%08X,%08X} progress={%08X,%08X} buffer={%08X,%08X} resource={%08X,%08X,%08X}->{%08X,%08X,%08X} flagsBefore={%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X} flagsAfter={%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X} result=%u",
             hit, self, pathAfter[0] ? pathAfter : pathBefore,
             static_cast<unsigned>(pathBeforeReadable),
             static_cast<unsigned>(pathAfterReadable),
             static_cast<unsigned>(modeBefore), static_cast<unsigned>(modeAfter),
             stateBefore, stateAfter,
             streamBefore, streamAfter, streamAuxBefore, streamAuxAfter,
             progressBefore, progressAfter, bufferBefore, bufferAfter,
             resourceObjectBefore, resourceOffsetBefore, resourceIndexBefore,
             resourceObjectAfter, resourceOffsetAfter, resourceIndexAfter,
             flagsBefore[0], flagsBefore[1], flagsBefore[2], flagsBefore[3],
             flagsBefore[4], flagsBefore[5], flagsBefore[6], flagsBefore[7], flagsBefore[8],
             flagsAfter[0], flagsAfter[1], flagsAfter[2], flagsAfter[3],
             flagsAfter[4], flagsAfter[5], flagsAfter[6], flagsAfter[7], flagsAfter[8],
             result);
    }
    return result;
}

void LogVehicleResourceManagerFinalizeSnapshot(
    uintptr_t object, const char* phase, uint32_t hit)
{
    uint32_t managerState = 0;
    uint32_t stage = 0;
    uint32_t childHead = 0;
    uint32_t childTail = 0;
    uint32_t requestHead = 0;
    uint32_t requestTail = 0;
    uint32_t requestCount = 0;
    uint8_t childActive = 0;
    uint32_t fallback0 = 0;
    uint32_t fallback1 = 0;

    const bool managerStateRead = ReadU32(object + 0x04, managerState);
    const bool stageRead = ReadU32(object + 0x60, stage);
    const bool childHeadRead = ReadU32(object + 0x64, childHead);
    const bool childTailRead = ReadU32(object + 0x68, childTail);
    const bool requestHeadRead = ReadU32(object + 0x6C, requestHead);
    const bool requestTailRead = ReadU32(object + 0x70, requestTail);
    const bool requestCountRead = ReadU32(object + 0x78, requestCount);
    const bool childActiveRead = ReadU8(object + 0x7C, childActive);
    const bool fallback0Read = ReadU32(0x011A2754, fallback0);
    const bool fallback1Read = ReadU32(0x011A2758, fallback1);

    const uintptr_t expectedPair =
        g_addonTestPairAddress.load(std::memory_order_relaxed);
    uint32_t expected0 = 0;
    uint32_t expected1 = 0;
    const bool expectedPairRead = expectedPair &&
        ReadU32(expectedPair, expected0) &&
        ReadU32(expectedPair + 4, expected1);

    LOGF("[addon][vehicle-resource-finalize] phase=%s hit=%u self=%p state=%u stateRead=%u stage=%u stageRead=%u childHead=%08X childHeadRead=%u childTail=%08X childTailRead=%u childActive=%u childActiveRead=%u requestHead=%08X requestHeadRead=%u requestTail=%08X requestTailRead=%u requestCount=%u requestCountRead=%u expectedPair=%08X expectedValue={%08X,%08X} expectedPairRead=%u fallback={%08X,%08X} fallbackRead={%u,%u}",
         phase, hit, reinterpret_cast<void*>(object),
         managerState, static_cast<unsigned>(managerStateRead),
         stage, static_cast<unsigned>(stageRead),
         childHead, static_cast<unsigned>(childHeadRead),
         childTail, static_cast<unsigned>(childTailRead),
         static_cast<unsigned>(childActive), static_cast<unsigned>(childActiveRead),
         requestHead, static_cast<unsigned>(requestHeadRead),
         requestTail, static_cast<unsigned>(requestTailRead),
         requestCount, static_cast<unsigned>(requestCountRead),
         static_cast<uint32_t>(expectedPair), expected0, expected1,
         static_cast<unsigned>(expectedPairRead),
         fallback0, fallback1,
         static_cast<unsigned>(fallback0Read),
         static_cast<unsigned>(fallback1Read));

    uint32_t node32 = requestHead;
    for (uint32_t index = 0; node32 && index < 8; ++index) {
        const uintptr_t node = static_cast<uintptr_t>(node32);
        if (!ReadableRange(node, 0x1C)) {
            LOGF("[addon][vehicle-resource-finalize-node] phase=%s hit=%u index=%u node=%08X readable=0",
                 phase, hit, index, node32);
            break;
        }

        uint32_t status = 0;
        uint32_t callback0 = 0;
        uint32_t callback1 = 0;
        uint32_t statusOutput = 0;
        uint32_t pairOutput = 0;
        uint32_t next = 0;
        ReadU32(node + 0x00, status);
        ReadU32(node + 0x04, callback0);
        ReadU32(node + 0x08, callback1);
        ReadU32(node + 0x0C, statusOutput);
        ReadU32(node + 0x10, pairOutput);
        ReadU32(node + 0x18, next);

        uint32_t pair0 = 0;
        uint32_t pair1 = 0;
        const bool pairRead = pairOutput &&
            ReadU32(static_cast<uintptr_t>(pairOutput), pair0) &&
            ReadU32(static_cast<uintptr_t>(pairOutput) + 4, pair1);

        LOGF("[addon][vehicle-resource-finalize-node] phase=%s hit=%u index=%u node=%08X status=%u callback={%08X,%08X} statusOutput=%08X pairOutput=%08X pair={%08X,%08X} pairRead=%u expectedMatch=%u next=%08X",
             phase, hit, index, node32, status, callback0, callback1,
             statusOutput, pairOutput, pair0, pair1,
             static_cast<unsigned>(pairRead),
             static_cast<unsigned>(pairOutput == static_cast<uint32_t>(expectedPair)),
             next);
        node32 = next;
    }
}

uint32_t __fastcall HookedVehicleResourceManagerFinalize(
    void* self, void* edx, int arg1, int arg2, int arg3, int arg4)
{
    if (!g_vehicleResourceManagerFinalize)
        return 0;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t target =
        g_addonTestResourceManager.load(std::memory_order_relaxed);
    const bool trace = target && object == target;
    const uint32_t hit = trace
        ? g_vehicleResourceManagerFinalizeHits.fetch_add(1, std::memory_order_relaxed) + 1
        : 0;

    if (trace && hit <= 64)
        LogVehicleResourceManagerFinalizeSnapshot(object, "before", hit);

    const uint32_t result =
        g_vehicleResourceManagerFinalize(self, arg1, arg2, arg3, arg4);

    if (trace && hit <= 64)
        LogVehicleResourceManagerFinalizeSnapshot(object, "after", hit);
    return result;
}

char __fastcall HookedManufacturerResourceSlotActive(void* self, void* edx,
                                                        int slotIndex)
{
    if (!g_manufacturerResourceSlotActive)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t slotIds[12]{};
    uint32_t readableMask = 0;
    uint32_t matchingSlot = 0xFFFFFFFFu;

    // sub_373F70 scans twelve records: this+0x2C, then one record every 0x30 bytes.
    for (uint32_t i = 0; i < 12; ++i) {
        if (ReadU32(object + 0x2C + static_cast<uintptr_t>(i) * 0x30,
                    slotIds[i])) {
            readableMask |= (1u << i);
            if (slotIds[i] == static_cast<uint32_t>(slotIndex))
                matchingSlot = i;
        } else {
            slotIds[i] = 0xFFFFFFFFu;
        }
    }

    const char result = g_manufacturerResourceSlotActive(self, slotIndex);
    const uint32_t hit =
        g_manufacturerResourceSlotActiveHits.fetch_add(1, std::memory_order_relaxed) + 1;

    // sub_30C580 calls this continuously while the menu is active.
    // A bounded sample is enough to capture the slot layout without log flooding.
    if (hit <= 64) {
        LOGF("[addon][manufacturer-resource-active] hit=%u self=%p caller=%08X requested=%08X result=%u matchingSlot=%u readableMask=%03X slots={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}",
             hit, self, static_cast<uint32_t>(caller),
             static_cast<uint32_t>(slotIndex),
             static_cast<unsigned>(static_cast<uint8_t>(result)),
             matchingSlot, readableMask,
             slotIds[0], slotIds[1], slotIds[2], slotIds[3],
             slotIds[4], slotIds[5], slotIds[6], slotIds[7],
             slotIds[8], slotIds[9], slotIds[10], slotIds[11]);
    }
    return result;
}

int __fastcall HookedManufacturerResourceBuild(void* self, void* edx)
{
    if (!g_manufacturerResourceBuild)
        return 0;

    struct ResourceBuildSnapshot {
        uint32_t managerIndex = 0;
        uint32_t mainKey = 0;
        uint32_t selectedKey = 0;
        uint32_t resourceIndex = 0;
        uint32_t stateMachine = 0;
        uint32_t selectedHeader = 0;
        uint32_t selectedOffset = 0;
        uint32_t globalKey = 0;
        uint8_t flag2E7A = 0;
        uint8_t flag2E7E = 0;
        uint8_t flag2E7F = 0;
        uint8_t flag2E80 = 0;
        uint8_t flag2E81 = 0;
        uint8_t flag2E90 = 0;
        uint8_t flag2E91 = 0;
        uint32_t stateA = 0;
        uint32_t stateB = 0;
        uint32_t stateADC = 0;
        uint32_t stateAE4 = 0;
        uint32_t stateAF4 = 0;
        uint32_t stateAF8 = 0;
        uint8_t stateAE8 = 0;
        uint32_t stateBDC = 0;
        uint32_t stateBE4 = 0;
        uint32_t stateBF4 = 0;
        uint32_t stateBF8 = 0;
        uint8_t stateBE8 = 0;
        uint32_t descriptorEntry = 0;
        uint32_t descriptorKey18 = 0;
        uint32_t descriptorAux08C = 0;
        uint32_t descriptorType1C = 0;
        uint32_t classificationObject = 0;
        uint32_t classificationTypeD8 = 0;
        uint32_t classificationType130 = 0;
        uint8_t classificationReady = 0;
    };

    const uintptr_t manager = reinterpret_cast<uintptr_t>(self);
    const auto capture = [manager](ResourceBuildSnapshot& snapshot) {
        ReadU32(manager, snapshot.managerIndex);
        ReadU32(manager + 0x2CE0, snapshot.mainKey);
        ReadU32(manager + 0x2CE4, snapshot.selectedKey);
        ReadU32(manager + 0x2CFC, snapshot.resourceIndex);
        ReadU32(manager + 0x2D0C, snapshot.stateMachine);
        ReadU32(manager + 0x2D10, snapshot.selectedHeader);
        ReadU32(manager + 0x2D14, snapshot.selectedOffset);
        ReadU8(manager + 0x2E7A, snapshot.flag2E7A);
        ReadU8(manager + 0x2E7E, snapshot.flag2E7E);
        ReadU8(manager + 0x2E7F, snapshot.flag2E7F);
        ReadU8(manager + 0x2E80, snapshot.flag2E80);
        ReadU8(manager + 0x2E81, snapshot.flag2E81);
        ReadU8(manager + 0x2E90, snapshot.flag2E90);
        ReadU8(manager + 0x2E91, snapshot.flag2E91);
        ReadU32(0x010C58C4, snapshot.globalKey);
        ReadU32(manager + 0x04, snapshot.stateA);
        ReadU32(manager + 0x08, snapshot.stateB);

        if (snapshot.stateA) {
            const uintptr_t stateA = static_cast<uintptr_t>(snapshot.stateA);
            ReadU32(stateA + 0xDC, snapshot.stateADC);
            ReadU32(stateA + 0xE4, snapshot.stateAE4);
            ReadU8(stateA + 0xE8, snapshot.stateAE8);
            ReadU32(stateA + 0xF4, snapshot.stateAF4);
            ReadU32(stateA + 0xF8, snapshot.stateAF8);

            uint32_t chunk = 0;
            if (snapshot.stateAF4 &&
                ReadU32(static_cast<uintptr_t>(snapshot.stateAF4) + 0x28, chunk) &&
                chunk && snapshot.stateAF8 < 0x10000000u) {
                const uintptr_t entry = static_cast<uintptr_t>(chunk) + snapshot.stateAF8;
                if (ReadableRange(entry, 0x90)) {
                    snapshot.descriptorEntry = static_cast<uint32_t>(entry);
                    ReadU32(entry + 0x18, snapshot.descriptorKey18);
                    ReadU32(entry + 0x1C, snapshot.descriptorType1C);
                    ReadU32(entry + 0x8C, snapshot.descriptorAux08C);
                }
            }
        }

        // sub_2E4EA0 classifies a resource by comparing its entry+0x1C
        // value against the active global resource IDs at +0xD8 and +0x130.
        // Capture the exact operands so the 2E90 gate can be understood
        // without guessing or forcing the flag.
        uint32_t globalRoot = 0;
        uint32_t globalOffset = 0;
        uint32_t globalContainer = 0;
        uint32_t globalEntry = 0;
        uint32_t globalEntryOffset = 0;
        uint32_t globalResourceBase = 0;
        const uint32_t maxAddress = std::numeric_limits<uint32_t>::max();
        if (ReadU32(0x010EDAC0, globalRoot) &&
            ReadU32(0x010EDAC4, globalOffset) &&
            globalRoot <= maxAddress - 0x28 &&
            ReadU32(static_cast<uintptr_t>(globalRoot) + 0x28, globalContainer)) {
            const uint64_t slot64 = static_cast<uint64_t>(globalContainer) +
                                    static_cast<uint64_t>(globalOffset) + 0x24;
            if (slot64 <= static_cast<uint64_t>(maxAddress) - 8) {
                const uintptr_t slot = static_cast<uintptr_t>(slot64);
                if (ReadU32(slot, globalEntry) &&
                    ReadU32(slot + 4, globalEntryOffset) &&
                    globalEntry <= maxAddress - 0x28 &&
                    ReadU32(static_cast<uintptr_t>(globalEntry) + 0x28,
                            globalResourceBase)) {
                    const uint64_t classObject64 =
                        static_cast<uint64_t>(globalResourceBase) +
                        static_cast<uint64_t>(globalEntryOffset);
                    if (classObject64 <=
                        static_cast<uint64_t>(maxAddress) - 0x130) {
                        snapshot.classificationObject =
                            static_cast<uint32_t>(classObject64);
                        const uintptr_t classObject =
                            static_cast<uintptr_t>(snapshot.classificationObject);
                        if (ReadU32(classObject + 0xD8,
                                    snapshot.classificationTypeD8) &&
                            ReadU32(classObject + 0x130,
                                    snapshot.classificationType130)) {
                            snapshot.classificationReady = 1;
                        }
                    }
                }
            }
        }

        if (snapshot.stateB) {
            const uintptr_t stateB = static_cast<uintptr_t>(snapshot.stateB);
            ReadU32(stateB + 0xDC, snapshot.stateBDC);
            ReadU32(stateB + 0xE4, snapshot.stateBE4);
            ReadU8(stateB + 0xE8, snapshot.stateBE8);
            ReadU32(stateB + 0xF4, snapshot.stateBF4);
            ReadU32(stateB + 0xF8, snapshot.stateBF8);
        }
    };

    ResourceBuildSnapshot before{};
    capture(before);
    const int result = g_manufacturerResourceBuild(self);
    ResourceBuildSnapshot after{};
    capture(after);

    const uint32_t hit =
        g_manufacturerResourceBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        const auto logSnapshot = [hit, self, result](const char* phase,
                                                     const ResourceBuildSnapshot& snap) {
            LOGF("[addon][manufacturer-resource-build] hit=%u phase=%s self=%p result=%d managerIndex=%08X mainKey=%08X selectedKey=%08X resourceIndex=%08X stateMachine=%08X flags={2E7A:%u,2E7E:%u,2E7F:%u,2E80:%u,2E81:%u,2E90:%u,2E91:%u} selectedHeader=%08X selectedOffset=%08X globalKey=%08X",
                 hit, phase, self, result, snap.managerIndex, snap.mainKey,
                 snap.selectedKey, snap.resourceIndex, snap.stateMachine,
                 static_cast<unsigned>(snap.flag2E7A),
                 static_cast<unsigned>(snap.flag2E7E),
                 static_cast<unsigned>(snap.flag2E7F),
                 static_cast<unsigned>(snap.flag2E80),
                 static_cast<unsigned>(snap.flag2E81),
                 static_cast<unsigned>(snap.flag2E90),
                 static_cast<unsigned>(snap.flag2E91),
                 snap.selectedHeader, snap.selectedOffset, snap.globalKey);
            LOGF("[addon][manufacturer-resource-build] hit=%u phase=%s stateA=%08X dc=%08X e4=%08X e8=%u f4=%08X f8=%08X descriptorEntry=%08X descriptorKey18=%08X descriptorType1C=%08X descriptorAux08C=%08X",
                 hit, phase, snap.stateA, snap.stateADC, snap.stateAE4,
                 static_cast<unsigned>(snap.stateAE8), snap.stateAF4, snap.stateAF8,
                 snap.descriptorEntry, snap.descriptorKey18, snap.descriptorType1C,
                 snap.descriptorAux08C);
            LOGF("[addon][manufacturer-resource-build] hit=%u phase=%s classifierReady=%u classObject=%08X expectedD8=%08X expected130=%08X typeMatches={D8:%u,130:%u}",
                 hit, phase, static_cast<unsigned>(snap.classificationReady),
                 snap.classificationObject, snap.classificationTypeD8,
                 snap.classificationType130,
                 static_cast<unsigned>(snap.classificationReady &&
                     snap.descriptorType1C == snap.classificationTypeD8),
                 static_cast<unsigned>(snap.classificationReady &&
                     snap.descriptorType1C == snap.classificationType130));
            LOGF("[addon][manufacturer-resource-build] hit=%u phase=%s stateB=%08X dc=%08X e4=%08X e8=%u f4=%08X f8=%08X",
                 hit, phase, snap.stateB, snap.stateBDC, snap.stateBE4,
                 static_cast<unsigned>(snap.stateBE8), snap.stateBF4, snap.stateBF8);
        };
        logSnapshot("before", before);
        logSnapshot("after", after);
    }
    return result;
}

char __fastcall HookedEasyDriveContextRefresh(void* self, void* edx)
{
    if (!g_easyDriveContextRefresh)
        return 0;

    struct StateSnapshot {
        uint32_t pointer = 0;
        uint32_t d8 = 0;
        uint32_t dc = 0;
        uint32_t e0 = 0;
        uint32_t e4 = 0;
        uint32_t f4 = 0;
        uint32_t f8 = 0;
        uint8_t e8 = 0;
        uint8_t e9 = 0;
    };

    struct ContextSnapshot {
        uint32_t contextIndex = 0;
        uint32_t mainKey = 0;
        uint32_t selectedKey = 0;
        uint32_t resourceIndex = 0;
        uint32_t selectedHeader = 0;
        uint32_t selectedOffset = 0;
        uint32_t stateMachine = 0;
        uint8_t transitionFlag = 0;
        uint8_t initFlag = 0;
        StateSnapshot stateA;
        StateSnapshot stateB;
    };

    const uintptr_t manager = reinterpret_cast<uintptr_t>(self);
    const auto captureState = [](uint32_t pointer) {
        StateSnapshot state{};
        state.pointer = pointer;
        if (!pointer)
            return state;

        const uintptr_t object = static_cast<uintptr_t>(pointer);
        ReadU32(object + 0xD8, state.d8);
        ReadU32(object + 0xDC, state.dc);
        ReadU32(object + 0xE0, state.e0);
        ReadU32(object + 0xE4, state.e4);
        ReadU8(object + 0xE8, state.e8);
        ReadU8(object + 0xE9, state.e9);
        ReadU32(object + 0xF4, state.f4);
        ReadU32(object + 0xF8, state.f8);
        return state;
    };
    const auto captureContext = [&](uintptr_t object) {
        ContextSnapshot snapshot{};
        uint32_t stateA = 0, stateB = 0;
        ReadU32(object, snapshot.contextIndex);
        ReadU32(object + 0x2CE0, snapshot.mainKey);
        ReadU32(object + 0x2CE4, snapshot.selectedKey);
        ReadU32(object + 0x2CFC, snapshot.resourceIndex);
        ReadU32(object + 0x2D0C, snapshot.stateMachine);
        ReadU32(object + 0x2D10, snapshot.selectedHeader);
        ReadU32(object + 0x2D14, snapshot.selectedOffset);
        ReadU8(object + 0x2E7E, snapshot.transitionFlag);
        ReadU8(object + 0x2E7F, snapshot.initFlag);
        ReadU32(object + 0x04, stateA);
        ReadU32(object + 0x08, stateB);
        snapshot.stateA = captureState(stateA);
        snapshot.stateB = captureState(stateB);
        return snapshot;
    };

    const ContextSnapshot before = captureContext(manager);
    const char result = g_easyDriveContextRefresh(self);
    const ContextSnapshot after = captureContext(manager);

    const uint32_t hit =
        g_easyDriveContextRefreshHits.fetch_add(1, std::memory_order_relaxed) + 1;

    // Log the first calls and every new before/after state combination, rather
    // than emitting a line on every frame while the menu remains idle.
    uint64_t signature = 1469598103934665603ull;
    const auto mix = [&signature](uint32_t value) {
        signature ^= value;
        signature *= 1099511628211ull;
    };
    mix(static_cast<uint32_t>(manager));
    const auto mixState = [&mix](const StateSnapshot& state) {
        mix(state.pointer); mix(state.d8); mix(state.dc); mix(state.e0); mix(state.e4);
        mix(state.e8); mix(state.e9); mix(state.f4); mix(state.f8);
    };
    const auto mixContext = [&mix, &mixState](const ContextSnapshot& snapshot) {
        mix(snapshot.contextIndex); mix(snapshot.mainKey); mix(snapshot.selectedKey);
        mix(snapshot.resourceIndex); mix(snapshot.selectedHeader); mix(snapshot.selectedOffset);
        mix(snapshot.stateMachine); mix(snapshot.transitionFlag); mix(snapshot.initFlag);
        mixState(snapshot.stateA); mixState(snapshot.stateB);
    };
    mixContext(before);
    mixContext(after);

    bool shouldLog = hit <= 24;
    if (!shouldLog) {
        static std::mutex logMutex;
        static std::unordered_set<uint64_t> loggedSnapshots;
        std::lock_guard<std::mutex> lock(logMutex);
        if (loggedSnapshots.size() < 512)
            shouldLog = loggedSnapshots.insert(signature).second;
    }

    if (shouldLog) {
        const auto logState = [](const char* label, const StateSnapshot& state) {
            LOGF("[addon][easy-drive-context-tick] %s ptr=%08X d8=%08X dc=%08X e0=%08X e4=%08X e8=%u e9=%u f4=%08X f8=%08X",
                 label, state.pointer, state.d8, state.dc, state.e0, state.e4,
                 static_cast<unsigned>(state.e8), static_cast<unsigned>(state.e9),
                 state.f4, state.f8);
        };

        LOGF("[addon][easy-drive-context-tick] hit=%u phase=before self=%p contextIndex=%08X mainKey=%08X selectedKey=%08X resourceIndex=%08X stateMachine=%08X transition=%u init=%u selectedHeader=%08X selectedOffset=%08X",
             hit, self, before.contextIndex, before.mainKey, before.selectedKey,
             before.resourceIndex, before.stateMachine,
             static_cast<unsigned>(before.transitionFlag),
             static_cast<unsigned>(before.initFlag),
             before.selectedHeader, before.selectedOffset);
        logState("before-A", before.stateA);
        logState("before-B", before.stateB);

        LOGF("[addon][easy-drive-context-tick] hit=%u phase=after result=%d self=%p contextIndex=%08X mainKey=%08X selectedKey=%08X resourceIndex=%08X stateMachine=%08X transition=%u init=%u selectedHeader=%08X selectedOffset=%08X",
             hit, static_cast<int>(result), self, after.contextIndex, after.mainKey,
             after.selectedKey, after.resourceIndex, after.stateMachine,
             static_cast<unsigned>(after.transitionFlag),
             static_cast<unsigned>(after.initFlag),
             after.selectedHeader, after.selectedOffset);
        logState("after-A", after.stateA);
        logState("after-B", after.stateB);
    }

    return result;
}

char __fastcall HookedVehicleListLoader(void* self, void* edx)
{
    if (!g_vehicleListLoader)
        return 0;

    const char result = g_vehicleListLoader(self, edx);
    static std::atomic<uint32_t> loaderCalls{0};
    const uint32_t call = loaderCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t manager = reinterpret_cast<uintptr_t>(self);
    const uintptr_t list = manager ? manager + kVehicleListOffset : 0;
    if (call <= 64) {
        LOGF("[addon][loader] call=%u result=%d self=%p list=%p",
             call, static_cast<int>(result), self, reinterpret_cast<void*>(list));
    }

    // Do not stop after the first successful load: the game can construct more
    // than one VehicleManager/VehicleList instance (e.g. front-end and gameplay).
    // Ensure() tracks every patched list pointer and leaves already patched lists
    // untouched. Serialize calls so two managers cannot race while being expanded.
    if (result) {
        static std::mutex injectionMutex;
        std::lock_guard<std::mutex> injectionLock(injectionMutex);
        if (!Ensure(self)) {
            static std::atomic<uint32_t> failures{0};
            const uint32_t failure = failures.fetch_add(1, std::memory_order_relaxed) + 1;
            if (failure <= 32) {
                LOGF("[addon][loader] ensure failed call=%u failure=%u manager=%p list=%p",
                     call, failure, self, reinterpret_cast<void*>(list));
            }
        }
    }
    return result;
}

void InstallVehicleResourceDescriptorLookupTraceHooks(const lm_module_t& module)
{
    const lm_address_t commandEnqueueTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceCommandEnqueueRva);
    if (LM_SigScan(kVehicleResourceCommandEnqueueSignature, commandEnqueueTarget, 64) ==
        commandEnqueueTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(commandEnqueueTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceCommandEnqueueDescriptorTrace),
                        &trampoline)) {
            g_vehicleResourceCommandEnqueue =
                reinterpret_cast<VehicleResourceCommandEnqueueFn>(trampoline);
            LOGF("[addon] lightweight resource-descriptor trace arming hook installed target=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(commandEnqueueTarget)));
        } else {
            LOGF("[addon] lightweight resource-descriptor trace arming hook failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(commandEnqueueTarget)));
        }
    } else {
        LOGF("[addon] lightweight resource-descriptor trace arming signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(commandEnqueueTarget)));
    }

    const lm_address_t queue3ConsumeTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceQueue3ConsumeRva);
    if (LM_SigScan(kVehicleResourceQueue3ConsumeSignature, queue3ConsumeTarget, 64) ==
        queue3ConsumeTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(queue3ConsumeTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceQueue3DescriptorTrace),
                        &trampoline)) {
            g_vehicleResourceQueue3Consume =
                reinterpret_cast<VehicleResourceQueue3ConsumeFn>(trampoline);
            LOGF("[addon] lightweight resource-descriptor queue-3 trace hook installed target=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(queue3ConsumeTarget)));
        } else {
            LOGF("[addon] lightweight resource-descriptor queue-3 trace hook failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(queue3ConsumeTarget)));
        }
    } else {
        LOGF("[addon] lightweight resource-descriptor queue-3 signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(queue3ConsumeTarget)));
    }

    const lm_address_t bundleParseTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceBundleParseRva);
    if (LM_SigScan(kVehicleResourceBundleParseSignature, bundleParseTarget, 64) ==
        bundleParseTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(bundleParseTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceBundleParse),
                        &trampoline)) {
            g_vehicleResourceBundleParse =
                reinterpret_cast<VehicleResourceBundleParseFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-bundle-parse trace installed target=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(bundleParseTarget)));
        } else {
            LOGF("[addon] lightweight vehicle resource-bundle-parse trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(bundleParseTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-bundle-parse signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(bundleParseTarget)));
    }

    const lm_address_t recordInsertTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRecordInsertRva);
    if (LM_SigScan(kVehicleResourceRecordInsertSignature, recordInsertTarget, 64) ==
        recordInsertTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(recordInsertTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceRecordInsert),
                        &trampoline)) {
            g_vehicleResourceRecordInsert =
                reinterpret_cast<VehicleResourceRecordInsertFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-record-insert trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(recordInsertTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-record-insert trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(recordInsertTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-record-insert signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(recordInsertTarget)));
    }

    const lm_address_t slotResolveTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceSlotResolveRva);
    if (LM_SigScan(kVehicleResourceSlotResolveSignature, slotResolveTarget, 64) ==
        slotResolveTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(slotResolveTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceSlotResolve),
                        &trampoline)) {
            g_vehicleResourceSlotResolve =
                reinterpret_cast<VehicleResourceSlotResolveFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-slot-resolve trace installed target=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(slotResolveTarget)));
        } else {
            LOGF("[addon] lightweight vehicle resource-slot-resolve trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(slotResolveTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-slot-resolve signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(slotResolveTarget)));
    }

    const lm_address_t descriptorLookupTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceDescriptorLookupRva);
    if (LM_SigScan(kVehicleResourceDescriptorLookupSignature, descriptorLookupTarget, 64) ==
        descriptorLookupTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(descriptorLookupTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceDescriptorLookup),
                        &trampoline)) {
            g_vehicleResourceDescriptorLookup =
                reinterpret_cast<VehicleResourceDescriptorLookupFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-descriptor-lookup trace installed target=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(descriptorLookupTarget)));
        } else {
            LOGF("[addon] lightweight vehicle resource-descriptor-lookup trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(descriptorLookupTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-descriptor-lookup signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(descriptorLookupTarget)));
    }

    // Trace the selected request at dequeue time. This function is known
    // to run on the active ADDON path (state 2 -> 6), so this probe does not
    // depend on identifying the insertion-side virtual method.
    const lm_address_t requestQueueDequeueTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRequestQueueDequeueRva);
    if (LM_SigScan(kVehicleResourceRequestQueueDequeueSignature,
                   requestQueueDequeueTarget, 64) == requestQueueDequeueTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(requestQueueDequeueTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceRequestQueueDequeue),
                        &trampoline)) {
            g_vehicleResourceRequestQueueDequeue =
                reinterpret_cast<VehicleResourceRequestQueueDequeueFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-request-dequeue trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(requestQueueDequeueTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-request-dequeue trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(requestQueueDequeueTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-request-dequeue signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(requestQueueDequeueTarget)));
    }

    // Capture the incoming 0xE8 request before it is copied into the
    // priority queue consumed by sub_6DEB20. This is filtered to vehicle BNDLs.
    const lm_address_t requestQueueEnqueueTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRequestQueueEnqueueRva);
    if (LM_SigScan(kVehicleResourceRequestQueueEnqueueSignature,
                   requestQueueEnqueueTarget, 64) == requestQueueEnqueueTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(requestQueueEnqueueTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceRequestQueueEnqueue),
                        &trampoline)) {
            g_vehicleResourceRequestQueueEnqueue =
                reinterpret_cast<VehicleResourceRequestQueueEnqueueFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-request-queue trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(requestQueueEnqueueTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-request-queue trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(requestQueueEnqueueTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-request-queue signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(requestQueueEnqueueTarget)));
    }

    // Trace the producer of this+0x355 first. It derives that byte from
    // this+0x234 (bit 0x40 when mode==0) before the state-machine branches.
    const lm_address_t prepareTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourcePrepareRva);
    if (LM_SigScan(kVehicleResourcePrepareSignature, prepareTarget, 64) == prepareTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(prepareTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourcePrepare),
                        &trampoline)) {
            g_vehicleResourcePrepare = reinterpret_cast<VehicleResourcePrepareFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-prepare trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(prepareTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-prepare trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(prepareTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-prepare signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(prepareTarget)));
    }

    // Install the component resolver before the state-machine wrapper so its
    // trampoline is ready before the wrapper enables the thread-local filter.
    const lm_address_t recordResolveTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRecordResolveRva);
    if (LM_SigScan(kVehicleResourceRecordResolveSignature, recordResolveTarget, 64) ==
        recordResolveTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(recordResolveTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceRecordResolve),
                        &trampoline)) {
            g_vehicleResourceRecordResolve =
                reinterpret_cast<VehicleResourceRecordResolveFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-component-resolve trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(recordResolveTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-component-resolve trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(recordResolveTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-component-resolve signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(recordResolveTarget)));
    }

    const lm_address_t stateMachineTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceStateMachineRva);
    if (LM_SigScan(kVehicleResourceStateMachineSignature, stateMachineTarget, 64) ==
        stateMachineTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(stateMachineTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceStateMachine),
                        &trampoline)) {
            g_vehicleResourceStateMachine =
                reinterpret_cast<VehicleResourceStateMachineFn>(trampoline);
            LOGF("[addon] lightweight vehicle resource-state trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(stateMachineTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-state trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(stateMachineTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-state signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(stateMachineTarget)));
    }

    const lm_address_t completionTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceCompletionRva);
    if (LM_SigScan(kVehicleResourceCompletionSignature, completionTarget, 64) ==
        completionTarget) {
        lm_address_t completionTrampoline = 0;
        if (LM_HookCode(completionTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceCompletion),
                        &completionTrampoline)) {
            g_vehicleResourceCompletion =
                reinterpret_cast<VehicleResourceCompletionFn>(completionTrampoline);
            LOGF("[addon] lightweight vehicle resource-completion trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(completionTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(completionTrampoline)));
        } else {
            LOGF("[addon] lightweight vehicle resource-completion trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(completionTarget)));
        }
    } else {
        LOGF("[addon] lightweight vehicle resource-completion signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(completionTarget)));
    }

    // Install a low-overhead queue-pump wrapper for the ADDON manager only.
    // The full queue snapshots remain exclusive to AddonDiagnostics.
    const lm_address_t queuePumpTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceQueuePumpRva);
    if (LM_SigScan(kVehicleResourceQueuePumpSignature, queuePumpTarget, 64) ==
        queuePumpTarget) {
        lm_address_t trampoline = 0;
        if (LM_HookCode(queuePumpTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceQueuePumpAddonTrace),
                        &trampoline)) {
            g_vehicleResourceQueuePump =
                reinterpret_cast<VehicleResourceQueuePumpFn>(trampoline);
            LOGF("[addon] lightweight ADDON resource-queue-pump component trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(queuePumpTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight ADDON resource-queue-pump component trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(queuePumpTarget)));
        }
    } else {
        LOGF("[addon] lightweight ADDON resource-queue-pump signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(queuePumpTarget)));
    }
}

void InstallVehicleContextTraceHooks(const lm_module_t& module)
{
    const lm_address_t vehicleResourceRequestTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRequestRva);
    if (LM_SigScan(kVehicleResourceRequestSignature,
                   vehicleResourceRequestTarget, 64) == vehicleResourceRequestTarget) {
        lm_address_t vehicleResourceRequestTrampoline = 0;
        if (LM_HookCode(vehicleResourceRequestTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceRequest),
                        &vehicleResourceRequestTrampoline)) {
            g_vehicleResourceRequest =
                reinterpret_cast<VehicleResourceRequestFn>(vehicleResourceRequestTrampoline);
            LOGF("[addon] vehicle resource-request probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRequestTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRequestTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-request probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRequestTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-request probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRequestTarget)));
    }

    const lm_address_t vehicleContextUpdateTarget =
        static_cast<lm_address_t>(module.base + kVehicleContextUpdateRva);
    if (LM_SigScan(kVehicleContextUpdateSignature,
                   vehicleContextUpdateTarget, 64) == vehicleContextUpdateTarget) {
        lm_address_t vehicleContextUpdateTrampoline = 0;
        if (LM_HookCode(vehicleContextUpdateTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleContextUpdate),
                        &vehicleContextUpdateTrampoline)) {
            g_vehicleContextUpdate =
                reinterpret_cast<VehicleContextUpdateFn>(vehicleContextUpdateTrampoline);
            LOGF("[addon] vehicle context-update probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleContextUpdateTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleContextUpdateTrampoline)));
        } else {
            LOGF("[addon] vehicle context-update probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleContextUpdateTarget)));
        }
    } else {
        LOGF("[addon] vehicle context-update probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleContextUpdateTarget)));
    }

    const lm_address_t vehicleLoadSchedulerTarget =
        static_cast<lm_address_t>(module.base + kVehicleLoadSchedulerRva);
    if (LM_SigScan(kVehicleLoadSchedulerSignature,
                   vehicleLoadSchedulerTarget, 64) == vehicleLoadSchedulerTarget) {
        lm_address_t vehicleLoadSchedulerTrampoline = 0;
        if (LM_HookCode(vehicleLoadSchedulerTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleLoadScheduler),
                        &vehicleLoadSchedulerTrampoline)) {
            g_vehicleLoadScheduler =
                reinterpret_cast<VehicleLoadSchedulerFn>(vehicleLoadSchedulerTrampoline);
            LOGF("[addon] vehicle load-scheduler probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleLoadSchedulerTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleLoadSchedulerTrampoline)));
        } else {
            LOGF("[addon] vehicle load-scheduler probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleLoadSchedulerTarget)));
        }
    } else {
        LOGF("[addon] vehicle load-scheduler probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleLoadSchedulerTarget)));
    }
    const lm_address_t secondaryStreamCallbackTarget =
        static_cast<lm_address_t>(module.base + kVehicleSecondaryStreamCallbackRva);
    if (LM_SigScan(kVehicleSecondaryStreamCallbackSignature,
                   secondaryStreamCallbackTarget, 64) ==
        secondaryStreamCallbackTarget) {
        lm_address_t secondaryStreamCallbackTrampoline = 0;
        if (LM_HookCode(secondaryStreamCallbackTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleSecondaryStreamCallback),
                        &secondaryStreamCallbackTrampoline)) {
            g_vehicleSecondaryStreamCallback =
                reinterpret_cast<VehicleSecondaryStreamCallbackFn>(
                    secondaryStreamCallbackTrampoline);
            LOGF("[addon] vehicle secondary-stream-callback probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(secondaryStreamCallbackTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(secondaryStreamCallbackTrampoline)));
        } else {
            LOGF("[addon] vehicle secondary-stream-callback probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(secondaryStreamCallbackTarget)));
        }
    } else {
        LOGF("[addon] vehicle secondary-stream-callback probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(secondaryStreamCallbackTarget)));
    }

    const lm_address_t vehicleResourceCallbackTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceCallbackRva);
    if (LM_SigScan(kVehicleResourceCallbackSignature,
                   vehicleResourceCallbackTarget, 64) ==
        vehicleResourceCallbackTarget) {
        lm_address_t vehicleResourceCallbackTrampoline = 0;
        if (LM_HookCode(vehicleResourceCallbackTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceCallback),
                        &vehicleResourceCallbackTrampoline)) {
            g_vehicleResourceCallback =
                reinterpret_cast<VehicleResourceCallbackFn>(
                    vehicleResourceCallbackTrampoline);
            LOGF("[addon] vehicle resource-callback probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCallbackTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCallbackTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-callback probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCallbackTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-callback probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCallbackTarget)));
    }
}


void InstallVehicleResourceQueue2TraceHooks(const lm_module_t& module)
{
    // Keep only the targeted ADDON work-event instrumentation enabled in the
    // lightweight path. The broader queue/event probes remain diagnostics-only.
    const lm_address_t vehicleResourceRingAEnqueueTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRingAEnqueueRva);
    if (LM_SigScan(kVehicleResourceRingAEnqueueSignature,
                   vehicleResourceRingAEnqueueTarget, 64) ==
        vehicleResourceRingAEnqueueTarget) {
        lm_address_t vehicleResourceRingAEnqueueTrampoline = 0;
        if (LM_HookCode(vehicleResourceRingAEnqueueTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceRingAEnqueue),
                        &vehicleResourceRingAEnqueueTrampoline)) {
            g_vehicleResourceRingAEnqueue =
                reinterpret_cast<VehicleResourceRingAEnqueueFn>(
                    vehicleResourceRingAEnqueueTrampoline);
            LOGF("[addon] vehicle resource ring-A enqueue probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRingAEnqueueTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRingAEnqueueTrampoline)));
        } else {
            LOGF("[addon] vehicle resource ring-A enqueue probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRingAEnqueueTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource ring-A enqueue signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRingAEnqueueTarget)));
    }


    const lm_address_t vehicleResourceNameHashTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceNameHashRva);
    if (LM_SigScan(kVehicleResourceNameHashSignature,
                   vehicleResourceNameHashTarget, 64) ==
        vehicleResourceNameHashTarget) {
        lm_address_t vehicleResourceNameHashTrampoline = 0;
        if (LM_HookCode(vehicleResourceNameHashTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceNameHash),
                        &vehicleResourceNameHashTrampoline)) {
            g_vehicleResourceNameHash =
                reinterpret_cast<VehicleResourceNameHashFn>(
                    vehicleResourceNameHashTrampoline);
            LOGF("[addon] targeted resource-name CRC32 trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceNameHashTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceNameHashTrampoline)));
        } else {
            LOGF("[addon] targeted resource-name CRC32 trace failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceNameHashTarget)));
        }
    } else {
        LOGF("[addon] targeted resource-name CRC32 signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceNameHashTarget)));
    }

    const lm_address_t vehicleResourceQueue2KeyLookupTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceQueue2KeyLookupRva);
    if (LM_SigScan(kVehicleResourceQueue2KeyLookupSignature,
                   vehicleResourceQueue2KeyLookupTarget, 64) ==
        vehicleResourceQueue2KeyLookupTarget) {
        lm_address_t vehicleResourceQueue2KeyLookupTrampoline = 0;
        if (LM_HookCode(vehicleResourceQueue2KeyLookupTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceQueue2KeyLookup),
                        &vehicleResourceQueue2KeyLookupTrampoline)) {
            g_vehicleResourceQueue2KeyLookup =
                reinterpret_cast<VehicleResourceQueue2KeyLookupFn>(
                    vehicleResourceQueue2KeyLookupTrampoline);
            LOGF("[addon] vehicle resource-queue2-key-lookup probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2KeyLookupTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2KeyLookupTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-queue2-key-lookup probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2KeyLookupTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-queue2-key-lookup probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2KeyLookupTarget)));
    }

    const lm_address_t vehicleResourceQueue2ConsumeTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceQueue2ConsumeRva);
    if (LM_SigScan(kVehicleResourceQueue2ConsumeSignature,
                   vehicleResourceQueue2ConsumeTarget, 64) ==
        vehicleResourceQueue2ConsumeTarget) {
        lm_address_t vehicleResourceQueue2ConsumeTrampoline = 0;
        if (LM_HookCode(vehicleResourceQueue2ConsumeTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceQueue2Consume),
                        &vehicleResourceQueue2ConsumeTrampoline)) {
            g_vehicleResourceQueue2Consume =
                reinterpret_cast<VehicleResourceQueue2ConsumeFn>(
                    vehicleResourceQueue2ConsumeTrampoline);
            LOGF("[addon] vehicle resource-queue2-consume probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2ConsumeTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2ConsumeTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-queue2-consume probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2ConsumeTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-queue2-consume probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue2ConsumeTarget)));
    }

}

DWORD WINAPI InstallVehicleListHook(LPVOID parameter)
{
    const uintptr_t options = reinterpret_cast<uintptr_t>(parameter);
    const bool enableDiagnostics = (options & 0x1) != 0;
    const bool enableDescriptorLookupTrace = (options & 0x2) != 0;
    const bool enableVehicleContextTrace = (options & 0x4) != 0;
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

    if (!enableDiagnostics) {
        const lm_address_t coreVehicleFilterContainsTarget =
            static_cast<lm_address_t>(module.base + kVehicleFilterContainsVehicleIdRva);
        if (LM_SigScan(kVehicleFilterContainsVehicleIdSignature,
                       coreVehicleFilterContainsTarget, 64) ==
            coreVehicleFilterContainsTarget) {
            lm_address_t coreVehicleFilterContainsTrampoline = 0;
            if (LM_HookCode(coreVehicleFilterContainsTarget,
                            reinterpret_cast<lm_address_t>(&HookedVehicleFilterContains),
                            &coreVehicleFilterContainsTrampoline)) {
                g_vehicleFilterContains =
                    reinterpret_cast<VehicleFilterContainsFn>(coreVehicleFilterContainsTrampoline);
                LOGF("[addon] VehicleFilter ContainsVehicleId core hook installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterContainsTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterContainsTrampoline)));
            } else {
                LOGF("[addon] VehicleFilter ContainsVehicleId core hook installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterContainsTarget)));
            }
        } else {
            LOGF("[addon] VehicleFilter ContainsVehicleId core signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterContainsTarget)));
        }

        lm_address_t coreVehicleListLoaderTrampoline = 0;
        if (!LM_HookCode(target,
                         reinterpret_cast<lm_address_t>(&HookedVehicleListLoader),
                         &coreVehicleListLoaderTrampoline)) {
            LOGF("[addon] could not hook VehicleList loader at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
            return 0;
        }
        g_vehicleListLoader =
            reinterpret_cast<VehicleListLoaderFn>(coreVehicleListLoaderTrampoline);
        LOGF("[addon] VehicleList loader core hook installed target=%p trampoline=%p; broad diagnostic probes disabled",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
             reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleListLoaderTrampoline)));
        if (enableDescriptorLookupTrace)
            InstallVehicleResourceDescriptorLookupTraceHooks(module);
        if (enableVehicleContextTrace)
            InstallVehicleContextTraceHooks(module);
        InstallVehicleResourceQueue2TraceHooks(module);
        return 0;
    }

    // Hook the exact ManufacturerList linear lookup observed in the live .text
    // window. If EasyDrive asks for TEST MANUFACTURER, this logs both the input
    // ID and the record pointer returned by the game's own lookup routine.
    const lm_address_t manufacturerTarget =
        static_cast<lm_address_t>(module.base + kManufacturerFindByIdRva);
    if (LM_SigScan(kManufacturerFindByIdSignature, manufacturerTarget, 64) == manufacturerTarget) {
        lm_address_t manufacturerTrampoline = 0;
        if (LM_HookCode(manufacturerTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerFindById),
                        &manufacturerTrampoline)) {
            g_manufacturerFindById =
                reinterpret_cast<ManufacturerFindByIdFn>(manufacturerTrampoline);
            LOGF("[addon] ManufacturerList FindById hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerTrampoline)));
        } else {
            LOGF("[addon] ManufacturerList FindById hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerList FindById signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerTarget)));
    }

    const lm_address_t manufacturerIndexTarget =
        static_cast<lm_address_t>(module.base + kManufacturerFindIndexByIdRva);
    if (LM_SigScan(kManufacturerFindIndexByIdSignature,
                   manufacturerIndexTarget, 64) == manufacturerIndexTarget) {
        lm_address_t manufacturerIndexTrampoline = 0;
        if (LM_HookCode(manufacturerIndexTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerFindIndexById),
                        &manufacturerIndexTrampoline)) {
            g_manufacturerFindIndexById =
                reinterpret_cast<ManufacturerFindIndexByIdFn>(manufacturerIndexTrampoline);
            LOGF("[addon] ManufacturerList FindIndexById hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerIndexTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerIndexTrampoline)));
        } else {
            LOGF("[addon] ManufacturerList FindIndexById hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerIndexTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerList FindIndexById signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerIndexTarget)));
    }

    const lm_address_t vehicleFindIndexTarget =
        static_cast<lm_address_t>(module.base + kVehicleFindIndexByIdRva);
    if (LM_SigScan(kVehicleFindIndexByIdSignature, vehicleFindIndexTarget, 64) == vehicleFindIndexTarget) {
        lm_address_t vehicleFindIndexTrampoline = 0;
        if (LM_HookCode(vehicleFindIndexTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleFindIndexById),
                        &vehicleFindIndexTrampoline)) {
            g_vehicleFindIndexById =
                reinterpret_cast<VehicleFindIndexByIdFn>(vehicleFindIndexTrampoline);
            LOGF("[addon] VehicleList FindVehicleIndexById hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindIndexTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindIndexTrampoline)));
        } else {
            LOGF("[addon] VehicleList FindVehicleIndexById hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindIndexTarget)));
        }
    } else {
        LOGF("[addon] VehicleList FindVehicleIndexById signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindIndexTarget)));
    }

    const lm_address_t vehicleFindEntryTarget =
        static_cast<lm_address_t>(module.base + kVehicleFindEntryByIdRva);
    if (LM_SigScan(kVehicleFindEntryByIdSignature, vehicleFindEntryTarget, 64) == vehicleFindEntryTarget) {
        lm_address_t vehicleFindEntryTrampoline = 0;
        if (LM_HookCode(vehicleFindEntryTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleFindEntryById),
                        &vehicleFindEntryTrampoline)) {
            g_vehicleFindEntryById =
                reinterpret_cast<VehicleFindEntryByIdFn>(vehicleFindEntryTrampoline);
            LOGF("[addon] VehicleList FindVehicleEntryById hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindEntryTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindEntryTrampoline)));
        } else {
            LOGF("[addon] VehicleList FindVehicleEntryById hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindEntryTarget)));
        }
    } else {
        LOGF("[addon] VehicleList FindVehicleEntryById signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFindEntryTarget)));
    }

    const lm_address_t vehicleFilterContainsTarget =
        static_cast<lm_address_t>(module.base + kVehicleFilterContainsVehicleIdRva);
    if (LM_SigScan(kVehicleFilterContainsVehicleIdSignature,
                   vehicleFilterContainsTarget, 64) == vehicleFilterContainsTarget) {
        lm_address_t vehicleFilterContainsTrampoline = 0;
        if (LM_HookCode(vehicleFilterContainsTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleFilterContains),
                        &vehicleFilterContainsTrampoline)) {
            g_vehicleFilterContains =
                reinterpret_cast<VehicleFilterContainsFn>(vehicleFilterContainsTrampoline);
            LOGF("[addon] VehicleFilter ContainsVehicleId hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterContainsTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterContainsTrampoline)));
        } else {
            LOGF("[addon] VehicleFilter ContainsVehicleId hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterContainsTarget)));
        }
    } else {
        LOGF("[addon] VehicleFilter ContainsVehicleId signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterContainsTarget)));
    }

    const lm_address_t vehicleFilterAvailableTarget =
        static_cast<lm_address_t>(module.base + kVehicleFilterIsVehicleAvailableRva);
    if (LM_SigScan(kVehicleFilterIsVehicleAvailableSignature,
                   vehicleFilterAvailableTarget, 66) == vehicleFilterAvailableTarget) {
        lm_address_t vehicleFilterAvailableTrampoline = 0;
        if (LM_HookCode(vehicleFilterAvailableTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleFilterIsAvailable),
                        &vehicleFilterAvailableTrampoline)) {
            g_vehicleFilterIsAvailable =
                reinterpret_cast<VehicleFilterIsAvailableFn>(vehicleFilterAvailableTrampoline);
            LOGF("[addon] VehicleFilter IsVehicleAvailable hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterAvailableTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterAvailableTrampoline)));
        } else {
            LOGF("[addon] VehicleFilter IsVehicleAvailable hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterAvailableTarget)));
        }
    } else {
        LOGF("[addon] VehicleFilter IsVehicleAvailable signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleFilterAvailableTarget)));
    }

    const lm_address_t vehicleAvailabilityWrapperTarget =
        static_cast<lm_address_t>(module.base + kVehicleAvailabilityWrapperRva);
    if (LM_SigScan(kVehicleAvailabilityWrapperSignature,
                   vehicleAvailabilityWrapperTarget, 64) ==
        vehicleAvailabilityWrapperTarget) {
        lm_address_t vehicleAvailabilityWrapperTrampoline = 0;
        if (LM_HookCode(vehicleAvailabilityWrapperTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleAvailabilityWrapper),
                        &vehicleAvailabilityWrapperTrampoline)) {
            g_vehicleAvailabilityWrapper =
                reinterpret_cast<VehicleAvailabilityWrapperFn>(vehicleAvailabilityWrapperTrampoline);
            LOGF("[addon] Vehicle availability-wrapper hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleAvailabilityWrapperTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleAvailabilityWrapperTrampoline)));
        } else {
            LOGF("[addon] Vehicle availability-wrapper hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleAvailabilityWrapperTarget)));
        }
    } else {
        LOGF("[addon] Vehicle availability-wrapper signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleAvailabilityWrapperTarget)));
    }

    const lm_address_t changeCarActionTarget =
        static_cast<lm_address_t>(module.base + kChangeCarActionRva);
    if (LM_SigScan(kChangeCarActionSignature, changeCarActionTarget, 64) ==
        changeCarActionTarget) {
        lm_address_t changeCarActionTrampoline = 0;
        if (LM_HookCode(changeCarActionTarget,
                        reinterpret_cast<lm_address_t>(&HookedChangeCarAction),
                        &changeCarActionTrampoline)) {
            g_changeCarAction =
                reinterpret_cast<ChangeCarActionFn>(changeCarActionTrampoline);
            LOGF("[addon] Change Car action hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTrampoline)));
        } else {
            LOGF("[addon] Change Car action hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTarget)));
        }
    } else {
        LOGF("[addon] Change Car action signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTarget)));
    }

    const lm_address_t changeCarSelectionTarget =
        static_cast<lm_address_t>(module.base + kChangeCarSelectionRva);
    if (LM_SigScan(kChangeCarSelectionSignature, changeCarSelectionTarget, 64) ==
        changeCarSelectionTarget) {
        lm_address_t changeCarSelectionTrampoline = 0;
        if (LM_HookCode(changeCarSelectionTarget,
                        reinterpret_cast<lm_address_t>(&HookedChangeCarSelection),
                        &changeCarSelectionTrampoline)) {
            g_changeCarSelection =
                reinterpret_cast<ChangeCarSelectionFn>(changeCarSelectionTrampoline);
            LOGF("[addon] Change Car selection hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTrampoline)));
        } else {
            LOGF("[addon] Change Car selection hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTarget)));
        }
    } else {
        LOGF("[addon] Change Car selection signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTarget)));
    }

    const lm_address_t changeCarCandidateValueTarget =
        static_cast<lm_address_t>(module.base + kChangeCarCandidateValueRva);
    if (LM_SigScan(kChangeCarCandidateValueSignature,
                   changeCarCandidateValueTarget, 64) == changeCarCandidateValueTarget) {
        lm_address_t changeCarCandidateValueTrampoline = 0;
        if (LM_HookCode(changeCarCandidateValueTarget,
                        reinterpret_cast<lm_address_t>(&HookedChangeCarCandidateValue),
                        &changeCarCandidateValueTrampoline)) {
            g_changeCarCandidateValue =
                reinterpret_cast<ChangeCarCandidateValueFn>(changeCarCandidateValueTrampoline);
            LOGF("[addon] Change Car candidate-value hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTrampoline)));
        } else {
            LOGF("[addon] Change Car candidate-value hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTarget)));
        }
    } else {
        LOGF("[addon] Change Car candidate-value signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTarget)));
    }

    InstallVehicleContextTraceHooks(module);
    InstallVehicleResourceQueue2TraceHooks(module);

    const lm_address_t vehicleResourceManagerFinalizeTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceManagerFinalizeRva);
    if (LM_SigScan(kVehicleResourceManagerFinalizeSignature,
                   vehicleResourceManagerFinalizeTarget, 64) ==
        vehicleResourceManagerFinalizeTarget) {
        lm_address_t vehicleResourceManagerFinalizeTrampoline = 0;
        if (LM_HookCode(vehicleResourceManagerFinalizeTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceManagerFinalize),
                        &vehicleResourceManagerFinalizeTrampoline)) {
            g_vehicleResourceManagerFinalize =
                reinterpret_cast<VehicleResourceManagerFinalizeFn>(
                    vehicleResourceManagerFinalizeTrampoline);
            LOGF("[addon] vehicle resource-manager-finalize probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceManagerFinalizeTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceManagerFinalizeTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-manager-finalize probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceManagerFinalizeTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-manager-finalize probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceManagerFinalizeTarget)));
    }

    const lm_address_t vehicleResourceLookupTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceLookupRva);
    if (LM_SigScan(kVehicleResourceLookupSignature, vehicleResourceLookupTarget, 64) ==
        vehicleResourceLookupTarget) {
        lm_address_t vehicleResourceLookupTrampoline = 0;
        if (LM_HookCode(vehicleResourceLookupTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceLookup),
                        &vehicleResourceLookupTrampoline)) {
            g_vehicleResourceLookup =
                reinterpret_cast<VehicleResourceLookupFn>(vehicleResourceLookupTrampoline);
            LOGF("[addon] vehicle resource-lookup probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceLookupTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceLookupTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-lookup probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceLookupTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-lookup probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceLookupTarget)));
    }

    const lm_address_t vehicleResourceStateMachineTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceStateMachineRva);
    if (LM_SigScan(kVehicleResourceStateMachineSignature,
                   vehicleResourceStateMachineTarget, 64) ==
        vehicleResourceStateMachineTarget) {
        lm_address_t vehicleResourceStateMachineTrampoline = 0;
        if (LM_HookCode(vehicleResourceStateMachineTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceStateMachine),
                        &vehicleResourceStateMachineTrampoline)) {
            g_vehicleResourceStateMachine =
                reinterpret_cast<VehicleResourceStateMachineFn>(
                    vehicleResourceStateMachineTrampoline);
            LOGF("[addon] vehicle resource-state probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceStateMachineTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceStateMachineTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-state probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceStateMachineTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-state probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceStateMachineTarget)));
    }

    const lm_address_t vehicleResourceRecordResolveTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceRecordResolveRva);
    if (LM_SigScan(kVehicleResourceRecordResolveSignature,
                   vehicleResourceRecordResolveTarget, 64) ==
        vehicleResourceRecordResolveTarget) {
        lm_address_t vehicleResourceRecordResolveTrampoline = 0;
        if (LM_HookCode(vehicleResourceRecordResolveTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceRecordResolve),
                        &vehicleResourceRecordResolveTrampoline)) {
            g_vehicleResourceRecordResolve =
                reinterpret_cast<VehicleResourceRecordResolveFn>(
                    vehicleResourceRecordResolveTrampoline);
            LOGF("[addon] vehicle resource-component-resolve probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRecordResolveTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRecordResolveTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-component-resolve probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRecordResolveTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-component-resolve probe signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceRecordResolveTarget)));
    }

    const lm_address_t vehicleResourceEventPumpTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceEventPumpRva);
    if (LM_SigScan(kVehicleResourceEventPumpSignature,
                   vehicleResourceEventPumpTarget, 64) ==
        vehicleResourceEventPumpTarget) {
        lm_address_t vehicleResourceEventPumpTrampoline = 0;
        if (LM_HookCode(vehicleResourceEventPumpTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceEventPump),
                        &vehicleResourceEventPumpTrampoline)) {
            g_vehicleResourceEventPump =
                reinterpret_cast<VehicleResourceEventPumpFn>(
                    vehicleResourceEventPumpTrampoline);
            LOGF("[addon] vehicle resource-event-pump probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceEventPumpTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceEventPumpTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-event-pump probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceEventPumpTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-event-pump signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceEventPumpTarget)));
    }

    const lm_address_t vehicleResourceCommandEnqueueTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceCommandEnqueueRva);
    if (LM_SigScan(kVehicleResourceCommandEnqueueSignature,
                   vehicleResourceCommandEnqueueTarget, 64) ==
        vehicleResourceCommandEnqueueTarget) {
        lm_address_t vehicleResourceCommandEnqueueTrampoline = 0;
        if (LM_HookCode(vehicleResourceCommandEnqueueTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceCommandEnqueue),
                        &vehicleResourceCommandEnqueueTrampoline)) {
            g_vehicleResourceCommandEnqueue =
                reinterpret_cast<VehicleResourceCommandEnqueueFn>(
                    vehicleResourceCommandEnqueueTrampoline);
            LOGF("[addon] vehicle resource-command-enqueue probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCommandEnqueueTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCommandEnqueueTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-command-enqueue probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCommandEnqueueTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-command-enqueue signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceCommandEnqueueTarget)));
    }


    const lm_address_t vehicleResourceQueuePumpTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceQueuePumpRva);
    if (LM_SigScan(kVehicleResourceQueuePumpSignature,
                   vehicleResourceQueuePumpTarget, 64) ==
        vehicleResourceQueuePumpTarget) {
        lm_address_t vehicleResourceQueuePumpTrampoline = 0;
        if (LM_HookCode(vehicleResourceQueuePumpTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceQueuePump),
                        &vehicleResourceQueuePumpTrampoline)) {
            g_vehicleResourceQueuePump =
                reinterpret_cast<VehicleResourceQueuePumpFn>(
                    vehicleResourceQueuePumpTrampoline);
            LOGF("[addon] vehicle resource-queue-pump probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueuePumpTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueuePumpTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-queue-pump probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueuePumpTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-queue-pump signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueuePumpTarget)));
    }

    const lm_address_t vehicleResourceQueue3ConsumeTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceQueue3ConsumeRva);
    if (LM_SigScan(kVehicleResourceQueue3ConsumeSignature,
                   vehicleResourceQueue3ConsumeTarget, 64) ==
        vehicleResourceQueue3ConsumeTarget) {
        lm_address_t vehicleResourceQueue3ConsumeTrampoline = 0;
        if (LM_HookCode(vehicleResourceQueue3ConsumeTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceQueue3Consume),
                        &vehicleResourceQueue3ConsumeTrampoline)) {
            g_vehicleResourceQueue3Consume =
                reinterpret_cast<VehicleResourceQueue3ConsumeFn>(
                    vehicleResourceQueue3ConsumeTrampoline);
            LOGF("[addon] vehicle resource-queue3-consume probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue3ConsumeTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue3ConsumeTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-queue3-consume probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue3ConsumeTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-queue3-consume signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceQueue3ConsumeTarget)));
    }

    const lm_address_t vehicleResourceDescriptorLookupTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceDescriptorLookupRva);
    if (LM_SigScan(kVehicleResourceDescriptorLookupSignature,
                   vehicleResourceDescriptorLookupTarget, 64) ==
        vehicleResourceDescriptorLookupTarget) {
        lm_address_t vehicleResourceDescriptorLookupTrampoline = 0;
        if (LM_HookCode(vehicleResourceDescriptorLookupTarget,
                        reinterpret_cast<lm_address_t>(
                            &HookedVehicleResourceDescriptorLookup),
                        &vehicleResourceDescriptorLookupTrampoline)) {
            g_vehicleResourceDescriptorLookup =
                reinterpret_cast<VehicleResourceDescriptorLookupFn>(
                    vehicleResourceDescriptorLookupTrampoline);
            LOGF("[addon] vehicle resource-descriptor-lookup trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(
                     static_cast<uintptr_t>(vehicleResourceDescriptorLookupTarget)),
                 reinterpret_cast<void*>(
                     static_cast<uintptr_t>(vehicleResourceDescriptorLookupTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-descriptor-lookup trace installation failed at %p",
                 reinterpret_cast<void*>(
                     static_cast<uintptr_t>(vehicleResourceDescriptorLookupTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-descriptor-lookup signature mismatch at %p",
             reinterpret_cast<void*>(
                 static_cast<uintptr_t>(vehicleResourceDescriptorLookupTarget)));
    }

    const lm_address_t vehicleResourceFollowupEnqueueTarget =
        static_cast<lm_address_t>(module.base + kVehicleResourceFollowupEnqueueRva);
    if (LM_SigScan(kVehicleResourceFollowupEnqueueSignature,
                   vehicleResourceFollowupEnqueueTarget, 64) ==
        vehicleResourceFollowupEnqueueTarget) {
        lm_address_t vehicleResourceFollowupEnqueueTrampoline = 0;
        if (LM_HookCode(vehicleResourceFollowupEnqueueTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleResourceFollowupEnqueue),
                        &vehicleResourceFollowupEnqueueTrampoline)) {
            g_vehicleResourceFollowupEnqueue =
                reinterpret_cast<VehicleResourceFollowupEnqueueFn>(
                    vehicleResourceFollowupEnqueueTrampoline);
            LOGF("[addon] vehicle resource-followup-enqueue probe installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceFollowupEnqueueTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceFollowupEnqueueTrampoline)));
        } else {
            LOGF("[addon] vehicle resource-followup-enqueue probe installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceFollowupEnqueueTarget)));
        }
    } else {
        LOGF("[addon] vehicle resource-followup-enqueue signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleResourceFollowupEnqueueTarget)));
    }

    const lm_address_t manufacturerResourceBuildTarget =
        static_cast<lm_address_t>(module.base + kManufacturerResourceBuildRva);
    if (LM_SigScan(kManufacturerResourceBuildSignature,
                   manufacturerResourceBuildTarget, 64) == manufacturerResourceBuildTarget) {
        lm_address_t manufacturerResourceBuildTrampoline = 0;
        if (LM_HookCode(manufacturerResourceBuildTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerResourceBuild),
                        &manufacturerResourceBuildTrampoline)) {
            g_manufacturerResourceBuild =
                reinterpret_cast<ManufacturerResourceBuildFn>(manufacturerResourceBuildTrampoline);
            LOGF("[addon] Manufacturer resource-build hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceBuildTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceBuildTrampoline)));
        } else {
            LOGF("[addon] Manufacturer resource-build hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceBuildTarget)));
        }
    } else {
        LOGF("[addon] Manufacturer resource-build signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceBuildTarget)));
    }

    const lm_address_t manufacturerResourceSlotActiveTarget =
        static_cast<lm_address_t>(module.base + kManufacturerResourceSlotActiveRva);
    if (LM_SigScan(kManufacturerResourceSlotActiveSignature,
                   manufacturerResourceSlotActiveTarget, 64) ==
        manufacturerResourceSlotActiveTarget) {
        lm_address_t manufacturerResourceSlotActiveTrampoline = 0;
        if (LM_HookCode(manufacturerResourceSlotActiveTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerResourceSlotActive),
                        &manufacturerResourceSlotActiveTrampoline)) {
            g_manufacturerResourceSlotActive =
                reinterpret_cast<ManufacturerResourceSlotActiveFn>(
                    manufacturerResourceSlotActiveTrampoline);
            LOGF("[addon] Manufacturer resource-active hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSlotActiveTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSlotActiveTrampoline)));
        } else {
            LOGF("[addon] Manufacturer resource-active hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSlotActiveTarget)));
        }
    } else {
        LOGF("[addon] Manufacturer resource-active signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSlotActiveTarget)));
    }

    const lm_address_t easyDriveContextRefreshTarget =
        static_cast<lm_address_t>(module.base + kEasyDriveContextRefreshRva);
    if (LM_SigScan(kEasyDriveContextRefreshSignature,
                   easyDriveContextRefreshTarget, 64) == easyDriveContextRefreshTarget) {
        lm_address_t easyDriveContextRefreshTrampoline = 0;
        if (LM_HookCode(easyDriveContextRefreshTarget,
                        reinterpret_cast<lm_address_t>(&HookedEasyDriveContextRefresh),
                        &easyDriveContextRefreshTrampoline)) {
            g_easyDriveContextRefresh =
                reinterpret_cast<EasyDriveContextRefreshFn>(easyDriveContextRefreshTrampoline);
            LOGF("[addon] EasyDrive context-refresh hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveContextRefreshTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveContextRefreshTrampoline)));
        } else {
            LOGF("[addon] EasyDrive context-refresh hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveContextRefreshTarget)));
        }
    } else {
        LOGF("[addon] EasyDrive context-refresh signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveContextRefreshTarget)));
    }

    const lm_address_t groupBuildTarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupBuildRva);
    if (LM_SigScan(kManufacturerGroupBuildSignature, groupBuildTarget, 64) == groupBuildTarget) {
        lm_address_t groupBuildTrampoline = 0;
        if (LM_HookCode(groupBuildTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupBuild),
                        &groupBuildTrampoline)) {
            g_manufacturerGroupBuild =
                reinterpret_cast<ManufacturerGroupBuildFn>(groupBuildTrampoline);
            LOGF("[addon] ManufacturerGroup Build hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupBuildTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupBuildTrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup Build hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupBuildTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup Build signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupBuildTarget)));
    }

    const lm_address_t groupUpdateATarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupUpdateARva);
    if (LM_SigScan(kManufacturerGroupUpdateASignature, groupUpdateATarget, 64) == groupUpdateATarget) {
        lm_address_t groupUpdateATrampoline = 0;
        if (LM_HookCode(groupUpdateATarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupUpdateA),
                        &groupUpdateATrampoline)) {
            g_manufacturerGroupUpdateA =
                reinterpret_cast<ManufacturerGroupUpdateFn>(groupUpdateATrampoline);
            LOGF("[addon] ManufacturerGroup Update-A hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateATarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateATrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup Update-A hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateATarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup Update-A signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateATarget)));
    }

    const lm_address_t groupUpdateBTarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupUpdateBRva);
    if (LM_SigScan(kManufacturerGroupUpdateBSignature, groupUpdateBTarget, 64) == groupUpdateBTarget) {
        lm_address_t groupUpdateBTrampoline = 0;
        if (LM_HookCode(groupUpdateBTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupUpdateB),
                        &groupUpdateBTrampoline)) {
            g_manufacturerGroupUpdateB =
                reinterpret_cast<ManufacturerGroupUpdateFn>(groupUpdateBTrampoline);
            LOGF("[addon] ManufacturerGroup Update-B hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateBTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateBTrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup Update-B hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateBTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup Update-B signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupUpdateBTarget)));
    }

    const lm_address_t groupGateTarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupGateContainsRva);
    if (LM_SigScan(kManufacturerGroupGateContainsSignature, groupGateTarget, 64) == groupGateTarget) {
        lm_address_t groupGateTrampoline = 0;
        if (LM_HookCode(groupGateTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupGateContains),
                        &groupGateTrampoline)) {
            g_manufacturerGroupGateContains =
                reinterpret_cast<ManufacturerGroupGateContainsFn>(groupGateTrampoline);
            LOGF("[addon] ManufacturerGroup gate hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupGateTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupGateTrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup gate hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupGateTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup gate signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupGateTarget)));
    }

    const lm_address_t groupDirtyConditionalTarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupDirtyConditionalRva);
    if (LM_SigScan(kManufacturerGroupDirtyConditionalSignature,
                   groupDirtyConditionalTarget, 64) == groupDirtyConditionalTarget) {
        lm_address_t groupDirtyConditionalTrampoline = 0;
        if (LM_HookCode(groupDirtyConditionalTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupDirtyConditional),
                        &groupDirtyConditionalTrampoline)) {
            g_manufacturerGroupDirtyConditional =
                reinterpret_cast<ManufacturerGroupDirtyConditionalFn>(groupDirtyConditionalTrampoline);
            LOGF("[addon] ManufacturerGroup conditional-dirty hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtyConditionalTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtyConditionalTrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup conditional-dirty hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtyConditionalTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup conditional-dirty signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtyConditionalTarget)));
    }

    const lm_address_t groupDirtySetTarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupDirtySetRva);
    if (LM_SigScan(kManufacturerGroupDirtySetSignature,
                   groupDirtySetTarget, 64) == groupDirtySetTarget) {
        lm_address_t groupDirtySetTrampoline = 0;
        if (LM_HookCode(groupDirtySetTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupDirtySet),
                        &groupDirtySetTrampoline)) {
            g_manufacturerGroupDirtySet =
                reinterpret_cast<ManufacturerGroupDirtySetFn>(groupDirtySetTrampoline);
            LOGF("[addon] ManufacturerGroup dirty-set hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtySetTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtySetTrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup dirty-set hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtySetTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup dirty-set signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupDirtySetTarget)));
    }

    const lm_address_t manufacturerStateInitializeTarget =
        static_cast<lm_address_t>(module.base + kManufacturerStateInitializeRva);
    if (LM_SigScan(kManufacturerStateInitializeSignature,
                   manufacturerStateInitializeTarget, 64) == manufacturerStateInitializeTarget) {
        lm_address_t manufacturerStateInitializeTrampoline = 0;
        if (LM_HookCode(manufacturerStateInitializeTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerStateInitialize),
                        &manufacturerStateInitializeTrampoline)) {
            g_manufacturerStateInitialize =
                reinterpret_cast<ManufacturerStateInitializeFn>(manufacturerStateInitializeTrampoline);
            LOGF("[addon] Manufacturer state-initialize hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerStateInitializeTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerStateInitializeTrampoline)));
        } else {
            LOGF("[addon] Manufacturer state-initialize hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerStateInitializeTarget)));
        }
    } else {
        LOGF("[addon] Manufacturer state-initialize signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerStateInitializeTarget)));
    }

    const lm_address_t manufacturerContextUpdateTarget =
        static_cast<lm_address_t>(module.base + kManufacturerContextUpdateRva);
    if (LM_SigScan(kManufacturerContextUpdateSignature,
                   manufacturerContextUpdateTarget, 64) == manufacturerContextUpdateTarget) {
        lm_address_t manufacturerContextUpdateTrampoline = 0;
        if (LM_HookCode(manufacturerContextUpdateTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerContextUpdate),
                        &manufacturerContextUpdateTrampoline)) {
            g_manufacturerContextUpdate =
                reinterpret_cast<ManufacturerContextUpdateFn>(manufacturerContextUpdateTrampoline);
            LOGF("[addon] Manufacturer context-update hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerContextUpdateTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerContextUpdateTrampoline)));
        } else {
            LOGF("[addon] Manufacturer context-update hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerContextUpdateTarget)));
        }
    } else {
        LOGF("[addon] Manufacturer context-update signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerContextUpdateTarget)));
    }

    const lm_address_t manufacturerResourceSelectTarget =
        static_cast<lm_address_t>(module.base + kManufacturerResourceSelectRva);
    if (LM_SigScan(kManufacturerResourceSelectSignature,
                   manufacturerResourceSelectTarget, 64) == manufacturerResourceSelectTarget) {
        lm_address_t manufacturerResourceSelectTrampoline = 0;
        if (LM_HookCode(manufacturerResourceSelectTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerResourceSelect),
                        &manufacturerResourceSelectTrampoline)) {
            g_manufacturerResourceSelect =
                reinterpret_cast<ManufacturerResourceSelectFn>(manufacturerResourceSelectTrampoline);
            LOGF("[addon] Manufacturer resource-select hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSelectTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSelectTrampoline)));
        } else {
            LOGF("[addon] Manufacturer resource-select hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSelectTarget)));
        }
    } else {
        LOGF("[addon] Manufacturer resource-select signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(manufacturerResourceSelectTarget)));
    }

    const lm_address_t vehicleMenuRefreshTarget =
        static_cast<lm_address_t>(module.base + kVehicleMenuRefreshRva);
    if (LM_SigScan(kVehicleMenuRefreshSignature, vehicleMenuRefreshTarget, 64) ==
        vehicleMenuRefreshTarget) {
        lm_address_t vehicleMenuRefreshTrampoline = 0;
        if (LM_HookCode(vehicleMenuRefreshTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleMenuRefresh),
                        &vehicleMenuRefreshTrampoline)) {
            g_vehicleMenuRefresh =
                reinterpret_cast<VehicleMenuRefreshFn>(vehicleMenuRefreshTrampoline);
            LOGF("[addon] Vehicle menu-refresh hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTrampoline)));
        } else {
            LOGF("[addon] Vehicle menu-refresh hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTarget)));
        }
    } else {
        LOGF("[addon] Vehicle menu-refresh signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTarget)));
    }

    const lm_address_t resourceComponentFindTarget =
        static_cast<lm_address_t>(module.base + kResourceComponentFindRva);
    if (LM_SigScan(kResourceComponentFindSignature,
                   resourceComponentFindTarget, 64) == resourceComponentFindTarget) {
        lm_address_t resourceComponentFindTrampoline = 0;
        if (LM_HookCode(resourceComponentFindTarget,
                        reinterpret_cast<lm_address_t>(&HookedResourceComponentFind),
                        &resourceComponentFindTrampoline)) {
            g_resourceComponentFind =
                reinterpret_cast<ResourceComponentFindFn>(resourceComponentFindTrampoline);
            LOGF("[addon] Resource component-find hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(resourceComponentFindTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(resourceComponentFindTrampoline)));
        } else {
            LOGF("[addon] Resource component-find hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(resourceComponentFindTarget)));
        }
    } else {
        LOGF("[addon] Resource component-find signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(resourceComponentFindTarget)));
    }

    const lm_address_t groupStateEnableTarget =
        static_cast<lm_address_t>(module.base + kManufacturerGroupStateEnableRva);
    if (LM_SigScan(kManufacturerGroupStateEnableSignature,
                   groupStateEnableTarget, 64) == groupStateEnableTarget) {
        lm_address_t groupStateEnableTrampoline = 0;
        if (LM_HookCode(groupStateEnableTarget,
                        reinterpret_cast<lm_address_t>(&HookedManufacturerGroupStateEnable),
                        &groupStateEnableTrampoline)) {
            g_manufacturerGroupStateEnable =
                reinterpret_cast<ManufacturerGroupStateEnableFn>(groupStateEnableTrampoline);
            LOGF("[addon] ManufacturerGroup state-enable hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupStateEnableTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupStateEnableTrampoline)));
        } else {
            LOGF("[addon] ManufacturerGroup state-enable hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(groupStateEnableTarget)));
        }
    } else {
        LOGF("[addon] ManufacturerGroup state-enable signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(groupStateEnableTarget)));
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

void Init(bool enableDiagnostics, bool enableDescriptorLookupTrace,
          bool enableVehicleContextTrace)
{
    g_enableDiagnostics.store(enableDiagnostics, std::memory_order_relaxed);
    const uintptr_t options =
        (enableDiagnostics ? 0x1u : 0u) |
        (enableDescriptorLookupTrace ? 0x2u : 0u) |
        (enableVehicleContextTrace ? 0x4u : 0u);
    LPVOID parameter = reinterpret_cast<LPVOID>(options);
    if (HANDLE thread = CreateThread(nullptr, 0, InstallVehicleListHook, parameter, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[addon] failed to create VehicleList hook installer thread (error=%lu)", GetLastError());
}

} // namespace vehiclelist_addon
