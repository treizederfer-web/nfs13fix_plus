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
constexpr uint32_t kManufacturerRootCategoryMarker = 0x00002AA1;
constexpr uint32_t kAddonManufacturerNameStringId = 2366055;
constexpr uint32_t kAddonVehicleNameStringId = 2366056;
constexpr uint32_t kAddonVehicleDescriptionStringId = 2366057;
constexpr uint32_t kAddonSwapCarStringId = 2366058; // "SWAP CAR" EasyDrive child label

// Addresses are RVAs relative to the main NFS13.exe image base (normally 0x400000).
constexpr uintptr_t kHeapRootGlobalRva = 0x00DA272C; // absolute IDA VA 0x011A272C
constexpr uintptr_t kHeapContextOffset = 0x000273A0;
constexpr uintptr_t kGameAllocatorRva = 0x008C7230;  // sub_CC7230, thread-safe heap wrapper

// First in-game proof only: clone one known working stock vehicle's metadata and model bundles.
constexpr uint32_t kDonorVehicleId = 435169;
constexpr uint32_t kAddonTestVehicleId = 2000000001; // positive signed ID; append only if > final vanilla ID
constexpr bool kEnableCarSwapDetailedTracing = false; // keep expensive per-tick diagnostics off by default
constexpr bool kEnableCarSwapJackspotDiagnostics = true; // narrow Jack Spot path trace; no candidate-per-tick hook
constexpr bool kEnableCarSwapActionTrace = true; // bounded event/phase traces only; avoid per-candidate tracing
constexpr uint32_t kAddonTestSecondVehicleId = 2000000002;
constexpr uint32_t kAddonSecondVehicleNameStringId = 2366059;
constexpr uint32_t kAddonSecondVehicleDescriptionStringId = 2366060;

struct AddonDefinition {
    uint32_t vehicleId;
    uint32_t manufacturerId;
    uint32_t donorVehicleId;
    uint32_t vehicleNameStringId;
    uint32_t vehicleDescriptionStringId;
};

constexpr AddonDefinition kAddonDefinitions[] = {
    {kAddonTestVehicleId, kAddonTestManufacturerId, kDonorVehicleId,
     kAddonVehicleNameStringId, kAddonVehicleDescriptionStringId},
    {kAddonTestSecondVehicleId, kAddonTestManufacturerId, kDonorVehicleId,
     kAddonSecondVehicleNameStringId, kAddonSecondVehicleDescriptionStringId}
};
constexpr uint32_t kAddonDefinitionCount =
    static_cast<uint32_t>(sizeof(kAddonDefinitions) / sizeof(kAddonDefinitions[0]));
static_assert(kAddonDefinitionCount == 2,
              "Update the bounded ADDON CarSwap candidate table when changing this count.");

const AddonDefinition* FindAddonDefinition(uint32_t vehicleId)
{
    for (const AddonDefinition& definition : kAddonDefinitions) {
        if (definition.vehicleId == vehicleId)
            return &definition;
    }
    return nullptr;
}

bool IsAddonVehicleId(uint32_t vehicleId)
{
    return FindAddonDefinition(vehicleId) != nullptr;
}

bool IsAddonManufacturerId(uint32_t manufacturerId)
{
    for (const AddonDefinition& definition : kAddonDefinitions) {
        if (definition.manufacturerId == manufacturerId)
            return true;
    }
    return false;
}

uint32_t VehicleResourceNameKey(uint32_t vehicleId, const char* suffix)
{
    char name[64]{};
    std::snprintf(name, sizeof(name), "%u%s", vehicleId, suffix);
    uint32_t crc = 0xFFFFFFFFu;
    for (const unsigned char* p =
             reinterpret_cast<const unsigned char*>(name); *p; ++p) {
        crc ^= *p;
        for (uint32_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

uint32_t VehicleSoundKey(uint32_t vehicleId)
{
    return VehicleResourceNameKey(vehicleId, "_vehiclesound");
}

uint32_t CompetitorSoundKey(uint32_t vehicleId)
{
    return VehicleResourceNameKey(vehicleId, "_competitorsound");
}

const AddonDefinition* FindAddonDefinitionBySoundKey(uint32_t key)
{
    for (const AddonDefinition& definition : kAddonDefinitions) {
        if (VehicleSoundKey(definition.vehicleId) == key)
            return &definition;
    }
    return nullptr;
}

const AddonDefinition* FindAddonDefinitionByCompetitorSoundKey(uint32_t key)
{
    for (const AddonDefinition& definition : kAddonDefinitions) {
        if (CompetitorSoundKey(definition.vehicleId) == key)
            return &definition;
    }
    return nullptr;
}

bool IsAddonBundlePath(const char* path)
{
    if (!path)
        return false;
    for (const AddonDefinition& definition : kAddonDefinitions) {
        char prefix[32]{};
        std::snprintf(prefix, sizeof(prefix), "VEH_%u_", definition.vehicleId);
        if (std::strstr(path, prefix))
            return true;
    }
    return false;
}

// TEMPORARY, one-shot EasyDrive probe: initialize the target state from a known
// 0x45D55-bearing resource instead of the current 0x5F62F resource.
constexpr uint32_t kManufacturerProbeOriginalKey = 0x0005F62F;
constexpr uint32_t kManufacturerProbeCandidateKey = 0x0010FEAF; // resource-table index 31
// TEMPORARY, narrowly scoped validation: redirect only the captured EasyDrive
// state that was about to initialize 0x5F62F, then re-arm its native group refresh once.
constexpr bool kEnableManufacturerProbeRedirect = false;
// EXPERIMENT: retain the manufacturer-mode capability bit for the captured Solo
// state after its initial catalogue rebuild. This probes whether normal UI queries
// require E8 to remain enabled; process restart restores the game's original state.
constexpr bool kKeepManufacturerSoloCatalogGateOpenForProbe = false;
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
std::atomic<bool> g_enableLoadPerformanceTrace{false};
std::atomic<bool> g_enableAddonNOnlineFallback{false};

struct AddonLoadPerfCounters {
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> totalUs{0};
    std::atomic<uint64_t> maxUs{0};
};

AddonLoadPerfCounters g_perfBundleParse;
AddonLoadPerfCounters g_perfRecordInsert;
AddonLoadPerfCounters g_perfSlotResolve;
AddonLoadPerfCounters g_perfDescriptorLookup;
AddonLoadPerfCounters g_perfPrepare;
AddonLoadPerfCounters g_perfComponentResolve;
AddonLoadPerfCounters g_perfStateMachine;
AddonLoadPerfCounters g_perfCompletion;
AddonLoadPerfCounters g_perfQueue3Consume;
AddonLoadPerfCounters g_perfQueuePump;
AddonLoadPerfCounters g_perfQueue2Consume;
AddonLoadPerfCounters g_perfQueue2Lookup;
std::atomic<bool> g_perfSummaryLogged{false};

uint64_t LoadPerfCounter()
{
    LARGE_INTEGER value{};
    return QueryPerformanceCounter(&value)
        ? static_cast<uint64_t>(value.QuadPart) : 0;
}

uint64_t LoadPerfElapsedUs(uint64_t start)
{
    if (!start)
        return 0;
    const uint64_t end = LoadPerfCounter();
    if (end < start)
        return 0;
    static const uint64_t frequency = []() -> uint64_t {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value)
            ? static_cast<uint64_t>(value.QuadPart) : 0;
    }();
    return frequency ? ((end - start) * 1000000ull) / frequency : 0;
}

void RecordAddonLoadPerf(const char* operation, AddonLoadPerfCounters& counters,
                         uint64_t elapsedUs)
{
    const uint64_t call = counters.calls.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64_t total = counters.totalUs.fetch_add(elapsedUs, std::memory_order_relaxed) + elapsedUs;
    uint64_t maximum = counters.maxUs.load(std::memory_order_relaxed);
    while (elapsedUs > maximum &&
           !counters.maxUs.compare_exchange_weak(
               maximum, elapsedUs, std::memory_order_relaxed)) {
    }
    if (elapsedUs >= 2000) {
        LOGF("[addon][load-perf-slow] op=%s call=%llu elapsed_us=%llu accumulated_us=%llu",
             operation, static_cast<unsigned long long>(call),
             static_cast<unsigned long long>(elapsedUs),
             static_cast<unsigned long long>(total));
    }
}

void LogAddonLoadPerfSummary(const char* phase)
{
    LOGF("[addon][load-perf-summary] phase=%s bundle={%llu,%llu,%llu} insert={%llu,%llu,%llu} slot={%llu,%llu,%llu} descriptor={%llu,%llu,%llu} prepare={%llu,%llu,%llu} component={%llu,%llu,%llu} state={%llu,%llu,%llu} completion={%llu,%llu,%llu} queue3={%llu,%llu,%llu} pump={%llu,%llu,%llu} queue2={%llu,%llu,%llu} lookup={%llu,%llu,%llu}",
         phase,
         static_cast<unsigned long long>(g_perfBundleParse.calls.load()), static_cast<unsigned long long>(g_perfBundleParse.totalUs.load()), static_cast<unsigned long long>(g_perfBundleParse.maxUs.load()),
         static_cast<unsigned long long>(g_perfRecordInsert.calls.load()), static_cast<unsigned long long>(g_perfRecordInsert.totalUs.load()), static_cast<unsigned long long>(g_perfRecordInsert.maxUs.load()),
         static_cast<unsigned long long>(g_perfSlotResolve.calls.load()), static_cast<unsigned long long>(g_perfSlotResolve.totalUs.load()), static_cast<unsigned long long>(g_perfSlotResolve.maxUs.load()),
         static_cast<unsigned long long>(g_perfDescriptorLookup.calls.load()), static_cast<unsigned long long>(g_perfDescriptorLookup.totalUs.load()), static_cast<unsigned long long>(g_perfDescriptorLookup.maxUs.load()),
         static_cast<unsigned long long>(g_perfPrepare.calls.load()), static_cast<unsigned long long>(g_perfPrepare.totalUs.load()), static_cast<unsigned long long>(g_perfPrepare.maxUs.load()),
         static_cast<unsigned long long>(g_perfComponentResolve.calls.load()), static_cast<unsigned long long>(g_perfComponentResolve.totalUs.load()), static_cast<unsigned long long>(g_perfComponentResolve.maxUs.load()),
         static_cast<unsigned long long>(g_perfStateMachine.calls.load()), static_cast<unsigned long long>(g_perfStateMachine.totalUs.load()), static_cast<unsigned long long>(g_perfStateMachine.maxUs.load()),
         static_cast<unsigned long long>(g_perfCompletion.calls.load()), static_cast<unsigned long long>(g_perfCompletion.totalUs.load()), static_cast<unsigned long long>(g_perfCompletion.maxUs.load()),
         static_cast<unsigned long long>(g_perfQueue3Consume.calls.load()), static_cast<unsigned long long>(g_perfQueue3Consume.totalUs.load()), static_cast<unsigned long long>(g_perfQueue3Consume.maxUs.load()),
         static_cast<unsigned long long>(g_perfQueuePump.calls.load()), static_cast<unsigned long long>(g_perfQueuePump.totalUs.load()), static_cast<unsigned long long>(g_perfQueuePump.maxUs.load()),
         static_cast<unsigned long long>(g_perfQueue2Consume.calls.load()), static_cast<unsigned long long>(g_perfQueue2Consume.totalUs.load()), static_cast<unsigned long long>(g_perfQueue2Consume.maxUs.load()),
         static_cast<unsigned long long>(g_perfQueue2Lookup.calls.load()), static_cast<unsigned long long>(g_perfQueue2Lookup.totalUs.load()), static_cast<unsigned long long>(g_perfQueue2Lookup.maxUs.load()));
}
std::unordered_set<uintptr_t> g_installedLists;
std::atomic<bool> g_addonTestRowReady{false};
std::atomic<bool> g_manufacturerSoloGateOverrideUsed{false};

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

bool WriteMemoryChecked(uintptr_t address, const void* bytes, size_t size)
{
    if (!bytes || !ReadableRange(address, size))
        return false;
    DWORD oldProtection = 0;
    if (!ProtectWritable(address, size, oldProtection))
        return false;
    std::memcpy(reinterpret_cast<void*>(address), bytes, size);
    RestoreProtection(address, size, oldProtection);
    return true;
}

bool WriteU16Checked(uintptr_t address, uint16_t value)
{
    return WriteMemoryChecked(address, &value, sizeof(value));
}

bool WriteU32Checked(uintptr_t address, uint32_t value)
{
    return WriteMemoryChecked(address, &value, sizeof(value));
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
    if (!entryCount || entryCount > kMaxMappings - kAddonDefinitionCount ||
        mappingCount != entryCount) {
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

        if (IsAddonVehicleId(id))
            testIdFound = true;

        if (id == kDonorVehicleId && (flags & 0x10) != 0) {
            if (donorIndex == UINT32_MAX || liveryId == 0)
                donorIndex = i;
        }

        // The new row is appended; this must remain after the final vanilla row
        // according to the game's signed comparison in sub_433D50.
        if (i == entryCount - 1) {
            for (const AddonDefinition& definition : kAddonDefinitions) {
                if (signedId >= static_cast<int32_t>(definition.vehicleId)) {
                    LOGF("[addon] abort: ADDON ID %u is not greater than final vanilla ID %d",
                         definition.vehicleId, signedId);
                    return false;
                }
            }
        }
    }

    if (testIdFound) {
        LOGF("[addon] abort: one or more configured ADDON IDs already exist in the source VehicleList");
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

    const uint32_t newCount = entryCount + kAddonDefinitionCount;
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

    const uintptr_t donor = oldEntries + static_cast<uintptr_t>(donorIndex) * kEntrySize;
    const uint32_t defaultLiveryId = 0;
    for (uint32_t addonIndex = 0; addonIndex < kAddonDefinitionCount; ++addonIndex) {
        const AddonDefinition& definition = kAddonDefinitions[addonIndex];
        uint8_t* clonedEntry = reinterpret_cast<uint8_t*>(newEntries) +
            originalBytes + static_cast<size_t>(addonIndex) * kEntrySize;
        std::memcpy(clonedEntry, reinterpret_cast<const void*>(donor), kEntrySize);
        std::memcpy(clonedEntry + 0x00, &definition.vehicleId,
                    sizeof(definition.vehicleId));
        std::memcpy(clonedEntry + 0x04, &defaultLiveryId,
                    sizeof(defaultLiveryId));
        std::memcpy(clonedEntry + 0x08, &definition.vehicleNameStringId,
                    sizeof(definition.vehicleNameStringId));
        std::memcpy(clonedEntry + 0x0C, &definition.vehicleDescriptionStringId,
                    sizeof(definition.vehicleDescriptionStringId));
        std::memcpy(clonedEntry + 0x10, &definition.vehicleNameStringId,
                    sizeof(definition.vehicleNameStringId));
        std::memcpy(clonedEntry + 0x14, &definition.manufacturerId,
                    sizeof(definition.manufacturerId));
    }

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

    // Append one descriptor-zero mapping pair for each ADDON vehicle row.
    const uintptr_t mapTarget =
        list + kMappingTableOffset + static_cast<uintptr_t>(entryCount) * sizeof(MappingPair);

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
    for (uint32_t addonIndex = 0; addonIndex < kAddonDefinitionCount; ++addonIndex) {
        const MappingPair addedPair{0, entryCount + addonIndex};
        std::memcpy(reinterpret_cast<void*>(mapTarget +
            static_cast<uintptr_t>(addonIndex) * sizeof(MappingPair)),
            &addedPair, sizeof(addedPair));
    }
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
        verifyVehicleId == kAddonDefinitions[0].vehicleId &&
        verifyVehicleManufacturer == kAddonDefinitions[0].manufacturerId &&
        verifyManufacturerId == kAddonTestManufacturerId &&
        verifyManufacturerName == kAddonManufacturerNameStringId &&
        verifyMapDescriptor == 0 &&
        verifyMapLocal == entryCount;
    bool allAddonRowsVerified = readbackOk;
    for (uint32_t addonIndex = 0;
         allAddonRowsVerified && addonIndex < kAddonDefinitionCount;
         ++addonIndex) {
        const uintptr_t row = verifyVehicle +
            static_cast<uintptr_t>(addonIndex) * kEntrySize;
        const uintptr_t mapping = mapTarget +
            static_cast<uintptr_t>(addonIndex) * sizeof(MappingPair);
        uint32_t rowId = 0, rowManufacturer = 0;
        uint32_t mapDescriptor = UINT32_MAX, mapLocal = UINT32_MAX;
        allAddonRowsVerified =
            ReadU32(row + 0x00, rowId) &&
            ReadU32(row + 0x14, rowManufacturer) &&
            ReadU32(mapping + 0x00, mapDescriptor) &&
            ReadU32(mapping + 0x04, mapLocal) &&
            rowId == kAddonDefinitions[addonIndex].vehicleId &&
            rowManufacturer == kAddonDefinitions[addonIndex].manufacturerId &&
            mapDescriptor == 0 && mapLocal == entryCount + addonIndex;
    }
    LOGF("[addon][verify] manager=%p list=%p vehicleCount=%u manufacturerCount=%u firstCar=%u secondCar=%u maker=%08X mapStart=%u addonRowsVerified=%u result=%s",
         vehicleManager, reinterpret_cast<void*>(list),
         verifyVehicleCount, verifyManufacturerCount,
         kAddonDefinitions[0].vehicleId, kAddonDefinitions[1].vehicleId,
         verifyManufacturerId, entryCount, allAddonRowsVerified ? 1u : 0u,
         allAddonRowsVerified ? "PASS" : "FAIL");
    if (!allAddonRowsVerified)
        return false;

    g_installedLists.insert(list);
    g_addonTestRowReady.store(true, std::memory_order_release);
    LOGF("[addon][manufacturer] shared ADDON manufacturer installed id=%08X oldCount=%u newCount=%u array=%p",
         kAddonTestManufacturerId, manufacturerCount, newManufacturerCount, newManufacturers);
    for (uint32_t addonIndex = 0; addonIndex < kAddonDefinitionCount; ++addonIndex) {
        LOGF("[addon] ADDON row installed: id=%u donor=%u donorIndex=%u vehicleCount=%u manufacturer=%08X mapping=[0,%u]",
             kAddonDefinitions[addonIndex].vehicleId,
             kAddonDefinitions[addonIndex].donorVehicleId, donorIndex,
             newCount, kAddonDefinitions[addonIndex].manufacturerId,
             entryCount + addonIndex);
    }
    LOGF("[addon] multi-ADDON VehicleList ready: vehicles=%u manufacturers=%u sharedManufacturer=%08X entries=%p header=%p",
         kAddonDefinitionCount, newManufacturerCount, kAddonTestManufacturerId,
         newEntries, reinterpret_cast<void*>(header));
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

// Solo manufacturer-group catalogue builder (IDA sub_305C90).
constexpr uintptr_t kManufacturerCatalogBuildRva = 0x00306C90;
const char kManufacturerCatalogBuildSignature[] =
    "83 EC 2C 53 55 56 57 8B F9 8B 4F";

constexpr uintptr_t kVehicleFindIndexByIdRva = 0x0002E110; // runtime VA 0x0042E110
const char kVehicleFindIndexByIdSignature[] =
    "51 8B 81 00 01 00 00 8B 14 C1 53 56 8B B1 04 01 00 00 57 8B B9 08 21 00 00 8D 1C C1 8B 42 28 8B 53 04 03 FE 6B FF 70 03 7C 10 0C";
constexpr uintptr_t kVehicleFindEntryByIdRva = 0x0002E1B0; // runtime VA 0x0042E1B0
constexpr uintptr_t kSpatialKeyResolveRva = 0x0013C020; // runtime VA 0x0053C020, read-only spatial-key lookup
const char kVehicleFindEntryByIdSignature[] =
    "51 8B 81 00 01 00 00 8D 14 C1 8B 81 04 01 00 00 53 8B 5A 04 56 8B 32 57 8B 7E 28 8B B1 08 21 00 00 03 F0 6B C0 70 6B F6 70 03 74 1F 0C C6 44 24";

// Runtime VehicleFilter allowlist used by the menu builders at 0x00689060.
// This is distinct from the main VehicleList table and stores sorted 8-byte ID records.
constexpr uintptr_t kVehicleFilterContainsVehicleIdRva = 0x00288F60;
const char kVehicleFilterContainsVehicleIdSignature[] =
    "51 8B 41 04 8B 49 0C 56 8D 34 C8 C6 44 24 04 00 8B 54 24 04 52 8D 4C 24 10 51 56 50 E8 BF 12 01 00 83 C4 10 3B C6 5E 74 11 8B 10 3B 54 24 08 75 09 B8 01 00 00 00 59 C2 04 00";

// Vehicle metadata property lookup used before the secondary VehicleFilter gate.
// ADDON IDs are absent from the stock 0xFCF3DC metadata table, so use the donor's
// corresponding property values while keeping the ADDON VehicleList ID unchanged.
constexpr uintptr_t kVehicleMetadataPropertyQueryRva = 0x0032E740; // IDA sub_32D740
const char kVehicleMetadataPropertyQuerySignature[] =
    "81 EC 20 04 00 00 8B 84 24 24 04 00 00 8B 09 56 33 F6 89 84 24 04 02 00 00 8D 94 24 A4 01 00 00 33 C0 68 DC F3 FC 00";

constexpr uintptr_t kVehicleFilterIsVehicleAvailableRva = 0x0028CC30;
const char kVehicleFilterIsVehicleAvailableSignature[] =
    "51 57 8B F9 80 7F 2C 00 74 16 8B 44 24 10 8B 4C 24 0C 50 51 8B CF E8 55 C3 FF FF 5F 59 C2 08 00 8B 47 04 8B 57 0C 53 56 8D 1C D0 C6 44 24 0C 00 8B 4C 24 0C 51 8D 54 24 18 52 53 50 E8 CF D5 00 00";

// Shared EasyDrive/CarSwap availability predicate (IDA sub_68F190).
// This is a five-byte near-jump thunk; callers consume its AL result as bool.
constexpr uintptr_t kVehicleAvailabilityPredicateRva = 0x0028F190;
const char kVehicleAvailabilityPredicateSignature[] = "E9 ? ? ? ?";

// Solo Change Car candidate-list diagnostics (IDA function addresses + .text RVA 0x1000).
// sub_301710 rebuilds the vehicle marker list used by the Solo candidate state.
constexpr uintptr_t kSoloManufacturerVehicleMarkerBuildRva = 0x00302710;
const char kSoloManufacturerVehicleMarkerBuildSignature[] =
    "83 EC 2C 53 55 56 8B F1 8B 8E A4 00 00 00 C7 86 29 02 00 00 00";

// sub_32D740 resolves a config/resource key for the supplied candidate ID.
constexpr uintptr_t kSoloManufacturerConfigLookupRva = 0x0032E740;
const char kSoloManufacturerConfigLookupSignature[] =
    "81 EC 20 04 00 00 8B 84 24 24 04 00 00 8B 09 56 33 F6 89 84 24 04 02 00 00 8D 94 24 A4 01 00 00 33 C0 68 DC F3 FC 00 C7 84 24 E8 01 00 00 DC F3";
// sub_2FE620 checks whether the selected resource set contains records for the supplied ID
// (the Solo candidate loop passes vehicle IDs here).
constexpr uintptr_t kSoloManufacturerMembershipRva = 0x002FF620;
const char kSoloManufacturerMembershipSignature[] =
    "51 53 55 8B E9 8B 85 A4 00 00 00 8B 80 40 4E 01 00 8B 98 B4 41 00 00 56 05 B0 41 00 00 57 8B 38 8B 4F 28 0F B7 54 0B 14 33 F6 89 54 24 10 85 D2 7E 40";
// sub_2FC0A0 evaluates the matching resource record selected by sub_2FE620.
constexpr uintptr_t kSoloManufacturerResourceItemEligibilityRva = 0x002FD0A0;
const char kSoloManufacturerResourceItemEligibilitySignature[] =
    "51 53 8B 5C 24 ?? 55 8B 6B";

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

// Observe the real hierarchy gate and sorted-list insertion performed by sub_2FD380.
// IDA 0x2FD380 maps to PE RVA 0x002FE380.
constexpr uintptr_t kManufacturerGroupInsertRva = 0x002FE380;
const char kManufacturerGroupInsertSignature[] =
    "8B 44 24 ? 55 8B 6C 24 ? 56 8B F1 8B 4E";

// Exact return sites inside sub_305C90 (IDA offsets + .text RVA 0x1000).
constexpr uintptr_t kManufacturerCatalogRootInsertReturnRva = 0x00306D7A;
constexpr uintptr_t kManufacturerCatalogMakerInsertReturnRva = 0x00306E10;
constexpr uintptr_t kManufacturerCatalogVehicleInsertReturnRva = 0x00306E4E;

// sub_3029D0 marks the sorted manufacturer/vehicle entries that are present
// in the current resource-derived key set, then recomputes the tree flags.
constexpr uintptr_t kManufacturerGroupMarkRva = 0x003039D0;
const char kManufacturerGroupMarkSignature[] =
    "83 EC 14 55 8B E9 8B 55";

// sub_337830 evaluates the resource-record predicates used by sub_3029D0.
// Trace rejected records from the manufacturer hierarchy build to identify
// which native predicate prevents their keys from being marked active.
constexpr uintptr_t kManufacturerResourceRecordFilterRva = 0x00338830;
const char kManufacturerResourceRecordFilterSignature[] =
    "53 55 56 57 8B F9 33 DB 39 9F 70 01 00 00 76 42 8B 6C 24 ? 8D 77 09";

// sub_300CA0 is the query exposed to the EasyDrive menu for testing whether
// a manufacturer/vehicle hierarchy node is active.
constexpr uintptr_t kManufacturerGroupQueryRva = 0x00301CA0;
const char kManufacturerGroupQuerySignature[] =
    "8D 41 ? 8B 08 50";

// Observe leaf-key evaluations made by the recursive hierarchy query itself.
// IDA 0x300B90 maps to PE RVA 0x00301B90.
constexpr uintptr_t kManufacturerGroupRecursiveQueryRva = 0x00301B90;
const char kManufacturerGroupRecursiveQuerySignature[] =
    "51 53 55 8B 6C 24 ? 56 57 8B F1 33 C0";

// sub_302AF0 is the common menu selection/update path for a manufacturer-group
// node. It checks the hierarchy, marks the selected key, and updates Scaleform.
constexpr uintptr_t kManufacturerGroupSelectRva = 0x00303AF0;
const char kManufacturerGroupSelectSignature[] =
    "51 53 55 8B 6C 24 ? 8B D9 8B 0B";

// Solo/EasyDrive UI callback adapters. The first converts a Scaleform value
// into a vehicle/category ID before entering sub_302C10; the second decodes
// two values and forwards them to sub_302CA0.
constexpr uintptr_t kManufacturerScalarCallbackRva = 0x00274D90; // sub_273D90
const char kManufacturerScalarCallbackSignature[] =
    "51 8B 44 24 ? 56 6A 0A 6A 00 50 E8 ? ? ? ? 8B 0D ? ? ? ? 8B 89";
constexpr uintptr_t kManufacturerPairCallbackRva = 0x0027A660; // sub_279660
const char kManufacturerPairCallbackSignature[] =
    "56 8B 74 24 ? 57 56 E8 ? ? ? ? 6A 01 56 E8 ? ? ? ? E8 ? ? ? ? 6A 02 56 8B F8 E8 ? ? ? ? 83 C4 14 E8 ? ? ? ? 8B 0D ? ? ? ? 50";

// These are the two branches selected by sub_273D90 after it decodes the
// incoming Scaleform value. Trace them to learn the decoded ID and branch.
constexpr uintptr_t kManufacturerScalarSelectBranchRva = 0x00303C10; // sub_302C10
const char kManufacturerScalarSelectBranchSignature[] =
    "83 EC 08 56 57 8B 7C 24 ? 8B F1 8B 4E";
constexpr uintptr_t kManufacturerScalarFallbackRva = 0x003040B0; // sub_3030B0
const char kManufacturerScalarFallbackSignature[] =
    "8B 44 24 ? 56 50 8B F1 E8 ? ? ? ? 8B CE";

// These two helpers decide why sub_273D90 takes its fallback branch.
constexpr uintptr_t kManufacturerSoloModeGateRva = 0x002DFED0; // sub_2DEED0 + PE .text RVA base
const char kManufacturerSoloModeGateSignature[] =
    "8B 41 ? 8A 80 ? ? ? ? C3";
constexpr uintptr_t kManufacturerScalarLookupRva = 0x002ECAE0; // sub_2EBAE0 + PE .text RVA base
const char kManufacturerScalarLookupSignature[] =
    "83 EC 0C 8B 81 ? ? ? ? 8B 89 ? ? ? ? 8B 50 ? 53 8D 04 11 0F B7 48";

// sub_3042D0 builds the parallel category-based vehicle catalogue.
// Its source filter is selected from the global dword_2F404 table using
// the context offset stored at group+0x28.
constexpr uintptr_t kManufacturerSecondaryCatalogBuildRva = 0x003052D0;
const char kManufacturerSecondaryCatalogBuildSignature[] =
    "81 EC 34 02 00 00 53 56 8B F1";
constexpr uintptr_t kSecondaryCatalogFilterTableOffset = 0x002F404; // [managerBase + 0x2F404]
constexpr uintptr_t kSecondaryCatalogVehicleFilterTableOffset = 0x002F3E4; // [managerBase + 0x2F3E4]
constexpr uintptr_t kSecondaryCatalogStateTableOffset = 0x002F3DC; // [managerBase + 0x2F3DC]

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

// Resolve the EasyDrive context's actual slot offset before it is converted to
// a resource key by sub_300CB0. This distinguishes the selector from pointers
// stored in the context object itself.
constexpr uintptr_t kManufacturerContextSelectRva = 0x003450E0; // sub_3440E0
const char kManufacturerContextSelectSignature[] =
    "56 8B F1 8B 46 ? 8B 48 ? 8B 51 ? 8B 8A ? ? ? ? 89 4E";

// Observe entry into the EasyDrive resource-refresh routine that may select
// a sibling descriptor through sub_2E64F0.
constexpr uintptr_t kManufacturerResourceRefreshRva = 0x0030CAA0; // sub_30BAA0
const char kManufacturerResourceRefreshSignature[] =
    "81 EC 20 01 00 00 53 56 8B F1 C6 86 79 2E 00 00 00";

// Build the Scaleform Manufacturers collection for the EasyDrive car-swap view.
// This trace snapshots the selected descriptor before native processing and the
// resulting 24-byte manufacturer / 56-byte model rows afterwards.
constexpr uintptr_t kEasyDriveManufacturerListBuildRva = 0x00414EB0; // sub_814EB0
const char kEasyDriveManufacturerListBuildSignature[] =
    "53 56 8B F1 8B 46 18 33 DB 33 C9 89 8E C0 00 00 00 89 9E C8 00 00 00 89 86 CC 00 00 00 57 89 9E D0 00 00 00 89 9E D4 00 00 00 89 9E D8 00 00 00 8B CE 38 9E E0 00 00 00";

// Observe the asynchronous descriptor-table loader used by the manager at
// +0x14E40. sub_6FC970 requests resource key 0x0E92CB/type 17 and writes the
// returned descriptor pair to +0x41B0/+0x41B4. This probe compares its live
// object with the descriptor manager later consumed by the Solo EasyDrive builder.
constexpr uintptr_t kVehicleDescriptorCatalogLoadRva = 0x002FC970; // sub_6FC970
const char kVehicleDescriptorCatalogLoadSignature[] =
    "83 EC 28 55 8B E9 8B 85 B8 41 00 00 56 57 89 6C 24 10 83 F8 03";

// Read-only traces for EasyDrive model selection and per-vehicle initialization.
constexpr uintptr_t kEasyDriveModelSelectRva = 0x00403B60; // sub_803B60
const char kEasyDriveModelSelectSignature[] = "8B 44 24 ? 56 8B F1 85 C0 74 ? 83 BE ? ? ? ? ? 74 ? 50";
// EasyDrive's own action-event dispatcher and its child-selection callbacks.
// These are separate from the CarSwap HSM dispatcher at sub_8188E0.
constexpr uintptr_t kEasyDriveEventDispatchRva = 0x0040E7A0; // sub_80E7A0
const char kEasyDriveEventDispatchSignature[] =
    "8B 44 24 ? 56 50 8B F1 E8 ? ? ? ? 83 C4 ? 3B 05 ? ? ? ? 75 ?";
constexpr uintptr_t kEasyDriveChildSelectRva = 0x00403BF0; // sub_803BF0
const char kEasyDriveChildSelectSignature[] =
    "8B 44 24 ? 56 8B F1 85 C0 74 ? 83 BE D4 00 00 00 00 74 ?";
constexpr uintptr_t kEasyDriveSelectedChildActivateRva = 0x00403C60; // sub_803C60
const char kEasyDriveSelectedChildActivateSignature[] =
    "56 8B F1 83 BE D4 00 00 00 00 74 ? 83 BE D8 00 00 00 00 74 ?";
constexpr uintptr_t kEasyDriveModelStateInitRva = 0x00291110; // sub_691110
const char kEasyDriveModelStateInitSignature[] = "8B 44 24 ? 56 50 8B F1 E8 ? ? ? ? 84 C0 75 ? 53";
constexpr uintptr_t kEasyDriveModelStateResolveRva = 0x00291050; // sub_691050
const char kEasyDriveModelStateResolveSignature[] = "53 55 56 8B F1 57 8D BE ? ? ? ? 8B CF E8 ? ? ? ? 8B 5E";
constexpr uintptr_t kEasyDriveResourceRecordFindRva = 0x00283F20; // sub_683F20
const char kEasyDriveResourceRecordFindSignature[] = "83 EC 08 53 55 56 8B F1 8B 4E ? 57";

// Observe the HSM event dispatcher, its state-machine update, and the
// asynchronous Jackspots lookup component.
constexpr uintptr_t kCarSwapEventDispatchRva = 0x004188E0; // IDA sub_8188E0
const char kCarSwapEventDispatchSignature[] =
    "8B 44 24 ? 56 50 8B F1 E8 ? ? ? ? 83 C4 04 3B 05 ? ? ? ? 75 ?";
constexpr uintptr_t kCarSwapStateMachineTickRva = 0x00361D70; // IDA sub_761D70
const char kCarSwapStateMachineTickSignature[] =
    "55 8B EC 83 E4 F0 81 EC B4 00 00 00 53 56 8B F1 80 BE ? ? ? ? ? 57 0F 84";
constexpr uintptr_t kCarSwapJackspotDataTickRva = 0x00335D50; // IDA sub_735D50
const char kCarSwapJackspotDataTickSignature[] =
    "56 8B F1 8B 0D ? ? ? ? E8 ? ? ? ? 80 7E 15 00 F3 0F 10 40 14";
constexpr uintptr_t kCarSwapPhaseEventAppendRva = 0x0036A480; // IDA sub_76A480
const char kCarSwapPhaseEventAppendSignature[] =
    "8B 11 3B 51 04 7C 04 33 C0 EB ? 56 8B 71 10 83 C6 ? 83 E6 ? 57 8D 7E 10 3B 79 14";
constexpr uintptr_t kCarSwapEvent11NotifyRva = 0x00444660; // IDA sub_844660
const char kCarSwapEvent11NotifySignature[] =
    "83 EC 10 8B 4C 24 18 8B 44 24 14 89 4C 24 0C 8B 0D ? ? ? ? 8D 14 24 52 83 C1 10";
constexpr uintptr_t kCarSwapAlternateTargetRva = 0x004017F0; // IDA sub_8017F0
const char kCarSwapAlternateTargetSignature[] =
    "8B 81 ? ? ? ? 8B 40 ? 8B 89 ? ? ? ? 8B 89";

// Read-only CarSwap traces for the native livery/JackIt path.
constexpr uintptr_t kCarSwapTargetSetRva = 0x0033B7D0; // IDA sub_73B7D0
const char kCarSwapTargetSetSignature[] = "8B 44 24 04 A3 ? ? ? ? A3";

// Functional, infrequent hooks for a synthetic no-Jack-Spot ADDON candidate.
constexpr uintptr_t kCarSwapCandidateTableBuildRva = 0x00347AA0; // sub_747AA0
const char kCarSwapCandidateTableBuildSignature[] =
    "55 8B EC 83 E4 F0 83 EC 64 53 56 33 F6";
constexpr uintptr_t kCarSwapTransitionBeginRva = 0x0035D590; // sub_75D590
const char kCarSwapTransitionBeginSignature[] =
    "83 EC 10 53 55 56 8B F1 C6 86";
constexpr uintptr_t kCarSwapCandidateCleanupRva = 0x003596B0; // sub_7596B0
const char kCarSwapCandidateCleanupSignature[] =
    "55 8B EC 83 E4 F0 81 EC E4 00 00 00 53 56 57 8B 7D";
constexpr uintptr_t kCarSwapUsedSpotBeforeRva = 0x002FA600; // sub_6FA600
const char kCarSwapUsedSpotBeforeSignature[] =
    "51 8B 44 24 ? 53 8B 58";
constexpr uintptr_t kEasyDriveSetDestinationRva = 0x00407720; // sub_807720
const char kEasyDriveSetDestinationSignature[] =
    "83 EC 14 53 56 8B F1 83 BE ? ? ? ? ? 57 0F 84";
constexpr uintptr_t kCarSwapCandidateEligibilityRva = 0x00342400; // IDA sub_742400
const char kCarSwapCandidateEligibilitySignature[] = "51 A1 ? ? ? ? 53 56 8B F1 57";
// Observe the zero-spatial-key candidate constructor used by the nearby-spot path.
constexpr uintptr_t kCarSwapCandidateBuildRva = 0x0033B440; // IDA sub_73B440
const char kCarSwapCandidateBuildSignature[] =
    "56 8B F1 E8 ? ? ? ? 8B 44 24 08 8B 4C 24 0C 8B 54 24 10 89 46 64 8B 44 24 14 89 4E 70";
// Observe how CarSwap resolves the key used by UsedSpotBefore (including the
// native -1 no-spot sentinel) and how candidate rows advance through sub_75D290.
constexpr uintptr_t kCarSwapJackspotLookupRva = 0x002FA850; // IDA sub_6FA850
const char kCarSwapJackspotLookupSignature[] =
    "83 EC 08 53 55 8B 6C 24 ? 56 57 8B F9 0F B7 47";
constexpr uintptr_t kCarSwapCandidateUpdateRva = 0x0035D290; // IDA sub_75D290
const char kCarSwapCandidateUpdateSignature[] =
    "55 8B EC 83 E4 F0 81 EC 94 00 00 00 53 8B D9 8B 43 ? 56";
constexpr uintptr_t kCarSwapIsJackspotFoundRva = 0x0033B810; // IDA sub_73B810
const char kCarSwapIsJackspotFoundSignature[] =
    "56 8B F1 8B 46 ? 8B 48 ? 8B 51 ? 8B 8A ? ? ? ? 57 8B 7C 24";
constexpr uintptr_t kCarSwapJackspotDataLookupRva = 0x00335110; // IDA sub_735110
const char kCarSwapJackspotDataLookupSignature[] =
    "83 EC 20 55 56 8B F1 80 7E 15 00 0F 84";

// Trace the Solo descriptor-to-EasyDrive boundary after native population.
constexpr uintptr_t kEasyDriveSoloPopulateRva = 0x004130E0; // IDA sub_8130E0
const char kEasyDriveSoloPopulateSignature[] =
    "83 EC 3C 55 56 8B E9 57 8B BD DC 00 00 00 81 C7 70 ED 02 00";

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

// Scaleform callback at IDA 0x28F360 looks up the boolean stored under
// dword_1177A70, then passes it to sub_28ED50. Trace the binding key/object
// so we can identify which UI property is disabling the refresh.
// IDA 0x28F360 -> PE RVA 0x00290360.
constexpr uintptr_t kVehicleMenuRefreshBindingRva = 0x00290360;
const char kVehicleMenuRefreshBindingSignature[] =
    "A1 ? ? ? ? 8B 4C 24 ? 50 E8 ? ? ? ? 85 C0 74 ? 83 78 ? ? 74 ? 33 C0 0F B6 48";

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

// Secondary Scaleform vehicle-list builder (IDA sub_470330, RVA + .text offset).
// Its rows contain a VehicleList entry pointer and a per-row eligibility flag.
constexpr uintptr_t kVehicleSelectionListBuildRva = 0x00471330;
const char kVehicleSelectionListBuildSignature[] =
    "83 EC 2C 8B 54 24 30 53 56 8B F1 8B 86 04 03 00 00";

// Read-only crash probes: request creation and the per-slot context update.
// IDA EAs 0x17AC70 and 0x192AC0 map to PE RVAs after adding the .text RVA 0x1000.
constexpr uintptr_t kVehicleResourceRequestRva = 0x0017BC70; // sub_17AC70
const char kVehicleResourceRequestSignature[] =
    "81 EC 38 03 00 00 8B 94 24 44 03 00 00 53 55 56 57 8D 84 24 40 02 00 00 50 BE 08 00 00 00 BF 00 01 00 00 52 89 4C 24 2C";

// Exact helper where Windows reported the access violation:
// IDA 0x17BA50 -> PE RVA 0x0017CA50. Its two direct callers are
// sub_192AC0 and sub_1EEC20; trace only the pair passed to this helper.
constexpr uintptr_t kVehicleResourcePairScanRva = 0x0017CA50;
const char kVehicleResourcePairScanSignature[] =
    "83 EC 14 53 55 56 89 4C 24 0C 33 C9 57 C7 44 24 14 ?? ?? ?? ??";

// Slot resource-pair reset helper sub_1709D0. It clears the five per-slot
// (resource object, offset) pairs, including the pair consumed by sub_17BA50.
// IDA 0x1709D0 -> PE RVA 0x001719D0.
constexpr uintptr_t kVehicleResourcePairResetRva = 0x001719D0;
const char kVehicleResourcePairResetSignature[] =
    "8B 44 24 10 33 D2 89 94 C1 28 04 00 00 89 94 C1 2C 04 00 00";
constexpr uintptr_t kVehicleContextUpdateRva = 0x00193AC0; // sub_192AC0
const char kVehicleContextUpdateSignature[] =
    "55 8B EC 83 E4 F0 B8 14 12 00 00 E8 ?? ?? ?? ?? 53 56 57 8B 7D 08 8B DF 69 DB 40 1C 00 00 8B F1 89 5C 24 3C 8D 84 FE 28 04 00 00 8D 9C 33 50 30 00 00";

// sub_595150 performs the per-slot context update and immediately calls
// sub_588780. Guard the whole pair when an ADDON slot lacks its +0x4A8 resource.
constexpr uintptr_t kVehicleContextBatchUpdateRva = 0x00195150; // sub_595150
const char kVehicleContextBatchUpdateSignature[] =
    "53 55 56 57 8B F9 E8 ?? ?? ?? ?? 8B 6C 24 18 33 F6 8D 9F 69 30 00 00 80 7B FF 00 75 ??";
constexpr uintptr_t kVehicleContextGlobalUpdateRva = 0x0013ACF0; // sub_53ACF0
constexpr uintptr_t kVehicleContextSlotReadyRva = 0x001319B0; // sub_5319B0
constexpr uintptr_t kVehicleContextCommitRva = 0x00188780; // sub_588780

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

using ManufacturerCatalogBuildFn = int (__fastcall*)(void* self, void* edx);
ManufacturerCatalogBuildFn g_manufacturerCatalogBuild = nullptr;
std::atomic<uint32_t> g_manufacturerCatalogBuildHits{0};

using VehicleFindIndexByIdFn = int32_t (__thiscall*)(void* self, uint32_t vehicleId);
VehicleFindIndexByIdFn g_vehicleFindIndexById = nullptr;
using VehicleFindEntryByIdFn = void* (__thiscall*)(void* self, uint32_t vehicleId);
VehicleFindEntryByIdFn g_vehicleFindEntryById = nullptr;
std::atomic<uint32_t> g_testVehicleIndexLookupHits{0};
std::atomic<uint32_t> g_testVehicleEntryLookupHits{0};

using VehicleFilterContainsFn = BOOL (__thiscall*)(void* self, uint32_t vehicleId);
VehicleFilterContainsFn g_vehicleFilterContains = nullptr;
std::atomic<uint32_t> g_testVehicleFilterHits{0};
std::atomic<uint32_t> g_secondaryCatalogFilterQueryHits{0};

using VehicleMetadataPropertyQueryFn =
    int (__thiscall*)(void* self, uint32_t vehicleId, uint32_t propertyIndex);
VehicleMetadataPropertyQueryFn g_vehicleMetadataPropertyQuery = nullptr;
std::atomic<uint32_t> g_vehicleMetadataPropertyQueryHits{0};

using VehicleFilterIsAvailableFn = uint8_t (__thiscall*)(void* self, uint32_t vehicleId, uint32_t condition);
VehicleFilterIsAvailableFn g_vehicleFilterIsAvailable = nullptr;
std::atomic<uint32_t> g_testVehicleAvailableHits{0};
std::atomic<uint32_t> g_changeCarAvailableHits{0};

using VehicleAvailabilityPredicateFn =
    uint8_t (__thiscall*)(void* self, uint32_t vehicleId);
VehicleAvailabilityPredicateFn g_vehicleAvailabilityPredicate = nullptr;
std::atomic<uint32_t> g_addonAvailabilityPredicateHits{0};

using SoloManufacturerVehicleMarkerBuildFn = char* (__fastcall*)(void* self);
SoloManufacturerVehicleMarkerBuildFn g_soloManufacturerVehicleMarkerBuild = nullptr;
std::atomic<uint32_t> g_soloManufacturerVehicleMarkerBuildHits{0};

using SoloManufacturerConfigLookupFn =
    uint32_t (__thiscall*)(void* self,
                           uint32_t vehicleId,
                           uint32_t configIndex);
SoloManufacturerConfigLookupFn g_soloManufacturerConfigLookup = nullptr;
std::atomic<uint32_t> g_soloManufacturerConfigLookupHits{0};

using SoloManufacturerMembershipFn =
    uint8_t (__thiscall*)(void* self, uint32_t resourceId);
SoloManufacturerMembershipFn g_soloManufacturerMembership = nullptr;
std::atomic<uint32_t> g_soloManufacturerMembershipHits{0};
thread_local uint32_t g_soloMenuCurrentLookupId = 0;

using SoloManufacturerResourceItemEligibilityFn =
    uint8_t (__thiscall*)(void* self, void* item);
SoloManufacturerResourceItemEligibilityFn g_soloManufacturerResourceItemEligibility = nullptr;
std::atomic<uint32_t> g_soloManufacturerResourceItemEligibilityHits{0};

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

using ManufacturerGroupInsertFn =
    uint8_t* (__thiscall*)(void* self, uint32_t parentKey, uint32_t childKey, uint8_t flags);
ManufacturerGroupInsertFn g_manufacturerGroupInsert = nullptr;
std::atomic<uint32_t> g_manufacturerGroupInsertHits{0};

using ManufacturerGroupMarkFn =
    int (__thiscall*)(void* self, uint32_t contextKey, uint32_t markerKey);
ManufacturerGroupMarkFn g_manufacturerGroupMark = nullptr;
std::atomic<uint32_t> g_manufacturerGroupMarkHits{0};

using ManufacturerResourceRecordFilterFn =
    char (__thiscall*)(void* self, void* record);
ManufacturerResourceRecordFilterFn g_manufacturerResourceRecordFilter = nullptr;
std::atomic<uint32_t> g_manufacturerResourceRecordFilterRejectHits{0};

using ManufacturerGroupQueryFn = char (__thiscall*)(void* self);
ManufacturerGroupQueryFn g_manufacturerGroupQuery = nullptr;
std::atomic<uint32_t> g_manufacturerGroupQueryHits{0};

using ManufacturerGroupRecursiveQueryFn =
    char (__thiscall*)(void* self, void* context);
ManufacturerGroupRecursiveQueryFn g_manufacturerGroupRecursiveQuery = nullptr;
std::atomic<uint32_t> g_manufacturerGroupRecursiveQueryHits{0};
thread_local uint32_t g_manufacturerGroupRecursiveQueryDepth = 0;
thread_local uintptr_t g_manufacturerGroupRecursiveQueryRootCaller = 0;
thread_local uint32_t g_manufacturerGroupRecursiveQueryRootDepth = UINT32_MAX;
thread_local uint32_t g_manufacturerGroupCategoryTraceDepth = UINT32_MAX;

using ManufacturerGroupSelectFn =
    int (__thiscall*)(void* self, int context, int callback, uint32_t key);
ManufacturerGroupSelectFn g_manufacturerGroupSelect = nullptr;
std::atomic<uint32_t> g_manufacturerGroupSelectHits{0};

using ManufacturerScalarCallbackFn = int (__cdecl*)(int value);
ManufacturerScalarCallbackFn g_manufacturerScalarCallback = nullptr;
std::atomic<uint32_t> g_manufacturerScalarCallbackHits{0};

using ManufacturerScalarSelectBranchFn =
    int (__thiscall*)(void* self, int valueId);
ManufacturerScalarSelectBranchFn g_manufacturerScalarSelectBranch = nullptr;
std::atomic<uint32_t> g_manufacturerScalarSelectBranchHits{0};

using ManufacturerScalarFallbackFn =
    char* (__thiscall*)(void* self, int valueId);
ManufacturerScalarFallbackFn g_manufacturerScalarFallback = nullptr;
std::atomic<uint32_t> g_manufacturerScalarFallbackHits{0};

using ManufacturerSoloModeGateFn = char (__fastcall*)(void* self, void* edx);
ManufacturerSoloModeGateFn g_manufacturerSoloModeGate = nullptr;

using ManufacturerScalarLookupFn =
    int (__fastcall*)(void* self, void* edx, int decodedValue);
ManufacturerScalarLookupFn g_manufacturerScalarLookup = nullptr;

using ManufacturerPairCallbackFn = int (__cdecl*)(int arguments);
ManufacturerPairCallbackFn g_manufacturerPairCallback = nullptr;
std::atomic<uint32_t> g_manufacturerPairCallbackHits{0};

using ManufacturerSecondaryCatalogBuildFn =
    int (__fastcall*)(void* self, void* edx);
ManufacturerSecondaryCatalogBuildFn g_manufacturerSecondaryCatalogBuild = nullptr;
std::atomic<uint32_t> g_manufacturerSecondaryCatalogBuildHits{0};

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
using ManufacturerContextSelectFn = int (__thiscall*)(void* self);
ManufacturerContextSelectFn g_manufacturerContextSelect = nullptr;
std::atomic<uint32_t> g_manufacturerContextSelectHits{0};

// The context hook captures only the state object about to receive the original
// 0x5F62F key. The state-init hook redirects that exact object once.
std::atomic<uintptr_t> g_manufacturerProbeTargetState{0};
std::atomic<bool> g_manufacturerProbeDirtyRearmed{false};
// Re-arm once after the captured Solo context initializes under its
// original key; the group/context relationship is validated before dirtying.
constexpr bool kEnableManufacturerProbeDirtyRearm = false;

using ManufacturerResourceSelectFn = int (__thiscall*)(void* self, uint32_t key, uint32_t mode);
ManufacturerResourceSelectFn g_manufacturerResourceSelect = nullptr;
std::atomic<uint32_t> g_manufacturerResourceSelectHits{0};

using ManufacturerResourceRefreshFn = int (__fastcall*)(void* self);
ManufacturerResourceRefreshFn g_manufacturerResourceRefresh = nullptr;
std::atomic<uint32_t> g_manufacturerResourceRefreshHits{0};

using EasyDriveManufacturerListBuildFn = unsigned int (__thiscall*)(void* self);
EasyDriveManufacturerListBuildFn g_easyDriveManufacturerListBuild = nullptr;
std::atomic<uint32_t> g_easyDriveManufacturerListBuildHits{0};
std::atomic<bool> g_easyDriveSourceRecordDumped{false};

using VehicleDescriptorCatalogLoadFn = char (__thiscall*)(void* self);
VehicleDescriptorCatalogLoadFn g_vehicleDescriptorCatalogLoad = nullptr;
std::atomic<uint32_t> g_vehicleDescriptorCatalogLoadHits{0};

using EasyDriveSoloPopulateFn = int (__thiscall*)(void* self);
EasyDriveSoloPopulateFn g_easyDriveSoloPopulate = nullptr;
std::atomic<uint32_t> g_easyDriveSoloPopulateHits{0};

using EasyDriveModelSelectFn = char (__thiscall*)(void* self, int selection);
EasyDriveModelSelectFn g_easyDriveModelSelect = nullptr;
std::atomic<uint32_t> g_easyDriveModelSelectHits{0};
using EasyDriveEventDispatchFn = char (__thiscall*)(void* self, const char* eventName, int payload);
EasyDriveEventDispatchFn g_easyDriveEventDispatch = nullptr;
std::atomic<uint32_t> g_easyDriveEventDispatchHits{0};
using EasyDriveChildSelectFn = int (__thiscall*)(void* self, const char* selectionName);
EasyDriveChildSelectFn g_easyDriveChildSelect = nullptr;
std::atomic<uint32_t> g_easyDriveChildSelectHits{0};
using EasyDriveSelectedChildActivateFn = void (__thiscall*)(void* self);
EasyDriveSelectedChildActivateFn g_easyDriveSelectedChildActivate = nullptr;
std::atomic<uint32_t> g_easyDriveSelectedChildActivateHits{0};
using CarSwapEventDispatchFn = char (__thiscall*)(void* self, const char* eventName, int payload);
CarSwapEventDispatchFn g_carSwapEventDispatch = nullptr;
std::atomic<uint32_t> g_carSwapEventDispatchHits{0};
using CarSwapAlternateTargetFn = int (__thiscall*)(void* self);
CarSwapAlternateTargetFn g_carSwapAlternateTarget = nullptr;
std::atomic<uint32_t> g_carSwapAlternateTargetHits{0};
using CarSwapStateMachineTickFn = int (__thiscall*)(void* self);
CarSwapStateMachineTickFn g_carSwapStateMachineTick = nullptr;
std::atomic<uint32_t> g_carSwapStateMachineTickHits{0};
std::atomic<uint32_t> g_carSwapStateMachineTickAddonTraceHits{0};
using CarSwapJackspotDataTickFn = char (__thiscall*)(void* self);
CarSwapJackspotDataTickFn g_carSwapJackspotDataTick = nullptr;
std::atomic<uint32_t> g_carSwapJackspotDataTickHits{0};
std::atomic<uint32_t> g_carSwapJackspotDataTickAddonTraceHits{0};
using CarSwapPhaseEventAppendFn = uint64_t* (__thiscall*)(void* self, const uint64_t* eventRecord);
CarSwapPhaseEventAppendFn g_carSwapPhaseEventAppend = nullptr;
std::atomic<uint32_t> g_carSwapPhaseEventAppendHits{0};
using CarSwapEvent11NotifyFn = int (__stdcall*)(int target, int value);
CarSwapEvent11NotifyFn g_carSwapEvent11Notify = nullptr;
std::atomic<uint32_t> g_carSwapEvent11NotifyHits{0};
using CarSwapTargetSetFn = int (__cdecl*)(int targetKey);
CarSwapTargetSetFn g_carSwapTargetSet = nullptr;
std::atomic<uint32_t> g_carSwapTargetSetHits{0};
using CarSwapCandidateTableBuildFn = int (__thiscall*)(void* self);
CarSwapCandidateTableBuildFn g_carSwapCandidateTableBuild = nullptr;
std::atomic<uint32_t> g_carSwapCandidateTableBuildHits{0};
using CarSwapTransitionBeginFn = int (__thiscall*)(void* self);
CarSwapTransitionBeginFn g_carSwapTransitionBegin = nullptr;
using CarSwapCandidateCleanupFn = void (__thiscall*)(void* self, int candidateIndex);
CarSwapCandidateCleanupFn g_carSwapCandidateCleanup = nullptr;
std::atomic<uint32_t> g_carSwapCandidateCleanupHits{0};
using CarSwapUsedSpotBeforeFn = bool (__thiscall*)(void* self, void* spotRecord);
CarSwapUsedSpotBeforeFn g_carSwapUsedSpotBefore = nullptr;
std::atomic<uint32_t> g_carSwapUsedSpotBeforeNullHits{0};
std::atomic<uint32_t> g_carSwapUsedSpotBeforeTraceHits{0};
using EasyDriveSetDestinationFn = void (__thiscall*)(void* self, int argument);
EasyDriveSetDestinationFn g_easyDriveSetDestination = nullptr;
std::atomic<uint32_t> g_easyDriveSetDestinationBlockedHits{0};
std::atomic<uintptr_t> g_addonCarSwapHsmObject{0};
std::atomic<int32_t> g_addonCarSwapCandidateIndices[kAddonDefinitionCount]{};
std::atomic<uint32_t> g_addonCarSwapCandidateBuildHits{0};
using CarSwapCandidateEligibilityFn = int (__thiscall*)(void* self, int gameState);
CarSwapCandidateEligibilityFn g_carSwapCandidateEligibility = nullptr;
std::atomic<uint32_t> g_carSwapCandidateEligibilityHits{0};
using CarSwapCandidateBuildFn =
    int (__thiscall*)(void* self, uint32_t a2, uint32_t a3, uint32_t a4,
                      uint32_t a5, uint32_t a6, const void* transformA,
                      const void* transformB);
CarSwapCandidateBuildFn g_carSwapCandidateBuild = nullptr;
std::atomic<uint32_t> g_carSwapCandidateBuildHits{0};
using CarSwapIsJackspotFoundFn = char (__thiscall*)(void* self, int keyPlusOne);
CarSwapIsJackspotFoundFn g_carSwapIsJackspotFound = nullptr;
std::atomic<uint32_t> g_carSwapIsJackspotFoundHits{0};
std::atomic<uint32_t> g_carSwapIsJackspotFoundAddonTraceHits{0};
std::atomic<uint32_t> g_carSwapIsJackspotFoundLoggedKeys[32]{};
using CarSwapJackspotDataLookupFn = char (__thiscall*)(void* self);
CarSwapJackspotDataLookupFn g_carSwapJackspotDataLookup = nullptr;
std::atomic<uint32_t> g_carSwapJackspotDataLookupHits{0};
using CarSwapJackspotLookupFn = void* (__thiscall*)(void* self, int key);
CarSwapJackspotLookupFn g_carSwapJackspotLookup = nullptr;
std::atomic<uint32_t> g_carSwapJackspotLookupHits{0};
std::atomic<uint32_t> g_carSwapJackspotLookupAddonTraceHits{0};
using CarSwapCandidateUpdateFn = char (__thiscall*)(void* self, void* gameState);
CarSwapCandidateUpdateFn g_carSwapCandidateUpdate = nullptr;
std::atomic<uint32_t> g_carSwapCandidateUpdateHits{0};
std::atomic<uint32_t> g_carSwapRateJackspotLookupCalls{0};
std::atomic<uint32_t> g_carSwapRateJackspotSentinelCalls{0};
std::atomic<uint32_t> g_carSwapRateCandidateUpdateCalls{0};
std::atomic<uint32_t> g_carSwapRateWindowStartMs{0};
using EasyDriveModelStateInitFn = char (__thiscall*)(void* self, int vehicleId);
EasyDriveModelStateInitFn g_easyDriveModelStateInit = nullptr;
std::atomic<uint32_t> g_easyDriveModelStateInitHits{0};
using EasyDriveModelStateResolveFn = char (__thiscall*)(void* self, int vehicleId);
EasyDriveModelStateResolveFn g_easyDriveModelStateResolve = nullptr;
std::atomic<uint32_t> g_easyDriveModelStateResolveHits{0};
using EasyDriveResourceRecordFindFn =
    int (__thiscall*)(void* self, int vehicleId, int resourceId,
                      uint32_t* outSlot, int* outGroup);
EasyDriveResourceRecordFindFn g_easyDriveResourceRecordFind = nullptr;
std::atomic<uint32_t> g_easyDriveResourceRecordFindHits{0};

using VehicleMenuRefreshFn = int (__cdecl*)(char enabled);
VehicleMenuRefreshFn g_vehicleMenuRefresh = nullptr;
std::atomic<uint32_t> g_vehicleMenuRefreshHits{0};

using VehicleMenuRefreshBindingFn = uint64_t (__cdecl*)(void* properties);
VehicleMenuRefreshBindingFn g_vehicleMenuRefreshBinding = nullptr;
std::atomic<uint32_t> g_vehicleMenuRefreshBindingHits{0};

using ChangeCarActionFn = int (__thiscall*)(void* self);
ChangeCarActionFn g_changeCarAction = nullptr;
std::atomic<uint32_t> g_changeCarActionHits{0};

using ChangeCarSelectionFn = uint8_t (__thiscall*)(void* self);
ChangeCarSelectionFn g_changeCarSelection = nullptr;
std::atomic<uint32_t> g_changeCarSelectionHits{0};

using ChangeCarCandidateValueFn = uint32_t* (__thiscall*)(void* self, uint32_t* outValue);
ChangeCarCandidateValueFn g_changeCarCandidateValue = nullptr;
std::atomic<uint32_t> g_changeCarCandidateValueHits{0};

using VehicleSelectionListBuildFn = int (__thiscall*)(void* self, int queryKey);
VehicleSelectionListBuildFn g_vehicleSelectionListBuild = nullptr;
std::atomic<uint32_t> g_vehicleSelectionListBuildHits{0};

using ResourceComponentFindFn = char (__thiscall*)(void* self, const void* componentType);
ResourceComponentFindFn g_resourceComponentFind = nullptr;
std::atomic<uint32_t> g_manufacturerComponentFindHits{0};
std::atomic<uint32_t> g_manufacturerContextUpdateHits{0};

void* __fastcall HookedManufacturerFindById(void* self, void* edx, uint32_t manufacturerId)
{
    if (!g_manufacturerFindById)
        return nullptr;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerFindById(self, manufacturerId);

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerFindIndexById(self, manufacturerId);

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

int __fastcall HookedManufacturerCatalogBuild(void* self, void* edx)
{
    if (!g_manufacturerCatalogBuild)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerCatalogBuild(self, edx);

    uint32_t contextIndex = 0;
    uint8_t dirtyBefore = 0;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    ReadU32(object + 0x28, contextIndex);
    ReadU8(object + 0x20, dirtyBefore);

    const int result = g_manufacturerCatalogBuild(self, edx);

    uint8_t dirtyAfter = 0;
    ReadU8(object + 0x20, dirtyAfter);
    const uint32_t hit =
        g_manufacturerCatalogBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        LOGF("[addon][manufacturer-catalog-build] hit=%u self=%p contextIndex=%u dirty={before:%u,after:%u} result=%d",
             hit, self, contextIndex,
             static_cast<unsigned>(dirtyBefore),
             static_cast<unsigned>(dirtyAfter), result);
    }
    return result;
}

int __fastcall HookedVehicleSelectionListBuild(void* self, void* edx, int queryKey)
{
    if (!g_vehicleSelectionListBuild)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_vehicleSelectionListBuild(self, queryKey);

    const int result = g_vehicleSelectionListBuild(self, queryKey);
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t rowCount = 0;
    uint32_t contextIndex = 0;
    uint32_t storedQueryKey = 0;
    uint32_t rawCandidateCount = 0;
    uint32_t eligibleCandidateCount = 0;
    const bool headerReadable =
        ReadU32(object + 0x300, rowCount) &&
        ReadU32(object + 0x304, contextIndex) &&
        ReadU32(object + 0x308, storedQueryKey) &&
        ReadU32(object + 0x30C, rawCandidateCount) &&
        ReadU32(object + 0x310, eligibleCandidateCount);

    bool testCarFound = false;
    bool rowFlagReadable = false;
    uint32_t testCarRow = 0xFFFFFFFFu;
    uint32_t testCarEntry = 0;
    uint32_t testCarManufacturer = 0;
    uint8_t testCarRowFlag = 0;
    const bool rowsReadable =
        headerReadable && rowCount <= 64 &&
        ReadableRange(object, static_cast<size_t>(rowCount) * 12);
    if (rowsReadable) {
        for (uint32_t i = 0; i < rowCount; ++i) {
            const uintptr_t row = object + static_cast<uintptr_t>(i) * 12;
            uint32_t entry = 0;
            uint32_t vehicleId = 0;
            if (!ReadU32(row + 4, entry) || !entry ||
                !ReadU32(static_cast<uintptr_t>(entry), vehicleId)) {
                continue;
            }
            if (vehicleId != kAddonTestVehicleId)
                continue;

            testCarFound = true;
            testCarRow = i;
            testCarEntry = entry;
            ReadU32(static_cast<uintptr_t>(entry) + 0x14, testCarManufacturer);
            rowFlagReadable = ReadU8(row + 8, testCarRowFlag);
            break;
        }
    }

    const uint32_t hit =
        g_vehicleSelectionListBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64 || testCarFound) {
        LOGF("[addon][selection-list] hit=%u caller=%p self=%p query=%08X storedQuery=%08X context=%08X result=%d headerReadable=%u rowsReadable=%u rows=%u rawCandidates=%u eligibleCandidates=%u testCar={found:%u,row:%u,entry:%08X,maker:%08X,rowFlag:%u,rowFlagReadable:%u}",
             hit, _ReturnAddress(), self, static_cast<uint32_t>(queryKey),
             storedQueryKey, contextIndex, result,
             headerReadable ? 1u : 0u, rowsReadable ? 1u : 0u, rowCount,
             rawCandidateCount, eligibleCandidateCount,
             testCarFound ? 1u : 0u, testCarRow, testCarEntry,
             testCarManufacturer, static_cast<unsigned>(testCarRowFlag),
             rowFlagReadable ? 1u : 0u);
    }
    return result;
}

uint8_t* __fastcall HookedManufacturerGroupInsert(
    void* self, void* edx, uint32_t parentKey, uint32_t childKey, uint8_t flags)
{
    if (!g_manufacturerGroupInsert)
        return nullptr;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const bool catalogRootSite =
        caller == imageBase + kManufacturerCatalogRootInsertReturnRva;
    const bool catalogMakerSite =
        caller == imageBase + kManufacturerCatalogMakerInsertReturnRva;
    const bool catalogVehicleSite =
        caller == imageBase + kManufacturerCatalogVehicleInsertReturnRva;
    const bool addonRelated =
        parentKey == kAddonTestManufacturerId ||
        childKey == kAddonTestManufacturerId ||
        parentKey == kAddonTestVehicleId ||
        childKey == kAddonTestVehicleId;
    const bool rootInitialization =
        catalogRootSite && parentKey == 0;

    // Keep the intervention limited to the two ADDON hierarchy keys.
    // Native resource predicates do not emit these custom IDs, so the inserted
    // Test Manufacturer -> Test Car branch would otherwise retain flag 0 and
    // be pruned by sub_300B90 before EasyDrive queries it.
    if (!addonRelated && !rootInitialization)
        return g_manufacturerGroupInsert(self, parentKey, childKey, flags);

    const bool forceAddonActive =
        addonRelated &&
        !g_enableDiagnostics.load(std::memory_order_relaxed);
    const uint8_t effectiveFlags =
        forceAddonActive ? static_cast<uint8_t>(flags | 1u) : flags;
    uint8_t* result =
        g_manufacturerGroupInsert(self, parentKey, childKey, effectiveFlags);
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return result;

    const uint32_t hit =
        g_manufacturerGroupInsertHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint16_t count = 0;
    uint16_t capacity = 0;
    uint32_t entries = 0;
    uint32_t treeOwner = 0;
    uint32_t treeRoot = 0;
    uint8_t resultFlag = 0;
    const bool resultFlagReadable =
        result && ReadU8(reinterpret_cast<uintptr_t>(result), resultFlag);

    ReadU16(object + 0x04, count);
    ReadU16(object + 0x06, capacity);
    ReadU32(object + 0x0C, entries);
    ReadU32(object + 0x00, treeOwner);
    ReadU32(object + 0x18, treeRoot);

    const char* site = "other";
    if (catalogRootSite)
        site = "catalog-root";
    else if (catalogMakerSite)
        site = "catalog-maker";
    else if (catalogVehicleSite)
        site = "catalog-vehicle";

    LOGF("[addon][manufacturer-edge] hit=%u site=%s caller=%08X parent=%08X child=%08X flags=%u effectiveFlags=%u forced=%u result=%p resultFlag=%u resultFlagReadable=%u count=%u capacity=%u entries=%08X treeOwner=%08X treeRoot=%08X",
         hit, site, static_cast<uint32_t>(caller), parentKey, childKey,
         static_cast<unsigned>(flags),
         static_cast<unsigned>(effectiveFlags),
         forceAddonActive ? 1u : 0u, result,
         static_cast<unsigned>(resultFlag),
         resultFlagReadable ? 1u : 0u,
         static_cast<unsigned>(count),
         static_cast<unsigned>(capacity), entries, treeOwner, treeRoot);
    return result;
}

char __fastcall HookedManufacturerGroupQuery(void* self, void* edx)
{
    if (!g_manufacturerGroupQuery)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerGroupQuery(self);

    // sub_300CA0 evaluates the entire hierarchy from its root node. The
    // root's key is the category marker, not a manufacturer/vehicle ID, so
    // filtering on the root key would silently discard every useful query.
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t rootNode = 0;
    uint32_t rootKey = 0;
    uint16_t rootChildCount = 0;
    uint32_t rootChildren = 0;
    uint16_t activeCount = 0;
    uint16_t activeCapacity = 0;
    uint32_t activeEntries = 0;
    const bool rootReadable =
        ReadU32(object + 0x04, rootNode) && rootNode != 0;
    const bool rootKeyReadable =
        rootReadable && ReadU32(static_cast<uintptr_t>(rootNode), rootKey);
    if (rootReadable) {
        ReadU16(static_cast<uintptr_t>(rootNode) + 0x04, rootChildCount);
        ReadU32(static_cast<uintptr_t>(rootNode) + 0x0C, rootChildren);
    }
    ReadU16(object + 0x08, activeCount);
    ReadU16(object + 0x0A, activeCapacity);
    ReadU32(object + 0x10, activeEntries);

    const char result = g_manufacturerGroupQuery(self);
    const uint32_t hit =
        g_manufacturerGroupQueryHits.fetch_add(1, std::memory_order_relaxed) + 1;

    bool makerFound = false;
    bool vehicleFound = false;
    uint8_t makerFlag = 0;
    uint8_t vehicleFlag = 0;
    const bool activeListReadable =
        activeEntries != 0 && activeCount <= 4096 &&
        ReadableRange(static_cast<uintptr_t>(activeEntries),
                      static_cast<size_t>(activeCount) * 8);
    if (activeListReadable && (hit <= 128)) {
        const uintptr_t entries = static_cast<uintptr_t>(activeEntries);
        for (uint16_t i = 0; i < activeCount; ++i) {
            uint32_t entryKey = 0;
            if (!ReadU32(entries + static_cast<uintptr_t>(i) * 8, entryKey))
                break;
            if (entryKey == kAddonTestManufacturerId) {
                makerFound = ReadU8(entries + static_cast<uintptr_t>(i) * 8 + 4,
                                    makerFlag);
            } else if (entryKey == kAddonTestVehicleId) {
                vehicleFound = ReadU8(entries + static_cast<uintptr_t>(i) * 8 + 4,
                                      vehicleFlag);
            }
            if (makerFound && vehicleFound)
                break;
        }
    }

    if (hit <= 128) {
        LOGF("[addon][manufacturer-query] hit=%u caller=%08X self=%p root=%08X rootKey=%08X rootReadable=%u rootChildCount=%u rootChildren=%08X activeCount=%u activeCapacity=%u activeEntries=%08X activeReadable=%u maker={found:%u flag:%u} vehicle={found:%u flag:%u} result=%u",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress())),
             self, rootNode, rootKey, rootKeyReadable ? 1u : 0u,
             static_cast<unsigned>(rootChildCount), rootChildren,
             static_cast<unsigned>(activeCount),
             static_cast<unsigned>(activeCapacity), activeEntries,
             activeListReadable ? 1u : 0u, makerFound ? 1u : 0u,
             static_cast<unsigned>(makerFlag), vehicleFound ? 1u : 0u,
             static_cast<unsigned>(static_cast<uint8_t>(result)));
    }
    return result;
}

char __fastcall HookedManufacturerGroupRecursiveQuery(
    void* self, void* edx, void* context)
{
    if (!g_manufacturerGroupRecursiveQuery)
        return 0;

    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        // The native hierarchy query recursively visits every category, maker,
        // and vehicle node. In normal play, keep non-category nodes on a true
        // fast path: their pointers are already valid native tree nodes.
        const uintptr_t node = reinterpret_cast<uintptr_t>(self);
        const uint32_t nodeKey =
            *reinterpret_cast<const volatile uint32_t*>(node);
        if (nodeKey != kManufacturerRootCategoryMarker)
            return g_manufacturerGroupRecursiveQuery(self, context);

        // Only the aggregate category needs the ADDON exception. Preserve the
        // original maker -> vehicle existence check without the diagnostic
        // depth tracking, recursive snapshots, or per-node logging.
        uint16_t childCount = 0;
        uint32_t childArray = 0;
        ReadU16(node + 0x04, childCount);
        ReadU32(node + 0x0C, childArray);
        char result = g_manufacturerGroupRecursiveQuery(self, context);
        if (result || !childArray || childCount > 64)
            return result;

        bool addonBranchPresent = false;
        for (uint16_t i = 0; i < childCount; ++i) {
            uint32_t childNode = 0;
            uint32_t childKey = 0;
            if (!ReadU32(static_cast<uintptr_t>(childArray) +
                             static_cast<uintptr_t>(i) * sizeof(uint32_t),
                         childNode) ||
                !childNode ||
                !ReadU32(static_cast<uintptr_t>(childNode), childKey) ||
                childKey != kAddonTestManufacturerId)
                continue;

            uint16_t makerChildCount = 0;
            uint32_t makerChildArray = 0;
            if (!ReadU16(static_cast<uintptr_t>(childNode) + 0x04,
                         makerChildCount) ||
                !ReadU32(static_cast<uintptr_t>(childNode) + 0x0C,
                         makerChildArray) ||
                !makerChildArray || makerChildCount > 16)
                continue;

            for (uint16_t j = 0; j < makerChildCount; ++j) {
                uint32_t vehicleNode = 0;
                uint32_t vehicleKey = 0;
                if (ReadU32(static_cast<uintptr_t>(makerChildArray) +
                                static_cast<uintptr_t>(j) * sizeof(uint32_t),
                            vehicleNode) &&
                    vehicleNode &&
                    ReadU32(static_cast<uintptr_t>(vehicleNode), vehicleKey) &&
                    vehicleKey == kAddonTestVehicleId) {
                    addonBranchPresent = true;
                    break;
                }
            }
            if (addonBranchPresent)
                break;
        }

        if (addonBranchPresent) {
            result = 1;
            // Keep the category active-key cache in sync with the overridden
            // aggregate result, as in the diagnostic implementation.
            const uintptr_t contextAddress =
                reinterpret_cast<uintptr_t>(context);
            uint16_t activeCount = 0;
            uint32_t activeEntries = 0;
            if (ReadU16(contextAddress + 0x04, activeCount) &&
                ReadU32(contextAddress + 0x0C, activeEntries) &&
                activeEntries && activeCount <= 4096) {
                for (uint16_t i = 0; i < activeCount; ++i) {
                    const uintptr_t entry =
                        static_cast<uintptr_t>(activeEntries) +
                        static_cast<uintptr_t>(i) * 8;
                    uint32_t entryKey = 0;
                    if (!ReadU32(entry, entryKey))
                        break;
                    if (entryKey == nodeKey) {
                        const uint8_t activeFlag = 1;
                        SIZE_T written = 0;
                        WriteProcessMemory(GetCurrentProcess(),
                            reinterpret_cast<void*>(entry + 4), &activeFlag,
                            sizeof(activeFlag), &written);
                        break;
                    }
                }
            }
        }
        return result;
    }

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t depthBefore = g_manufacturerGroupRecursiveQueryDepth;
    const bool outermost = depthBefore == 0;
    g_manufacturerGroupRecursiveQueryDepth = depthBefore + 1;
    if (outermost) {
        g_manufacturerGroupRecursiveQueryRootCaller = caller;
        g_manufacturerGroupRecursiveQueryRootDepth = depthBefore;
    }
    const uintptr_t rootCaller = g_manufacturerGroupRecursiveQueryRootCaller;
    const uint32_t rootDepth = g_manufacturerGroupRecursiveQueryRootDepth;
    const bool directRootChild =
        rootDepth != UINT32_MAX && depthBefore == rootDepth + 1;

    const uintptr_t node = reinterpret_cast<uintptr_t>(self);
    uint32_t nodeKey = 0;
    uint16_t childCount = 0;
    uint32_t childArray = 0;
    uint16_t activeCount = 0;
    uint32_t activeEntries = 0;
    ReadU32(node, nodeKey);
    ReadU16(node + 0x04, childCount);
    ReadU32(node + 0x0C, childArray);
    const uintptr_t contextAddress = reinterpret_cast<uintptr_t>(context);
    ReadU16(contextAddress + 0x04, activeCount);
    ReadU32(contextAddress + 0x0C, activeEntries);

    const bool categoryNode = nodeKey == kManufacturerRootCategoryMarker;
    if (categoryNode)
        g_manufacturerGroupCategoryTraceDepth = depthBefore;

    char result = g_manufacturerGroupRecursiveQuery(self, context);
    g_manufacturerGroupRecursiveQueryDepth = depthBefore;

    // The native category aggregate uses AND semantics: one unavailable stock
    // subcategory makes the whole category inactive, even when it contains a
    // valid ADDON manufacturer branch. Keep the exception strictly scoped to
    // the known parent category and verify the complete ADDON maker->vehicle
    // chain before allowing this category to participate in the root query.
    bool addonBranchPresent = false;
    if (categoryNode && !result && childArray && childCount <= 64) {
        for (uint16_t i = 0; i < childCount; ++i) {
            uint32_t childNode = 0;
            uint32_t childKey = 0;
            if (!ReadU32(static_cast<uintptr_t>(childArray) +
                             static_cast<uintptr_t>(i) * sizeof(uint32_t),
                         childNode) ||
                !childNode || !ReadU32(static_cast<uintptr_t>(childNode), childKey) ||
                childKey != kAddonTestManufacturerId)
                continue;

            uint16_t makerChildCount = 0;
            uint32_t makerChildArray = 0;
            if (!ReadU16(static_cast<uintptr_t>(childNode) + 0x04,
                         makerChildCount) ||
                !ReadU32(static_cast<uintptr_t>(childNode) + 0x0C,
                         makerChildArray) ||
                !makerChildArray || makerChildCount > 16)
                continue;

            for (uint16_t j = 0; j < makerChildCount; ++j) {
                uint32_t vehicleNode = 0;
                uint32_t vehicleKey = 0;
                if (ReadU32(static_cast<uintptr_t>(makerChildArray) +
                                static_cast<uintptr_t>(j) * sizeof(uint32_t),
                            vehicleNode) &&
                    vehicleNode &&
                    ReadU32(static_cast<uintptr_t>(vehicleNode), vehicleKey) &&
                    vehicleKey == kAddonTestVehicleId) {
                    addonBranchPresent = true;
                    break;
                }
            }
            if (addonBranchPresent)
                break;
        }
    }

    if (addonBranchPresent) {
        result = 1;
        // Keep the category's cached active-key bit consistent with the
        // overridden recursive result so later selection checks see it too.
        if (activeEntries && activeCount <= 4096) {
            for (uint16_t i = 0; i < activeCount; ++i) {
                const uintptr_t entry =
                    static_cast<uintptr_t>(activeEntries) +
                    static_cast<uintptr_t>(i) * 8;
                uint32_t entryKey = 0;
                if (!ReadU32(entry, entryKey))
                    break;
                if (entryKey == nodeKey) {
                    const uint8_t activeFlag = 1;
                    SIZE_T written = 0;
                    WriteProcessMemory(GetCurrentProcess(),
                        reinterpret_cast<void*>(entry + 4), &activeFlag,
                        sizeof(activeFlag), &written);
                    break;
                }
            }
        }
        static std::atomic<uint32_t> addonCategoryOverrideHits{0};
        const uint32_t overrideHit =
            addonCategoryOverrideHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (overrideHit <= 16) {
            LOGF("[addon][manufacturer-category-addon-override] hit=%u key=%08X manufacturer=%08X vehicle=%08X context=%p result=1",
                 overrideHit, nodeKey, kAddonTestManufacturerId,
                 kAddonTestVehicleId, context);
        }
    }

    const bool directCategoryChild =
        g_manufacturerGroupCategoryTraceDepth != UINT32_MAX &&
        depthBefore == g_manufacturerGroupCategoryTraceDepth + 1;

    // Record the result for every direct child of the outermost root. This
    // distinguishes a category-subtree rejection from a second failing root
    // branch without changing the native traversal or its flags.
    if (directRootChild) {
        static std::atomic<uint32_t> rootChildHits{0};
        const uint32_t hit =
            rootChildHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 64) {
            bool activeFound = false;
            uint8_t activeFlag = 0;
            if (activeEntries && activeCount <= 4096) {
                for (uint16_t i = 0; i < activeCount; ++i) {
                    const uintptr_t entry =
                        static_cast<uintptr_t>(activeEntries) +
                        static_cast<uintptr_t>(i) * 8;
                    uint32_t entryKey = 0;
                    if (!ReadU32(entry, entryKey))
                        break;
                    if (entryKey == nodeKey) {
                        activeFound = ReadU8(entry + 4, activeFlag);
                        break;
                    }
                }
            }
            LOGF("[addon][manufacturer-root-child] hit=%u key=%08X caller=%08X rootCaller=%08X self=%p context=%p result=%u activeFound=%u activeFlag=%u childCount=%u childArray=%08X",
                 hit, nodeKey, static_cast<uint32_t>(caller),
                 static_cast<uint32_t>(rootCaller), self, context,
                 static_cast<unsigned>(static_cast<uint8_t>(result)),
                 activeFound ? 1u : 0u, static_cast<unsigned>(activeFlag),
                 static_cast<unsigned>(childCount), childArray);
        }
    }

    if (nodeKey == kAddonTestManufacturerId ||
        nodeKey == kAddonTestVehicleId ||
        categoryNode || outermost) {
        const uint32_t hit =
            g_manufacturerGroupRecursiveQueryHits.fetch_add(
                1, std::memory_order_relaxed) + 1;
        if (hit <= 256) {
            LOGF("[addon][manufacturer-recursive-query] hit=%u key=%08X caller=%08X rootCaller=%08X self=%p context=%p childCount=%u childArray=%08X activeCount=%u activeEntries=%08X categoryNode=%u outermost=%u result=%u",
                 hit, nodeKey, static_cast<uint32_t>(caller),
                 static_cast<uint32_t>(rootCaller), self, context,
                 static_cast<unsigned>(childCount), childArray,
                 static_cast<unsigned>(activeCount), activeEntries,
                 categoryNode ? 1u : 0u, outermost ? 1u : 0u,
                 static_cast<unsigned>(static_cast<uint8_t>(result)));
        }
    }

    // Diagnostic-only snapshot: show which category children are represented
    // in the active-key table used by sub_300B90's leaf lookup.
    if (categoryNode) {
        static std::atomic<uint32_t> categorySnapshotHits{0};
        const uint32_t snapshotHit =
            categorySnapshotHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (snapshotHit <= 8) {
        uint8_t fallbackFlag = 0;
        const bool fallbackReadable =
            ReadU8(contextAddress + 0x14, fallbackFlag);
        LOGF("[addon][manufacturer-category-snapshot] hit=%u key=%08X children=%u childArray=%08X activeCount=%u activeEntries=%08X fallbackReadable=%u fallback=%u",
             snapshotHit, nodeKey, static_cast<unsigned>(childCount), childArray,
             static_cast<unsigned>(activeCount), activeEntries,
             fallbackReadable ? 1u : 0u,
             static_cast<unsigned>(fallbackFlag));

        if (childArray && childCount <= 64) {
            for (uint16_t i = 0; i < childCount; ++i) {
                uint32_t childNode = 0;
                uint32_t childKey = 0;
                const bool pointerReadable =
                    ReadU32(static_cast<uintptr_t>(childArray) +
                                static_cast<uintptr_t>(i) * sizeof(uint32_t),
                            childNode);
                const bool keyReadable =
                    pointerReadable && childNode &&
                    ReadU32(static_cast<uintptr_t>(childNode), childKey);
                bool activeFound = false;
                uint8_t activeFlag = 0;

                if (keyReadable && activeEntries && activeCount <= 4096) {
                    for (uint16_t j = 0; j < activeCount; ++j) {
                        const uintptr_t entry =
                            static_cast<uintptr_t>(activeEntries) +
                            static_cast<uintptr_t>(j) * 8;
                        uint32_t entryKey = 0;
                        if (!ReadU32(entry, entryKey))
                            break;
                        if (entryKey == childKey) {
                            activeFound =
                                ReadU8(entry + 4, activeFlag);
                            break;
                        }
                    }
                }

                LOGF("[addon][manufacturer-category-child] hit=%u index=%u node=%08X key=%08X pointerReadable=%u keyReadable=%u activeFound=%u activeFlag=%u",
                     snapshotHit, static_cast<unsigned>(i), childNode, childKey,
                     pointerReadable ? 1u : 0u, keyReadable ? 1u : 0u,
                     activeFound ? 1u : 0u,
                     static_cast<unsigned>(activeFlag));
            }
        }
    }
    }

    if (directCategoryChild && result == 0) {
        static std::atomic<uint32_t> rejectedChildHits{0};
        const uint32_t hit =
            rejectedChildHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 128) {
            LOGF("[addon][manufacturer-category-child-rejected] hit=%u key=%08X caller=%08X rootCaller=%08X self=%p childCount=%u childArray=%08X activeCount=%u activeEntries=%08X result=%u",
                 hit, nodeKey, static_cast<uint32_t>(caller),
                 static_cast<uint32_t>(rootCaller), self,
                 static_cast<unsigned>(childCount), childArray,
                 static_cast<unsigned>(activeCount), activeEntries,
                 static_cast<unsigned>(static_cast<uint8_t>(result)));
        }

        // A rejected direct category child is itself a parent node. Dump its
        // descendants after the original recursion has assigned their flags,
        // so we can identify the exact leaf that makes the subtree fail.
        static std::atomic<uint32_t> subtreeDumpHits{0};
        const uint32_t subtreeHit =
            subtreeDumpHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (subtreeHit <= 32) {
            struct PendingCategoryNode {
                uintptr_t node;
                uint32_t parentKey;
                uint16_t index;
                uint8_t depth;
            };
            PendingCategoryNode pending[128]{};
            size_t pendingCount = 1;
            pending[0] = {node, 0, 0, 0};
            size_t dumped = 0;

            while (pendingCount && dumped < 128) {
                const PendingCategoryNode current = pending[--pendingCount];
                uint32_t key = 0;
                uint16_t descendants = 0;
                uint32_t descendantsArray = 0;
                const bool keyReadable = ReadU32(current.node, key);
                const bool countReadable =
                    ReadU16(current.node + 0x04, descendants);
                const bool arrayReadable =
                    ReadU32(current.node + 0x0C, descendantsArray);

                bool flagFound = false;
                uint8_t storedFlag = 0;
                if (keyReadable && activeEntries && activeCount <= 4096) {
                    for (uint16_t j = 0; j < activeCount; ++j) {
                        const uintptr_t entry =
                            static_cast<uintptr_t>(activeEntries) +
                            static_cast<uintptr_t>(j) * 8;
                        uint32_t entryKey = 0;
                        if (!ReadU32(entry, entryKey))
                            break;
                        if (entryKey == key) {
                            flagFound = ReadU8(entry + 4, storedFlag);
                            break;
                        }
                    }
                }

                LOGF("[addon][manufacturer-category-descendant] dump=%u depth=%u parent=%08X index=%u node=%08X key=%08X keyReadable=%u children=%u countReadable=%u childArray=%08X arrayReadable=%u flagFound=%u storedFlag=%u",
                     subtreeHit, static_cast<unsigned>(current.depth),
                     current.parentKey, static_cast<unsigned>(current.index),
                     static_cast<uint32_t>(current.node), key,
                     keyReadable ? 1u : 0u,
                     static_cast<unsigned>(descendants),
                     countReadable ? 1u : 0u, descendantsArray,
                     arrayReadable ? 1u : 0u, flagFound ? 1u : 0u,
                     static_cast<unsigned>(storedFlag));
                ++dumped;

                if (!keyReadable || !countReadable || !arrayReadable ||
                    !descendantsArray || !descendants ||
                    current.depth >= 4 || descendants > 64)
                    continue;

                for (uint16_t j = 0; j < descendants; ++j) {
                    uint32_t childNode = 0;
                    if (!ReadU32(static_cast<uintptr_t>(descendantsArray) +
                                     static_cast<uintptr_t>(j) * sizeof(uint32_t),
                                 childNode) ||
                        !childNode || pendingCount >= 128)
                        continue;
                    pending[pendingCount++] = {
                        static_cast<uintptr_t>(childNode), key, j,
                        static_cast<uint8_t>(current.depth + 1)};
                }
            }
        }
    }

    if (categoryNode)
        g_manufacturerGroupCategoryTraceDepth = UINT32_MAX;
    if (outermost) {
        g_manufacturerGroupRecursiveQueryRootCaller = 0;
        g_manufacturerGroupRecursiveQueryRootDepth = UINT32_MAX;
    }
    return result;
}

bool ReadManufacturerGroupKeyFlag(uint32_t entries32, uint16_t count,
                                      uint32_t key, uint8_t& flag)
{
    flag = 0;
    if (!entries32 || count > 4096)
        return false;

    const uintptr_t entries = static_cast<uintptr_t>(entries32);
    if (!ReadableRange(entries, static_cast<size_t>(count) * 8))
        return false;

    for (uint16_t i = 0; i < count; ++i) {
        uint32_t entryKey = 0;
        if (!ReadU32(entries + static_cast<uintptr_t>(i) * 8, entryKey))
            return false;
        if (entryKey == key)
            return ReadU8(entries + static_cast<uintptr_t>(i) * 8 + 4, flag);
    }
    return false;
}

int __fastcall HookedManufacturerGroupSelect(
    void* self, void* edx, int context, int callback, uint32_t key)
{
    if (!g_manufacturerGroupSelect)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerGroupSelect(self, context, callback, key);

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t rootBefore = 0;
    uint16_t countBefore = 0;
    uint16_t capacityBefore = 0;
    uint32_t entriesBefore = 0;
    uint8_t flagBefore = 0;
    ReadU32(object, rootBefore);
    ReadU16(object + 0x04, countBefore);
    ReadU16(object + 0x06, capacityBefore);
    ReadU32(object + 0x0C, entriesBefore);
    const bool foundBefore = ReadManufacturerGroupKeyFlag(
        entriesBefore, countBefore, key, flagBefore);

    const int result = g_manufacturerGroupSelect(self, context, callback, key);

    uint32_t rootAfter = 0;
    uint16_t countAfter = 0;
    uint16_t capacityAfter = 0;
    uint32_t entriesAfter = 0;
    uint8_t flagAfter = 0;
    ReadU32(object, rootAfter);
    ReadU16(object + 0x04, countAfter);
    ReadU16(object + 0x06, capacityAfter);
    ReadU32(object + 0x0C, entriesAfter);
    const bool foundAfter = ReadManufacturerGroupKeyFlag(
        entriesAfter, countAfter, key, flagAfter);

    const uint32_t hit =
        g_manufacturerGroupSelectHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128 || key == kAddonTestManufacturerId ||
        key == kAddonTestVehicleId) {
        LOGF("[addon][manufacturer-select] hit=%u caller=%08X self=%p key=%08X context=%08X callback=%08X root=%08X->%08X before={count:%u capacity:%u entries:%08X found:%u flag:%u} after={count:%u capacity:%u entries:%08X found:%u flag:%u} result=%d",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress())),
             self, key, static_cast<uint32_t>(context),
             static_cast<uint32_t>(callback), rootBefore, rootAfter,
             static_cast<unsigned>(countBefore),
             static_cast<unsigned>(capacityBefore), entriesBefore,
             foundBefore ? 1u : 0u, static_cast<unsigned>(flagBefore),
             static_cast<unsigned>(countAfter),
             static_cast<unsigned>(capacityAfter), entriesAfter,
             foundAfter ? 1u : 0u, static_cast<unsigned>(flagAfter), result);
    }
    return result;
}

int __cdecl HookedManufacturerScalarCallback(int value)
{
    if (!g_manufacturerScalarCallback)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerScalarCallback(value);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t hit =
        g_manufacturerScalarCallbackHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128 || static_cast<uint32_t>(value) == kAddonTestManufacturerId ||
        static_cast<uint32_t>(value) == kAddonTestVehicleId) {
        LOGF("[addon][manufacturer-scalar-callback] phase=before hit=%u value=%08X caller=%08X",
             hit, static_cast<uint32_t>(value), static_cast<uint32_t>(caller));
    }

    const int result = g_manufacturerScalarCallback(value);
    if (hit <= 128 || static_cast<uint32_t>(value) == kAddonTestManufacturerId ||
        static_cast<uint32_t>(value) == kAddonTestVehicleId) {
        LOGF("[addon][manufacturer-scalar-callback] phase=after hit=%u value=%08X result=%d caller=%08X",
             hit, static_cast<uint32_t>(value), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedManufacturerScalarSelectBranch(
    void* self, void* edx, int valueId)
{
    if (!g_manufacturerScalarSelectBranch)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerScalarSelectBranch(self, valueId);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_manufacturerScalarSelectBranch(self, valueId);
    const uint32_t hit =
        g_manufacturerScalarSelectBranchHits.fetch_add(
            1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][manufacturer-scalar-select-branch] hit=%u self=%p valueId=%08X result=%d caller=%08X",
             hit, self, static_cast<uint32_t>(valueId), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

char* __fastcall HookedManufacturerScalarFallback(
    void* self, void* edx, int valueId)
{
    if (!g_manufacturerScalarFallback)
        return nullptr;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerScalarFallback(self, valueId);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    char* const result = g_manufacturerScalarFallback(self, valueId);
    const uint32_t hit =
        g_manufacturerScalarFallbackHits.fetch_add(
            1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][manufacturer-scalar-fallback] hit=%u self=%p valueId=%08X result=%p caller=%08X",
             hit, self, static_cast<uint32_t>(valueId), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

char __fastcall HookedManufacturerSoloModeGate(void* self, void* edx)
{
    if (!g_manufacturerSoloModeGate)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerSoloModeGate(self, edx);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const char result = g_manufacturerSoloModeGate(self, edx);
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller == imageBase + 0x00274DB6) {
        LOGF("[addon][manufacturer-solo-mode-gate] self=%p state=%u caller=%08X",
             self, static_cast<unsigned>(result != 0),
             static_cast<uint32_t>(caller));
    }
    return result;
}

void LogManufacturerScalarLookupCandidates(
    void* object, int decodedValue, uint32_t hit)
{
    const uintptr_t self = reinterpret_cast<uintptr_t>(object);
    uint32_t collectionBase32 = 0;
    uint32_t collectionOffset = 0;
    uint32_t resourceData32 = 0;
    uint32_t entries32 = 0;
    uint32_t globalKey = 0;
    uint16_t entryCount = 0;

    if (!ReadU32(self + 0x84, collectionBase32) || !collectionBase32 ||
        !ReadU32(self + 0x88, collectionOffset) ||
        !ReadU32(static_cast<uintptr_t>(collectionBase32) + 0x28, resourceData32) ||
        !resourceData32 ||
        static_cast<uintptr_t>(resourceData32) >
            std::numeric_limits<uintptr_t>::max() - collectionOffset - 0x18) {
        LOGF("[addon][manufacturer-scalar-lookup-table] hit=%u decoded=%08X readable=0 reason=header",
             hit, static_cast<uint32_t>(decodedValue));
        return;
    }

    const uintptr_t table = static_cast<uintptr_t>(resourceData32) + collectionOffset;
    if (!ReadU16(table + 0x14, entryCount) ||
        !ReadU32(table + 0x10, entries32) || !entries32 ||
        !ReadU32(0x011A2678u, globalKey)) {
        LOGF("[addon][manufacturer-scalar-lookup-table] hit=%u decoded=%08X readable=0 reason=entries",
             hit, static_cast<uint32_t>(decodedValue));
        return;
    }

    constexpr uint32_t kMaxEntries = 1024;
    constexpr uint32_t kMaxComponents = 256;
    constexpr uint32_t kMaxPrintedCandidates = 32;
    const uint32_t scanCount = entryCount < kMaxEntries ? entryCount : kMaxEntries;
    if (scanCount && !IsValidReadArray(entries32, scanCount, sizeof(uint32_t))) {
        LOGF("[addon][manufacturer-scalar-lookup-table] hit=%u decoded=%08X readable=0 reason=array count=%u entries=%08X globalKey=%08X",
             hit, static_cast<uint32_t>(decodedValue), entryCount, entries32, globalKey);
        return;
    }

    using ResolveComponentValue = uintptr_t (__thiscall*)(
        void* componentRecord, void* resourceItem, int zero);
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto resolveComponentValue =
        reinterpret_cast<ResolveComponentValue>(imageBase + 0x0000E810);

    uint32_t readableItems = 0;
    uint32_t unreadableItems = 0;
    uint32_t itemsWithGlobalKey = 0;
    uint32_t resolvedCandidates = 0;
    uint32_t exactMatches = 0;
    uint32_t printedCandidates = 0;

    LOGF("[addon][manufacturer-scalar-lookup-table] hit=%u decoded=%08X object=%08X collection=%08X offset=%08X data=%08X count=%u entries=%08X globalKey=%08X",
         hit, static_cast<uint32_t>(decodedValue), static_cast<uint32_t>(self),
         collectionBase32, collectionOffset, resourceData32,
         static_cast<unsigned>(entryCount), entries32, globalKey);

    for (uint32_t i = 0; i < scanCount; ++i) {
        uint32_t item32 = 0;
        if (!ReadU32(static_cast<uintptr_t>(entries32) + i * sizeof(uint32_t), item32) ||
            !item32) {
            ++unreadableItems;
            continue;
        }

        const uintptr_t item = static_cast<uintptr_t>(item32);
        uint32_t root32 = 0;
        uint32_t itemOffset = 0;
        uint32_t componentData32 = 0;
        if (!ReadU32(item, root32) || !root32 ||
            !ReadU32(item + 0x04, itemOffset) ||
            !ReadU32(static_cast<uintptr_t>(root32) + 0x28, componentData32) ||
            !componentData32 ||
            static_cast<uintptr_t>(componentData32) >
                std::numeric_limits<uintptr_t>::max() - itemOffset - 0x10) {
            ++unreadableItems;
            continue;
        }

        const uintptr_t componentHeader =
            static_cast<uintptr_t>(componentData32) + itemOffset;
        uint16_t componentCount = 0;
        uint32_t componentRecords32 = 0;
        if (!ReadU16(componentHeader + 0x02, componentCount) ||
            !ReadU32(componentHeader + 0x0C, componentRecords32) ||
            (componentCount && !componentRecords32)) {
            ++unreadableItems;
            continue;
        }

        ++readableItems;
        const uint32_t componentScanCount =
            componentCount < kMaxComponents ? componentCount : kMaxComponents;
        bool foundGlobalKey = false;
        uint32_t foundComponentIndex = 0xFFFFFFFFu;
        uint32_t candidateValue = 0;
        uint32_t resultPointer32 = 0;

        for (uint32_t j = 0; j < componentScanCount; ++j) {
            const uintptr_t record = static_cast<uintptr_t>(componentRecords32) +
                                     static_cast<uintptr_t>(j) * 28u;
            uint32_t componentKey = 0;
            if (!ReadU32(record + 0x0C, componentKey))
                continue;
            if (componentKey != globalKey)
                continue;

            foundGlobalKey = true;
            foundComponentIndex = j;
            // sub_2EBAE0 passes the component-record base in ECX,
            // the resource item in arg1, and zero in arg2.
            const uintptr_t resolved =
                resolveComponentValue(reinterpret_cast<void*>(record),
                                      reinterpret_cast<void*>(item), 0);
            if (resolved <= 0xFFFFFFFFu)
                resultPointer32 = static_cast<uint32_t>(resolved);
            ReadU32(resolved, candidateValue);
            break;
        }

        if (!foundGlobalKey)
            continue;

        ++itemsWithGlobalKey;
        if (resultPointer32)
            ++resolvedCandidates;
        const bool exact = candidateValue == static_cast<uint32_t>(decodedValue);
        if (exact)
            ++exactMatches;

        if (printedCandidates < kMaxPrintedCandidates) {
            LOGF("[addon][manufacturer-scalar-lookup-candidate] hit=%u index=%u item=%08X components=%u componentIndex=%u resultPtr=%08X value=%08X exact=%u",
                 hit, i, item32, static_cast<unsigned>(componentCount),
                 foundComponentIndex, resultPointer32, candidateValue,
                 exact ? 1u : 0u);
            ++printedCandidates;
        }
    }

    LOGF("[addon][manufacturer-scalar-lookup-table-summary] hit=%u decoded=%08X scanned=%u readable=%u unreadable=%u globalKeyItems=%u resolved=%u exactMatches=%u printed=%u truncated=%u",
         hit, static_cast<uint32_t>(decodedValue), scanCount, readableItems,
         unreadableItems, itemsWithGlobalKey, resolvedCandidates, exactMatches,
         printedCandidates, entryCount > scanCount ? 1u : 0u);
}

int __fastcall HookedManufacturerScalarLookup(
    void* self, void* edx, int decodedValue)
{
    if (!g_manufacturerScalarLookup)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerScalarLookup(self, edx, decodedValue);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_manufacturerScalarLookup(self, edx, decodedValue);
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller == imageBase + 0x00274DE6) {
        static std::atomic<uint32_t> candidateTraceHits{0};
        const uint32_t hit = candidateTraceHits.fetch_add(1) + 1;
        LogManufacturerScalarLookupCandidates(self, decodedValue, hit);
        LOGF("[addon][manufacturer-scalar-lookup] self=%p decodedValue=%08X lookupResult=%08X caller=%08X",
             self, static_cast<uint32_t>(decodedValue),
             static_cast<uint32_t>(result), static_cast<uint32_t>(caller));
    }
    return result;
}

int __cdecl HookedManufacturerPairCallback(int arguments)
{
    if (!g_manufacturerPairCallback)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerPairCallback(arguments);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t hit =
        g_manufacturerPairCallbackHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][manufacturer-pair-callback] phase=before hit=%u arguments=%08X caller=%08X",
             hit, static_cast<uint32_t>(arguments),
             static_cast<uint32_t>(caller));
    }

    const int result = g_manufacturerPairCallback(arguments);
    if (hit <= 128) {
        LOGF("[addon][manufacturer-pair-callback] phase=after hit=%u arguments=%08X result=%d caller=%08X",
             hit, static_cast<uint32_t>(arguments), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

struct ManufacturerOutputListSnapshot {
    bool readable = false;
    uint16_t count = 0;
    uint32_t array = 0;
    uint32_t addonVehicleIndex = UINT32_MAX;
    uint32_t addonManufacturerIndex = UINT32_MAX;
    uint32_t donorIndex = UINT32_MAX;
    uint8_t addonVehicleFlag = 0;
    uint8_t addonManufacturerFlag = 0;
    uint8_t donorFlag = 0;
};

// sub_305C90 and sub_3042D0 build their result in the sorted list
// embedded at self+4. Its count is a uint16 at list+4 and its 8-byte
// records start at the pointer stored at list+12.
ManufacturerOutputListSnapshot CaptureManufacturerOutputList(void* self)
{
    ManufacturerOutputListSnapshot snapshot{};
    if (!self)
        return snapshot;

    const uintptr_t list = reinterpret_cast<uintptr_t>(self) + 0x04;
    if (!ReadU16(list + 0x04, snapshot.count) ||
        !ReadU32(list + 0x0C, snapshot.array) ||
        snapshot.count > 4096)
        return snapshot;

    if (snapshot.count != 0 &&
        (!snapshot.array ||
         !ReadableRange(static_cast<uintptr_t>(snapshot.array),
                        static_cast<size_t>(snapshot.count) * 8)))
        return snapshot;

    snapshot.readable = true;
    for (uint32_t i = 0; i < snapshot.count; ++i) {
        const uintptr_t record =
            static_cast<uintptr_t>(snapshot.array) +
            static_cast<uintptr_t>(i) * 8;
        uint32_t id = 0;
        uint8_t flag = 0;
        if (!ReadU32(record, id))
            break;
        ReadU8(record + 4, flag);

        if (id == kAddonTestVehicleId) {
            snapshot.addonVehicleIndex = i;
            snapshot.addonVehicleFlag = flag;
        } else if (id == kAddonTestManufacturerId) {
            snapshot.addonManufacturerIndex = i;
            snapshot.addonManufacturerFlag = flag;
        } else if (id == kDonorVehicleId) {
            snapshot.donorIndex = i;
            snapshot.donorFlag = flag;
        }
    }
    return snapshot;
}

int __fastcall HookedManufacturerSecondaryCatalogBuild(
    void* self, void* edx)
{
    if (!g_manufacturerSecondaryCatalogBuild)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerSecondaryCatalogBuild(self, edx);

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

    uint32_t contextOffset = 0;
    uint32_t sourceListSlot = 0;
    uint32_t sourceList = 0;
    uint32_t sourceCount = 0;
    uint32_t sourceContextOffset = 0;
    uint32_t stateTableSlot = 0;
    uint32_t sourceStateBase = 0;
    uint32_t sourceStateIndex = 0;
    uint32_t filterTableSlot = 0;
    uint32_t vehicleFilter = 0;
    uint32_t vehicleFilterArray = 0;
    uint32_t vehicleFilterCount = 0;
    uint32_t vehicleFilterObject2C = 0;
    uint32_t descriptor = 0;
    uint32_t descriptorOffset = 0;
    uint32_t descriptorBase = 0;
    uint32_t chunk = 0;
    uint32_t itemArray = 0;
    uint32_t selectedVehicle = 0;
    uint16_t itemCount = 0;

    const bool contextReadable =
        ReadU32(object + 0x28, contextOffset);
    // The instruction is mov ecx, [eax+0x2F404], with eax = self+0x28.
    // These are fields inside the manager block, not module-relative globals.
    const uintptr_t sourceSlotAddress =
        static_cast<uintptr_t>(contextOffset) +
        kSecondaryCatalogFilterTableOffset;
    sourceListSlot = static_cast<uint32_t>(sourceSlotAddress);
    const bool sourceSlotRead =
        contextReadable && ReadU32(sourceSlotAddress, sourceList);
    const bool sourceListNonNull = sourceSlotRead && sourceList != 0;
    const bool sourceSlotReadable = sourceListNonNull;
    const bool sourceCountReadable =
        sourceSlotReadable &&
        ReadU32(static_cast<uintptr_t>(sourceList) + 110 * sizeof(uint32_t),
                sourceCount);

    // sub_2823F0 validates v25 by reading v25+4 as an offset into dword_2F3DC,
    // then checking the context's +42676 state index. Capture that exact gate.
    const bool sourceContextReadable =
        sourceSlotReadable &&
        ReadU32(static_cast<uintptr_t>(sourceList) + 4, sourceContextOffset);
    const uintptr_t stateSlotAddress =
        static_cast<uintptr_t>(sourceContextOffset) +
        kSecondaryCatalogStateTableOffset;
    stateTableSlot = static_cast<uint32_t>(stateSlotAddress);
    const bool stateSlotRead =
        sourceContextReadable && ReadU32(stateSlotAddress, sourceStateBase);
    const bool sourceStateIndexReadable =
        stateSlotRead && sourceStateBase != 0 &&
        ReadU32(static_cast<uintptr_t>(sourceStateBase) + 42676,
                sourceStateIndex);

    // sub_3042D0 also selects the independent VehicleFilter through
    // dword_2F3E4 using the same context offset.
    const uintptr_t filterSlotAddress =
        static_cast<uintptr_t>(contextOffset) +
        kSecondaryCatalogVehicleFilterTableOffset;
    filterTableSlot = static_cast<uint32_t>(filterSlotAddress);
    const bool filterSlotRead =
        contextReadable && ReadU32(filterSlotAddress, vehicleFilter);
    const bool filterObjectReadable =
        filterSlotRead && vehicleFilter != 0 &&
        ReadU32(static_cast<uintptr_t>(vehicleFilter) + 4,
                vehicleFilterArray) &&
        ReadU32(static_cast<uintptr_t>(vehicleFilter) + 0x0C,
                vehicleFilterCount) &&
        ReadU32(static_cast<uintptr_t>(vehicleFilter) + 0x2C,
                vehicleFilterObject2C);

    bool filterArrayReadable = false;
    bool filterAddonFound = false;
    if (filterObjectReadable && vehicleFilterArray &&
        vehicleFilterCount <= 32768) {
        filterArrayReadable = ReadableRange(
            static_cast<uintptr_t>(vehicleFilterArray),
            static_cast<size_t>(vehicleFilterCount) * 8);
        if (filterArrayReadable) {
            uint32_t low = 0;
            uint32_t high = vehicleFilterCount;
            while (low < high) {
                const uint32_t middle = low + (high - low) / 2;
                uint32_t candidateId = 0;
                if (!ReadU32(static_cast<uintptr_t>(vehicleFilterArray) +
                                 static_cast<uintptr_t>(middle) * 8,
                             candidateId)) {
                    filterArrayReadable = false;
                    break;
                }
                if (candidateId < kAddonTestVehicleId)
                    low = middle + 1;
                else
                    high = middle;
            }
            if (filterArrayReadable && low < vehicleFilterCount) {
                uint32_t candidateId = 0;
                filterAddonFound =
                    ReadU32(static_cast<uintptr_t>(vehicleFilterArray) +
                                static_cast<uintptr_t>(low) * 8,
                            candidateId) &&
                    candidateId == kAddonTestVehicleId;
            }
        }
    }

    bool descriptorReadable = false;
    bool chunkReadable = false;
    bool itemArrayReadable = false;
    if (sourceSlotReadable) {
        descriptorReadable =
            ReadU32(static_cast<uintptr_t>(sourceList) + 104 * sizeof(uint32_t),
                    descriptor) &&
            ReadU32(static_cast<uintptr_t>(sourceList) + 105 * sizeof(uint32_t),
                    descriptorOffset) &&
            descriptor != 0;
        if (descriptorReadable &&
            ReadU32(static_cast<uintptr_t>(descriptor) + 0x28,
                    descriptorBase)) {
            const uintptr_t chunkAddress =
                static_cast<uintptr_t>(descriptorBase) + descriptorOffset;
            chunk = static_cast<uint32_t>(chunkAddress);
            chunkReadable =
                ReadU16(chunkAddress + 0x14, itemCount) &&
                ReadU32(chunkAddress + 0x10, itemArray);
            itemArrayReadable = chunkReadable &&
                itemArray != 0 && itemCount <= 4096 &&
                ReadableRange(static_cast<uintptr_t>(itemArray),
                              static_cast<size_t>(itemCount) * sizeof(uint32_t));
        }
    }

    ReadU32(object + 0x24, selectedVehicle);

    uint32_t scanned = 0;
    uint32_t addonIndex = UINT32_MAX;
    uint32_t addonOccurrences = 0;
    uint32_t firstVehicle = 0;
    uint32_t lastVehicle = 0;
    if (itemArrayReadable) {
        // The array entries are absolute pointers to metadata records.
        // sub_283410 converts each pointer to a descriptor-relative offset,
        // then sub_3042D0 adds descriptorBase back before reading record+0x14.
        const uint32_t scanCount = itemCount;
        for (uint32_t i = 0; i < scanCount; ++i) {
            uint32_t item = 0;
            uint32_t vehicleId = 0;
            if (!ReadU32(static_cast<uintptr_t>(itemArray) +
                         static_cast<uintptr_t>(i) * sizeof(uint32_t), item) ||
                !item ||
                !ReadU32(static_cast<uintptr_t>(item) + 0x14, vehicleId))
                break;
            if (scanned == 0)
                firstVehicle = vehicleId;
            lastVehicle = vehicleId;
            if (vehicleId == kAddonTestVehicleId) {
                addonIndex = i;
                ++addonOccurrences;
            }
            ++scanned;
        }
    }

    const int result = g_manufacturerSecondaryCatalogBuild(self, edx);
    const ManufacturerOutputListSnapshot output =
        CaptureManufacturerOutputList(self);
    const uint32_t hit =
        g_manufacturerSecondaryCatalogBuildHits.fetch_add(
            1, std::memory_order_relaxed) + 1;
    if (hit <= 64) {
        LOGF("[addon][secondary-catalog] hit=%u caller=%08X self=%p imageBase=%08X contextOffset=%08X contextReadable=%u sourceListSlot=%08X sourceList=%08X sourceSlotRead=%u sourceListNonNull=%u sourceSlotReadable=%u sourceCount=%u sourceCountReadable=%u sourceContextOffset=%08X sourceContextReadable=%u stateTableSlot=%08X stateSlotRead=%u sourceStateBase=%08X sourceStateIndex=%u sourceStateIndexReadable=%u stateGatePass=%u filterTableSlot=%08X filterSlotRead=%u vehicleFilter=%08X filterObjectReadable=%u filterArray=%08X filterArrayReadable=%u filterCount=%u filterObject2C=%08X filterAddonFound=%u descriptor=%08X descriptorOffset=%08X descriptorBase=%08X descriptorReadable=%u chunk=%08X chunkReadable=%u itemCount=%u itemArray=%08X itemArrayReadable=%u scanned=%u addonOccurrences=%u addonIndex=%08X firstVehicle=%u lastVehicle=%u selectedVehicle=%u outputReadable=%u outputCount=%u outputAddonVehicleIndex=%u outputAddonVehicleFlag=%u outputAddonManufacturerIndex=%u outputAddonManufacturerFlag=%u outputDonorIndex=%u outputDonorFlag=%u result=%d",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress())),
             self, static_cast<uint32_t>(imageBase), contextOffset,
             contextReadable ? 1u : 0u, sourceListSlot, sourceList,
             sourceSlotRead ? 1u : 0u, sourceListNonNull ? 1u : 0u,
              sourceSlotReadable ? 1u : 0u, sourceCount,
             sourceCountReadable ? 1u : 0u, sourceContextOffset,
              sourceContextReadable ? 1u : 0u, stateTableSlot,
              stateSlotRead ? 1u : 0u, sourceStateBase, sourceStateIndex,
              sourceStateIndexReadable ? 1u : 0u,
              sourceStateIndexReadable && sourceStateIndex <= 0x0B ? 1u : 0u,
              filterTableSlot, filterSlotRead ? 1u : 0u, vehicleFilter,
              filterObjectReadable ? 1u : 0u, vehicleFilterArray,
              filterArrayReadable ? 1u : 0u, vehicleFilterCount,
              vehicleFilterObject2C, filterAddonFound ? 1u : 0u,
              descriptor,
             descriptorOffset, descriptorBase, descriptorReadable ? 1u : 0u,
             chunk, chunkReadable ? 1u : 0u, static_cast<unsigned>(itemCount),
             itemArray, itemArrayReadable ? 1u : 0u, scanned,
             addonOccurrences, addonIndex, firstVehicle, lastVehicle,
             selectedVehicle, output.readable ? 1u : 0u,
             static_cast<unsigned>(output.count), output.addonVehicleIndex,
             static_cast<unsigned>(output.addonVehicleFlag),
             output.addonManufacturerIndex,
             static_cast<unsigned>(output.addonManufacturerFlag),
             output.donorIndex, static_cast<unsigned>(output.donorFlag), result);
    }
    return result;
}

int __fastcall HookedManufacturerGroupMark(
    void* self, void* edx, uint32_t contextKey, uint32_t markerKey)
{
    if (!g_manufacturerGroupMark)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerGroupMark(self, contextKey, markerKey);

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint16_t countBefore = 0;
    uint16_t capacityBefore = 0;
    uint32_t entriesBefore = 0;
    uint8_t makerFlagBefore = 0;
    uint8_t vehicleFlagBefore = 0;
    ReadU16(object + 0x04, countBefore);
    ReadU16(object + 0x06, capacityBefore);
    ReadU32(object + 0x0C, entriesBefore);
    const bool makerFoundBefore = ReadManufacturerGroupKeyFlag(
        entriesBefore, countBefore, kAddonTestManufacturerId, makerFlagBefore);
    const bool vehicleFoundBefore = ReadManufacturerGroupKeyFlag(
        entriesBefore, countBefore, kAddonTestVehicleId, vehicleFlagBefore);

    const int result = g_manufacturerGroupMark(self, contextKey, markerKey);

    uint16_t countAfter = 0;
    uint16_t capacityAfter = 0;
    uint32_t entriesAfter = 0;
    uint8_t makerFlagAfter = 0;
    uint8_t vehicleFlagAfter = 0;
    ReadU16(object + 0x04, countAfter);
    ReadU16(object + 0x06, capacityAfter);
    ReadU32(object + 0x0C, entriesAfter);
    const bool makerFoundAfter = ReadManufacturerGroupKeyFlag(
        entriesAfter, countAfter, kAddonTestManufacturerId, makerFlagAfter);
    const bool vehicleFoundAfter = ReadManufacturerGroupKeyFlag(
        entriesAfter, countAfter, kAddonTestVehicleId, vehicleFlagAfter);

    const uint32_t hit =
        g_manufacturerGroupMarkHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 64 || makerFoundBefore || vehicleFoundBefore ||
        makerFoundAfter || vehicleFoundAfter) {
        const uintptr_t caller =
            reinterpret_cast<uintptr_t>(_ReturnAddress());
        LOGF("[addon][manufacturer-mark] hit=%u caller=%08X self=%p context=%08X marker=%08X result=%d before={count:%u capacity:%u entries:%08X maker:{found:%u flag:%u} vehicle:{found:%u flag:%u}} after={count:%u capacity:%u entries:%08X maker:{found:%u flag:%u} vehicle:{found:%u flag:%u}}",
             hit, static_cast<uint32_t>(caller), self, contextKey, markerKey, result,
             static_cast<unsigned>(countBefore),
             static_cast<unsigned>(capacityBefore), entriesBefore,
             makerFoundBefore ? 1u : 0u, static_cast<unsigned>(makerFlagBefore),
             vehicleFoundBefore ? 1u : 0u, static_cast<unsigned>(vehicleFlagBefore),
             static_cast<unsigned>(countAfter),
             static_cast<unsigned>(capacityAfter), entriesAfter,
             makerFoundAfter ? 1u : 0u, static_cast<unsigned>(makerFlagAfter),
             vehicleFoundAfter ? 1u : 0u, static_cast<unsigned>(vehicleFlagAfter));
    }
    return result;
}


char __fastcall HookedManufacturerResourceRecordFilter(
    void* self, void* edx, void* record)
{
    if (!g_manufacturerResourceRecordFilter)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerResourceRecordFilter(self, record);

    const char result = g_manufacturerResourceRecordFilter(self, record);
    if (result)
        return result;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t moduleBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    // These are the return addresses after sub_337830 calls in sub_323AD0
    // (resource-key extraction) and sub_323940 (resource record counting).
    const bool manufacturerResourcePath =
        caller == moduleBase + 0x00324BA0 ||
        caller == moduleBase + 0x00324A34;
    if (!manufacturerResourcePath)
        return result;

    const uint32_t hit =
        g_manufacturerResourceRecordFilterRejectHits.fetch_add(
            1, std::memory_order_relaxed) + 1;
    if (hit > 256)
        return result;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t predicateCount = 0;
    uint32_t schema = 0;
    const bool countReadable = ReadU32(object + 0x170, predicateCount);
    const bool schemaReadable = ReadU32(object + 0x174, schema);
    LOGF("[addon][manufacturer-resource-predicate-reject] hit=%u caller=%08X record=%p predicateCount=%u countReadable=%u schema=%08X schemaReadable=%u",
         hit, static_cast<uint32_t>(caller), record, predicateCount,
         countReadable ? 1u : 0u, schema, schemaReadable ? 1u : 0u);

    const uint32_t dumpCount = countReadable
        ? (predicateCount < 16 ? predicateCount : 16) : 0;
    for (uint32_t i = 0; i < dumpCount; ++i) {
        const uintptr_t entry = object + static_cast<uintptr_t>(i) * 16;
        uint32_t callback = 0;
        uint32_t parameter = 0;
        uint16_t expected = 0;
        uint8_t fieldIndex = 0;
        uint8_t fieldFlags = 0;
        const bool readable =
            ReadU32(entry, callback) &&
            ReadU8(entry + 8, fieldIndex) &&
            ReadU8(entry + 9, fieldFlags) &&
            ReadU16(entry + 10, expected) &&
            ReadU32(entry + 12, parameter);
        LOGF("[addon][manufacturer-resource-predicate] hit=%u index=%u readable=%u callback=%08X fieldIndex=%u fieldFlags=%u expected=%04X parameter=%08X",
             hit, i, readable ? 1u : 0u, callback,
             static_cast<unsigned>(fieldIndex),
             static_cast<unsigned>(fieldFlags), expected, parameter);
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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_vehicleFindEntryById(self, vehicleId);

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_vehicleFindIndexById(self, vehicleId);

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
    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t moduleBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    // Return addresses for the three VehicleFilter calls inside sub_3042D0:
    // category loop, descriptor-derived special entries, and variants.
    const bool fromSecondaryCatalog =
        caller == moduleBase + 0x003055F5 ||
        caller == moduleBase + 0x003056CC ||
        caller == moduleBase + 0x00305793;
    const bool diagnostics =
        g_enableDiagnostics.load(std::memory_order_relaxed);
    if (addonVehicle && !diagnostics) {
        const BOOL originalResult = g_vehicleFilterContains(self, vehicleId);
        const uint32_t hit =
            g_testVehicleFilterHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (fromSecondaryCatalog) {
            const uint32_t queryHit =
                g_secondaryCatalogFilterQueryHits.fetch_add(
                    1, std::memory_order_relaxed) + 1;
            if (queryHit <= 256)
                LOGF("[addon][secondary-filter-query] hit=%u filter=%p requested=%u original=%d returned=1 caller=%08X",
                     queryHit, self, vehicleId, static_cast<int>(originalResult),
                     static_cast<uint32_t>(caller));
        }
        if (hit <= 128) {
            uint32_t array = 0, count = 0, object2C = 0;
            const uintptr_t filter = reinterpret_cast<uintptr_t>(self);
            ReadU32(filter + 0x04, array);
            ReadU32(filter + 0x0C, count);
            ReadU32(filter + 0x2C, object2C);
            LOGF("[addon][vehicle-filter] hit=%u source=lightweight filter=%p requested=%u original=%d forced=1 array=%08X count=%u object2C=%08X caller=%08X",
                 hit, self, vehicleId, static_cast<int>(originalResult),
                 array, count, object2C, static_cast<uint32_t>(caller));
        }
        return TRUE;
    }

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

        // Diagnostic bypass: let only TEST CAR pass the ID allowlist so the next
        // availability check and UI manufacturer-list construction can be observed.
        LOGF("[addon][vehicle-filter] hit=%u filter=%p requested=%u original=%d forced=1 array=%08X count=%u firstId=%u lastId=%u object08=%08X object2C=%08X donorIndex=%u donorMeta=%08X caller=%08X",
             hit, self, vehicleId, static_cast<int>(result), array, count,
             firstId, lastId, object08, object2C, donorIndex, donorMeta,
             static_cast<uint32_t>(caller));
        return TRUE;
    }
    if (fromSecondaryCatalog) {
        const uint32_t hit =
            g_secondaryCatalogFilterQueryHits.fetch_add(
                1, std::memory_order_relaxed) + 1;
        if (hit <= 256)
            LOGF("[addon][secondary-filter-query] hit=%u filter=%p requested=%u original=%d returned=%d caller=%08X",
                 hit, self, vehicleId, static_cast<int>(result),
                 static_cast<int>(result), static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedVehicleMetadataPropertyQuery(
    void* self, void* edx, uint32_t vehicleId, uint32_t propertyIndex)
{
    if (!g_vehicleMetadataPropertyQuery)
        return 0;

    if (vehicleId != kAddonTestVehicleId)
        return g_vehicleMetadataPropertyQuery(self, vehicleId, propertyIndex);

    // sub_2F21B0 queries property 0 before it even asks VehicleFilter whether
    // the ID is allowed. The ADDON has no stock row in 0xFCF3DC, so this lookup
    // would return zero and prevent the ADDON from entering the category lists.
    // The ADDON currently uses the donor's vehicle metadata; alias every property
    // query to that donor while preserving the original resource-manager context.
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result =
        g_vehicleMetadataPropertyQuery(self, kDonorVehicleId, propertyIndex);
    const uint32_t hit =
        g_vehicleMetadataPropertyQueryHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][vehicle-metadata-property] hit=%u context=%p requested=%u donor=%u property=%u result=%d caller=%08X",
             hit, self, vehicleId, kDonorVehicleId, propertyIndex, result,
             static_cast<uint32_t>(caller));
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

uint8_t __fastcall HookedVehicleAvailabilityPredicate(
    void* self, void* edx, uint32_t vehicleId)
{
    if (vehicleId == kAddonTestVehicleId &&
        g_addonTestRowReady.load(std::memory_order_acquire)) {
        const uint32_t hit =
            g_addonAvailabilityPredicateHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 128) {
            LOGF("[addon][vehicle-availability] action=allow-addon hit=%u vehicle=%u caller=%08X",
                 hit, vehicleId,
                 static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress())));
        }

        // ADDON vehicles are not in the stock ownership/unlock catalogue.
        // The ready flag is set only after the ADDON VehicleList entry,
        // manufacturer record and resource pair have been validated/installed.
        return 1;
    }

    return g_vehicleAvailabilityPredicate
        ? g_vehicleAvailabilityPredicate(self, vehicleId)
        : 0;
}

// IDs of interest for the Solo candidate path: the custom vehicle and its maker.
bool IsAddonSoloLookupId(uint32_t lookupId)
{
    return lookupId == kAddonTestVehicleId ||
           lookupId == kAddonTestManufacturerId ||
           lookupId == 435169; // donor Nissan R35 GT-R Egoist
}

// Passive trace of sub_301710. Its +0x214/+0x21C fields hold the sorted vehicle marker list.
char* __fastcall HookedSoloManufacturerVehicleMarkerBuild(void* self, void* edx)
{
    if (!g_soloManufacturerVehicleMarkerBuild)
        return nullptr;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return const_cast<char*>(g_soloManufacturerVehicleMarkerBuild(self));

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const char* result = g_soloManufacturerVehicleMarkerBuild(self);
    const uint32_t hit =
        g_soloManufacturerVehicleMarkerBuildHits.fetch_add(
            1, std::memory_order_relaxed) + 1;

    if (hit <= 64) {
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        uint32_t contextOffset = 0;
        uint32_t markerArray = 0;
        uint16_t markerCount = 0;
        uint8_t flag229 = 0, flag22A = 0, flag22B = 0, flag22C = 0;
        const bool contextReadable = ReadU32(object + 0xA4, contextOffset);
        const bool headerReadable =
            ReadU16(object + 0x214, markerCount) &&
            ReadU32(object + 0x21C, markerArray);
        const bool flagsReadable =
            ReadU8(object + 0x229, flag229) &&
            ReadU8(object + 0x22A, flag22A) &&
            ReadU8(object + 0x22B, flag22B) &&
            ReadU8(object + 0x22C, flag22C);

        bool markerArrayReadable = headerReadable && markerCount == 0;
        bool testVehicleFound = false;
        bool donorVehicleFound = false;
        uint32_t testVehicleIndex = UINT32_MAX;
        uint32_t donorVehicleIndex = UINT32_MAX;
        uint8_t testVehicleFlag = 0;
        uint8_t donorVehicleFlag = 0;
        if (headerReadable && markerCount > 0 && markerCount <= 4096 &&
            markerArray != 0 &&
            ReadableRange(static_cast<uintptr_t>(markerArray),
                          static_cast<size_t>(markerCount) * 8)) {
            markerArrayReadable = true;
            for (uint32_t i = 0; i < markerCount; ++i) {
                uint32_t candidateId = 0;
                uint8_t candidateFlag = 0;
                const uintptr_t entry =
                    static_cast<uintptr_t>(markerArray) +
                    static_cast<uintptr_t>(i) * 8;
                if (!ReadU32(entry, candidateId) ||
                    !ReadU8(entry + 4, candidateFlag))
                    break;
                if (candidateId == kAddonTestVehicleId) {
                    testVehicleFound = true;
                    testVehicleIndex = i;
                    testVehicleFlag = candidateFlag;
                } else if (candidateId == 435169) {
                    donorVehicleFound = true;
                    donorVehicleIndex = i;
                    donorVehicleFlag = candidateFlag;
                }
                if (testVehicleFound && donorVehicleFound)
                    break;
            }
        }

        LOGF("[addon][solo-marker-list] hit=%u caller=%08X self=%p contextOffset=%08X contextReadable=%u count=%u array=%08X headerReadable=%u arrayReadable=%u testVehicle={found:%u,index:%u,flag:%u} donorVehicle={found:%u,index:%u,flag:%u} flags={229:%u,22A:%u,22B:%u,22C:%u} flagsReadable=%u result=%p",
             hit, static_cast<uint32_t>(caller), self, contextOffset,
             contextReadable ? 1u : 0u, static_cast<unsigned>(markerCount),
             markerArray, headerReadable ? 1u : 0u,
             markerArrayReadable ? 1u : 0u, testVehicleFound ? 1u : 0u,
             testVehicleIndex, static_cast<unsigned>(testVehicleFlag),
             donorVehicleFound ? 1u : 0u, donorVehicleIndex,
             static_cast<unsigned>(donorVehicleFlag),
             static_cast<unsigned>(flag229), static_cast<unsigned>(flag22A),
             static_cast<unsigned>(flag22B), static_cast<unsigned>(flag22C),
             flagsReadable ? 1u : 0u, result);
    }
    return const_cast<char*>(result);
}

// Read-only trace for the config/resource-key lookup used by sub_301710.
// The game calls this as __thiscall: ECX is the owning object, with two stack args.
// The __fastcall adapter captures ECX in self and supplies the unused EDX slot.
uint32_t __fastcall HookedSoloManufacturerConfigLookup(void* self,
                                                        void* edx,
                                                        uint32_t vehicleId,
                                                        uint32_t configIndex)
{
    (void)edx;
    if (!g_soloManufacturerConfigLookup)
        return 0;

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t originalResult =
        g_soloManufacturerConfigLookup(self, vehicleId, configIndex);
    uint32_t result = originalResult;
    uint32_t donorFallback = 0;
    if (vehicleId == kAddonTestVehicleId && configIndex == 0 &&
        originalResult == 0 &&
        g_enableAddonNOnlineFallback.load(std::memory_order_relaxed)) {
        // The original lookup may clobber ECX; pass the saved object explicitly again.
        donorFallback =
            g_soloManufacturerConfigLookup(self, kDonorVehicleId, 0);
        if (donorFallback)
            result = donorFallback;
    }

    if (IsAddonSoloLookupId(vehicleId)) {
        const uint32_t hit =
            g_soloManufacturerConfigLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
        LOGF("[addon][solo-menu-config-query] hit=%u lookupId=%08X configIndex=%u original=%08X donorFallback=%08X result=%08X caller=%08X",
             hit, vehicleId, configIndex, originalResult, donorFallback, result,
             static_cast<uint32_t>(caller));
    }
    return result;
}

// sub_2FE620 checks whether the active resource set contains records for the supplied ID.
// The bounded read-only snapshot mirrors its three field comparisons.
uint8_t __fastcall HookedSoloManufacturerMembership(void* self, void* edx,
                                                      uint32_t lookupId)
{
    if (!g_soloManufacturerMembership)
        return 0;

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t previousLookupId = g_soloMenuCurrentLookupId;
    g_soloMenuCurrentLookupId = lookupId;
    const uint8_t result = g_soloManufacturerMembership(self, lookupId);
    g_soloMenuCurrentLookupId = previousLookupId;
    // Keep the thread-local lookup scope around the native membership call;
    // the following full resource-table walk is diagnostic-only.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return result;

    if (IsAddonSoloLookupId(lookupId)) {
        uint32_t context = 0, manager = 0;
        uint32_t owner = 0, table = 0, tableOffset = 0, itemArray = 0;
        uint16_t itemCount = 0;
        uint32_t matchCount = 0, firstIndex = UINT32_MAX;
        uint32_t firstEntry = 0, first20 = 0, first24 = 0, first28 = 0;

        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        bool tableReadable =
            ReadU32(object + 0xA4, context) && context != 0 &&
            ReadU32(static_cast<uintptr_t>(context) + 0x14E40, manager) && manager != 0 &&
            ReadU32(static_cast<uintptr_t>(manager) + 0x41B0, owner) && owner != 0 &&
            ReadU32(static_cast<uintptr_t>(manager) + 0x41B4, table) && table != 0 &&
            ReadU32(static_cast<uintptr_t>(owner) + 0x28, tableOffset) &&
            ReadU32(static_cast<uintptr_t>(table) + tableOffset + 0x10, itemArray) &&
            ReadU16(static_cast<uintptr_t>(table) + tableOffset + 0x14, itemCount);

        if (tableReadable && itemArray != 0 && itemCount <= 2048) {
            for (uint32_t i = 0; i < itemCount; ++i) {
                uint32_t item = 0, id20 = 0, id24 = 0, id28 = 0;
                if (!ReadU32(static_cast<uintptr_t>(itemArray) + i * 4, item) || item == 0)
                    continue;
                if (!ReadU32(static_cast<uintptr_t>(item) + 0x20, id20) ||
                    !ReadU32(static_cast<uintptr_t>(item) + 0x24, id24) ||
                    !ReadU32(static_cast<uintptr_t>(item) + 0x28, id28))
                    continue;
                if (id20 == lookupId || id24 == lookupId || id28 == lookupId) {
                    ++matchCount;
                    if (firstIndex == UINT32_MAX) {
                        firstIndex = i;
                        firstEntry = item;
                        first20 = id20;
                        first24 = id24;
                        first28 = id28;
                    }
                }
            }
        }

        const uint32_t hit =
            g_soloManufacturerMembershipHits.fetch_add(1, std::memory_order_relaxed) + 1;
        LOGF("[addon][solo-menu-membership] hit=%u lookupId=%08X result=%u caller=%08X context=%08X manager=%08X owner=%08X table=%08X offset=%08X items=%08X count=%u matches=%u firstIndex=%u firstEntry=%08X fields={%08X,%08X,%08X} readable=%u",
             hit, lookupId, static_cast<unsigned>(result), static_cast<uint32_t>(caller),
             context, manager, owner, table, tableOffset, itemArray,
             static_cast<unsigned>(itemCount), matchCount, firstIndex, firstEntry,
             first20, first24, first28, tableReadable ? 1u : 0u);
    }
    return result;
}

// Called by sub_2FE620 after a resource-record field matches the custom vehicle or maker ID.
// The return value is preserved unchanged; this hook only records the candidate record.
uint8_t __fastcall HookedSoloManufacturerResourceItemEligibility(
    void* self, void* edx, void* item)
{
    if (!g_soloManufacturerResourceItemEligibility)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_soloManufacturerResourceItemEligibility(self, item);

    const uintptr_t caller =
        reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint8_t result =
        g_soloManufacturerResourceItemEligibility(self, item);

    const uintptr_t moduleBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller == moduleBase + 0x002FF681 &&
        IsAddonSoloLookupId(g_soloMenuCurrentLookupId)) {
        const uintptr_t entry = reinterpret_cast<uintptr_t>(item);
        uint32_t key18 = 0, key1C = 0, id20 = 0, id24 = 0, id28 = 0;
        ReadU32(entry + 0x18, key18);
        ReadU32(entry + 0x1C, key1C);
        ReadU32(entry + 0x20, id20);
        ReadU32(entry + 0x24, id24);
        ReadU32(entry + 0x28, id28);
        const uint32_t hit =
            g_soloManufacturerResourceItemEligibilityHits.fetch_add(
                1, std::memory_order_relaxed) + 1;
        LOGF("[addon][solo-menu-resource-item] hit=%u lookupId=%08X self=%p item=%p result=%u keys={%08X,%08X} ids={%08X,%08X,%08X} caller=%08X",
             hit, g_soloMenuCurrentLookupId, self, item, static_cast<unsigned>(result),
             key18, key1C, id20, id24, id28, static_cast<uint32_t>(caller));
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
    // Output-list snapshots are diagnostic only; the native builder is the functional path.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerGroupBuild(self);

    const uint32_t hit =
        g_manufacturerGroupBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint8_t dirtyFlag = 0;
    uint32_t contextOffset = 0;
    if (ReadableRange(reinterpret_cast<uintptr_t>(self) + 0x20, sizeof(dirtyFlag))) {
        std::memcpy(&dirtyFlag,
                    reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(self) + 0x20),
                    sizeof(dirtyFlag));
    }
    ReadU32(reinterpret_cast<uintptr_t>(self) + 0x28, contextOffset);
    const ManufacturerOutputListSnapshot before =
        CaptureManufacturerOutputList(self);

    if (hit <= 64) {
        LOGF("[addon][manufacturer-build] phase=enter hit=%u self=%p dirty20=%u contextOffset=%08X outputReadable=%u outputCount=%u outputAddonVehicleIndex=%u outputAddonManufacturerIndex=%u outputDonorIndex=%u caller=%08X",
             hit, self, static_cast<unsigned>(dirtyFlag), contextOffset,
             before.readable ? 1u : 0u, static_cast<unsigned>(before.count),
             before.addonVehicleIndex, before.addonManufacturerIndex,
             before.donorIndex, static_cast<uint32_t>(caller));
    }

    const int result = g_manufacturerGroupBuild(self);
    const ManufacturerOutputListSnapshot after =
        CaptureManufacturerOutputList(self);
    if (hit <= 64) {
        LOGF("[addon][manufacturer-build] phase=exit hit=%u self=%p result=%d outputReadable=%u outputCount=%u outputAddonVehicleIndex=%u outputAddonVehicleFlag=%u outputAddonManufacturerIndex=%u outputAddonManufacturerFlag=%u outputDonorIndex=%u outputDonorFlag=%u caller=%08X",
             hit, self, result, after.readable ? 1u : 0u,
             static_cast<unsigned>(after.count), after.addonVehicleIndex,
             static_cast<unsigned>(after.addonVehicleFlag),
             after.addonManufacturerIndex,
             static_cast<unsigned>(after.addonManufacturerFlag),
             after.donorIndex, static_cast<unsigned>(after.donorFlag),
             static_cast<uint32_t>(caller));
    }
    return result;
}

struct ManufacturerCatalogGateOverride {
    uintptr_t stateAddress = 0;
    uint8_t originalFlag = 0;
    bool active = false;
};

bool BeginManufacturerCatalogGateOverride(
    void* self, const char* kind, uint32_t hit,
    ManufacturerCatalogGateOverride& overrideState)
{
    overrideState = {};
    if (!g_addonTestRowReady.load(std::memory_order_acquire))
        return false;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint8_t dirtyFlag = 0;
    uint32_t managerBase = 0;
    if (!ReadU8(object + 0x20, dirtyFlag) || !dirtyFlag ||
        !ReadU32(object + 0x28, managerBase) || !managerBase ||
        managerBase > std::numeric_limits<uintptr_t>::max() - 0x2F3FC)
        return false;

    uint32_t managerContext = 0;
    if (!ReadU32(static_cast<uintptr_t>(managerBase) + 0x2F3FC,
                 managerContext) || !managerContext)
        return false;

    uint32_t stateObject = 0;
    if (!ReadU32(static_cast<uintptr_t>(managerContext) + 0x04,
                 stateObject) || !stateObject)
        return false;

    const uintptr_t state = static_cast<uintptr_t>(stateObject);
    uint32_t stateKey = 0;
    uint8_t stateFlag = 0;
    if (!ReadU32(state + 0xE4, stateKey) ||
        !ReadU8(state + 0xE8, stateFlag))
        return false;

    // This is a menu-refresh-only exception for the captured Solo context.
    // Never redirect its resource key or leave the capability bit changed.
    const uintptr_t capturedState =
        g_manufacturerProbeTargetState.load(std::memory_order_relaxed);
    // The native refresh can clear state+0xE4 after the target context
    // has been captured. The captured object identity is the stable Solo
    // discriminator; requiring the transient key here prevents the gate from
    // opening on the actual dirty refresh.
    if (stateFlag != 0 || !capturedState || capturedState != state)
        return false;

    DWORD oldProtection = 0;
    const uintptr_t flagAddress = state + 0xE8;
    if (!ProtectWritable(flagAddress, sizeof(uint8_t), oldProtection)) {
        LOGF("[addon][manufacturer-solo-catalog-gate] phase=write-failed kind=%s hit=%u state=%08X key=%08X error=%lu",
             kind, hit, stateObject, stateKey, GetLastError());
        return false;
    }

    const uint8_t enabledFlag = 1;
    std::memcpy(reinterpret_cast<void*>(flagAddress), &enabledFlag,
                sizeof(enabledFlag));
    RestoreProtection(flagAddress, sizeof(uint8_t), oldProtection);

    overrideState.stateAddress = flagAddress;
    overrideState.originalFlag = stateFlag;
    overrideState.active = true;
    if (g_enableDiagnostics.load(std::memory_order_relaxed)) {
        LOGF("[addon][manufacturer-solo-catalog-gate] phase=before kind=%s hit=%u group=%p state=%08X key=%08X dirty=%u e8=%u->1 captured=%08X",
             kind, hit, self, stateObject, stateKey,
             static_cast<unsigned>(dirtyFlag),
             static_cast<unsigned>(stateFlag),
             static_cast<uint32_t>(capturedState));
    }
    return true;
}

void EndManufacturerCatalogGateOverride(
    const char* kind, uint32_t hit,
    ManufacturerCatalogGateOverride& overrideState)
{
    if (!overrideState.active)
        return;

    uint8_t currentFlag = 0;
    bool restored = false;
    if (ReadU8(overrideState.stateAddress, currentFlag)) {
        const uintptr_t capturedState =
            g_manufacturerProbeTargetState.load(std::memory_order_relaxed);
        const uintptr_t overrideStateObject =
            overrideState.stateAddress >= 0xE8
                ? overrideState.stateAddress - 0xE8 : 0;
        if (kKeepManufacturerSoloCatalogGateOpenForProbe &&
            currentFlag == 1 && overrideState.originalFlag == 0 &&
            capturedState != 0 && overrideStateObject == capturedState) {
            // Keep the bit asserted only on the exact Solo state captured from
            // the original 0x5F62F context. A process restart clears this probe.
            if (g_enableDiagnostics.load(std::memory_order_relaxed)) {
                LOGF("[addon][manufacturer-solo-catalog-gate] phase=after kind=%s hit=%u e8Current=%u e8Final=1 finalReadable=1 restored=0 retained=1 state=%08X",
                     kind, hit, static_cast<unsigned>(currentFlag),
                     static_cast<uint32_t>(capturedState));
            }
            overrideState.active = false;
            return;
        }
        if (currentFlag == overrideState.originalFlag) {
            restored = true;
        } else if (currentFlag == 1) {
            DWORD oldProtection = 0;
            if (ProtectWritable(overrideState.stateAddress,
                                sizeof(uint8_t), oldProtection)) {
                std::memcpy(reinterpret_cast<void*>(overrideState.stateAddress),
                            &overrideState.originalFlag,
                            sizeof(overrideState.originalFlag));
                RestoreProtection(overrideState.stateAddress,
                                  sizeof(uint8_t), oldProtection);
                restored = true;
            }
        }
    }

    if (g_enableDiagnostics.load(std::memory_order_relaxed)) {
        uint8_t finalFlag = 0;
        const bool finalReadable =
            ReadU8(overrideState.stateAddress, finalFlag);
        LOGF("[addon][manufacturer-solo-catalog-gate] phase=after kind=%s hit=%u e8Current=%u e8Final=%u finalReadable=%u restored=%u",
             kind, hit, static_cast<unsigned>(currentFlag),
             static_cast<unsigned>(finalFlag), finalReadable ? 1u : 0u,
             restored ? 1u : 0u);
    }
    overrideState.active = false;
}

void __fastcall HookedManufacturerGroupUpdateA(void* self, void* edx)
{
    if (!g_manufacturerGroupUpdateA)
        return;

    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        ManufacturerCatalogGateOverride gateOverride{};
        BeginManufacturerCatalogGateOverride(self, "update-A", 0, gateOverride);
        g_manufacturerGroupUpdateA(self);
        EndManufacturerCatalogGateOverride("update-A", 0, gateOverride);
        return;
    }

    const uint32_t hit =
        g_manufacturerGroupUpdateAHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint8_t dirtyBefore = 0;
    ReadU8(reinterpret_cast<uintptr_t>(self) + 0x20, dirtyBefore);
    const bool logBefore = hit <= 32 || dirtyBefore != 0;
    LogManufacturerGroupRefresh("update-A", "before", hit, self, caller, logBefore);

    ManufacturerCatalogGateOverride gateOverride{};
    BeginManufacturerCatalogGateOverride(self, "update-A", hit, gateOverride);
    g_manufacturerGroupUpdateA(self);
    EndManufacturerCatalogGateOverride("update-A", hit, gateOverride);

    uint8_t dirtyAfter = 0;
    ReadU8(reinterpret_cast<uintptr_t>(self) + 0x20, dirtyAfter);
    LogManufacturerGroupRefresh("update-A", "after", hit, self, caller,
                                hit <= 32 || dirtyBefore != 0 || dirtyAfter != 0);
}

void __fastcall HookedManufacturerGroupUpdateB(void* self, void* edx)
{
    if (!g_manufacturerGroupUpdateB)
        return;

    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        ManufacturerCatalogGateOverride gateOverride{};
        BeginManufacturerCatalogGateOverride(self, "update-B", 0, gateOverride);
        g_manufacturerGroupUpdateB(self);
        EndManufacturerCatalogGateOverride("update-B", 0, gateOverride);
        return;
    }

    const uint32_t hit =
        g_manufacturerGroupUpdateBHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint8_t dirtyBefore = 0;
    ReadU8(reinterpret_cast<uintptr_t>(self) + 0x20, dirtyBefore);
    const bool logBefore = hit <= 32 || dirtyBefore != 0;
    LogManufacturerGroupRefresh("update-B", "before", hit, self, caller, logBefore);

    ManufacturerCatalogGateOverride gateOverride{};
    BeginManufacturerCatalogGateOverride(self, "update-B", hit, gateOverride);
    g_manufacturerGroupUpdateB(self);
    EndManufacturerCatalogGateOverride("update-B", hit, gateOverride);

    uint8_t dirtyAfter = 0;
    ReadU8(reinterpret_cast<uintptr_t>(self) + 0x20, dirtyAfter);
    LogManufacturerGroupRefresh("update-B", "after", hit, self, caller,
                                hit <= 32 || dirtyBefore != 0 || dirtyAfter != 0);
}

bool __fastcall HookedManufacturerGroupGateContains(void* self, void* edx,
                                                      uint32_t key)
{
    if (!g_manufacturerGroupGateContains)
        return false;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerGroupGateContains(self, key);

    // sub_2FA7E0 treats self as a sorted array container:
    // count = *(WORD *)(self+4), capacity = *(WORD *)(self+6),
    // entries = *(DWORD *)(self+0x0C), stride = 8, key at entry+0.
    const uintptr_t container = reinterpret_cast<uintptr_t>(self);
    uint16_t entryCount = 0, capacity = 0;
    uint32_t entries32 = 0;
    ReadU16(container + 0x04, entryCount);
    ReadU16(container + 0x06, capacity);
    ReadU32(container + 0x0C, entries32);

    bool result = g_manufacturerGroupGateContains(self, key);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const bool isNativeRefreshCaller =
        caller == imageBase + kManufacturerGroupUpdateAGateReturnRva ||
        caller == imageBase + kManufacturerGroupUpdateBGateReturnRva;

    if (isNativeRefreshCaller) {
        const uint32_t hit =
            g_manufacturerGroupGateHits.fetch_add(1, std::memory_order_relaxed) + 1;
        uint32_t globalKey = 0;
        ReadU32(0x010C58C4, globalKey);

        // A native reset leaves this set empty. Permit exactly one initial
        // rebuild for the captured Solo state, but only while the normal
        // dirty refresh is running with its temporary E8 enable in effect.
        // The native sub_2F34E0 + sub_305C90 path then rebuilds the real set
        // and manufacturer catalogue from the VehicleList/VehicleFilter.
        if (!result && key != 0 && key == globalKey &&
            g_addonTestRowReady.load(std::memory_order_acquire)) {
            const uintptr_t groupObject = container >= 4 ? container - 4 : 0;
            uint8_t dirtyFlag = 0;
            uint32_t managerBase = 0;
            uint32_t managerContext = 0;
            uint32_t stateObject = 0;
            uint8_t stateE8 = 0;
            const uintptr_t capturedState =
                g_manufacturerProbeTargetState.load(std::memory_order_relaxed);
            const bool capturedSoloContext =
                groupObject &&
                ReadU8(groupObject + 0x20, dirtyFlag) && dirtyFlag != 0 &&
                ReadU32(groupObject + 0x28, managerBase) && managerBase &&
                managerBase <= std::numeric_limits<uintptr_t>::max() - 0x2F3FC &&
                ReadU32(static_cast<uintptr_t>(managerBase) + 0x2F3FC,
                        managerContext) && managerContext &&
                ReadU32(static_cast<uintptr_t>(managerContext) + 0x04,
                        stateObject) && stateObject &&
                static_cast<uintptr_t>(stateObject) == capturedState &&
                ReadU8(static_cast<uintptr_t>(stateObject) + 0xE8, stateE8) &&
                stateE8 == 1;

            if (capturedSoloContext) {
                bool notYetUsed = false;
                if (g_manufacturerSoloGateOverrideUsed.compare_exchange_strong(
                        notYetUsed, true, std::memory_order_relaxed)) {
                    result = true;
                    LOGF("[addon][manufacturer-gate-override] hit=%u group=%08X state=%08X key=%08X dirty20=%u e8=%u original=0 forced=1 caller=%08X",
                         hit, static_cast<uint32_t>(groupObject), stateObject, key,
                         static_cast<unsigned>(dirtyFlag),
                         static_cast<unsigned>(stateE8),
                         static_cast<uint32_t>(caller));
                }
            }
        }

        if (hit <= 32 || result) {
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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerGroupDirtyConditional(self, state);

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        g_manufacturerGroupDirtySet(self);
        return;
    }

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        g_manufacturerGroupStateEnable(self);
        return;
    }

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

int __fastcall HookedManufacturerStateInitializeLightweight(void* self, void* edx,
                                                               uint32_t key)
{
    if (!g_manufacturerStateInitialize)
        return 0;
    // The light wrapper's resource-map inventory is RE-only.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerStateInitialize(self, key);

    const uint32_t hit =
        g_manufacturerStateInitializeHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint8_t e8Before = 0, e9Before = 0;
    uint32_t dcBefore = 0, e4Before = 0, f4Before = 0, f8Before = 0;
    ReadU8(object + 0xE8, e8Before);
    ReadU8(object + 0xE9, e9Before);
    ReadU32(object + 0xDC, dcBefore);
    ReadU32(object + 0xE4, e4Before);
    ReadU32(object + 0xF4, f4Before);
    ReadU32(object + 0xF8, f8Before);

    uint32_t initKey = key;
    const uintptr_t probeTargetState =
        g_manufacturerProbeTargetState.load(std::memory_order_relaxed);
    if (kEnableManufacturerProbeRedirect &&
        key == kManufacturerProbeOriginalKey && probeTargetState &&
        object == probeTargetState) {
        initKey = kManufacturerProbeCandidateKey;
        LOGF("[addon][manufacturer-probe] action=redirect-light self=%p originalKey=%08X candidateKey=%08X caller=%08X",
             self, key, initKey, static_cast<uint32_t>(caller));
    }

    // One bounded, read-only resource-map scan: identify which resource entries
    // carry the 0x45D55 marker and whether the resource actually being initialized has one.
    if (kEnableManufacturerResourceCandidateScan && hit == 1)
        LogManufacturerResourceComponentCandidates(object, initKey, hit);

    const int result = g_manufacturerStateInitialize(self, initKey);

    uint8_t e8After = 0, e9After = 0;
    uint32_t dcAfter = 0, e4After = 0, f4After = 0, f8After = 0;
    ReadU8(object + 0xE8, e8After);
    ReadU8(object + 0xE9, e9After);
    ReadU32(object + 0xDC, dcAfter);
    ReadU32(object + 0xE4, e4After);
    ReadU32(object + 0xF4, f4After);
    ReadU32(object + 0xF8, f8After);

    if (hit <= 64) {
        LOGF("[addon][manufacturer-state-init-light] hit=%u self=%p key=%08X initKey=%08X result=%08X dc=%08X->%08X e4=%08X->%08X e8=%u->%u e9=%u->%u f4=%08X->%08X f8=%08X->%08X caller=%08X",
             hit, self, key, initKey, static_cast<uint32_t>(result),
             dcBefore, dcAfter, e4Before, e4After,
             static_cast<unsigned>(e8Before), static_cast<unsigned>(e8After),
             static_cast<unsigned>(e9Before), static_cast<unsigned>(e9After),
             f4Before, f4After, f8Before, f8After,
             static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedManufacturerStateInitialize(void* self, void* edx, uint32_t key)
{
    if (!g_manufacturerStateInitialize)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerStateInitialize(self, key);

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_resourceComponentFind(self, componentType);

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

    if (!g_enableDiagnostics.load(std::memory_order_relaxed)) {
        if (key == kManufacturerProbeOriginalKey) {
            const uintptr_t object = reinterpret_cast<uintptr_t>(self);
            uint8_t initializeFlag = 1;
            uint32_t stateObject = 0;
            if (ReadU8(object + 0x2E7F, initializeFlag) &&
                initializeFlag == 0 &&
                ReadU32(object + 0x04, stateObject) &&
                stateObject != 0) {
                uintptr_t noProbeTarget = 0;
                g_manufacturerProbeTargetState.compare_exchange_strong(
                    noProbeTarget, static_cast<uintptr_t>(stateObject),
                    std::memory_order_relaxed);
            }
        }
        return g_manufacturerContextUpdate(self, key);
    }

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

    // The first native dirty notification can be consumed by Update-B before
    // this context finishes initializing. Re-arm it once after the exact
    // captured Solo state has been initialized under its original resource key.
    // The subsequent Update-B hook temporarily opens E8 only for this state.
    const bool isCapturedSoloState =
        key == kManufacturerProbeOriginalKey &&
        stateObject &&
        static_cast<uintptr_t>(stateObject) ==
            g_manufacturerProbeTargetState.load(std::memory_order_relaxed) &&
        stateKeyAfter == kManufacturerProbeOriginalKey &&
        stateE8After == 0 && result != 0;

    if (!kEnableManufacturerProbeDirtyRearm && isCapturedSoloState) {
        LOGF("[addon][manufacturer-probe] action=dirty-rearm-disabled context=%p state=%08X stateKey=%08X stateE8=%u",
             self, stateObject, stateKeyAfter, static_cast<unsigned>(stateE8After));
    }

    if (kEnableManufacturerProbeDirtyRearm && isCapturedSoloState &&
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

int __fastcall HookedManufacturerContextSelect(void* self, void* edx)
{
    if (!g_manufacturerContextSelect)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerContextSelect(self);

    const uint32_t hit =
        g_manufacturerContextSelectHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t parent = 0, owner = 0, slotOffset = 0, storedKeyBefore = 0;
    const bool slotChainValid =
        ReadU32(object + 0x18, parent) &&
        ReadU32(static_cast<uintptr_t>(parent) + 0x28, owner) &&
        ReadU32(static_cast<uintptr_t>(owner) + 0x04, slotOffset);
    ReadU32(object + 0x48, storedKeyBefore);

    // The native code uses the value at owner+4 as a base pointer:
    // mov ecx, [edx+0x2F6F8] and mov ecx, [ecx+0x2F3FC].
    // Do not add the executable module base to these runtime-relative reads.
    const uintptr_t sourceBase = static_cast<uintptr_t>(slotOffset);
    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
    uintptr_t keySourceAddress = 0, contextSourceAddress = 0;
    uint32_t keySourceValue = 0, contextSourceValue = 0;
    bool keySourceRead = false, contextSourceRead = false;
    if (slotChainValid && sourceBase &&
        sourceBase <= maxAddress - 0x002F6F8 &&
        sourceBase <= maxAddress - 0x002F3FC) {
        keySourceAddress = sourceBase + 0x002F6F8;
        contextSourceAddress = sourceBase + 0x002F3FC;
        keySourceRead = ReadU32(keySourceAddress, keySourceValue);
        contextSourceRead = ReadU32(contextSourceAddress, contextSourceValue);
    }

    const int result = g_manufacturerContextSelect(self);

    uint32_t selectedKey = 0;
    ReadU32(object + 0x48, selectedKey);
    if (hit <= 64) {
        LOGF("[addon][manufacturer-context-source] hit=%u self=%p parent=%08X owner=%08X sourceBase=%08X chainValid=%u keySource=%08X keyRead=%u keyValue=%08X contextSource=%08X contextRead=%u contextValue=%08X storedKeyBefore=%08X selectedKey=%08X result=%08X caller=%08X",
             hit, self, parent, owner, static_cast<uint32_t>(sourceBase),
             slotChainValid ? 1u : 0u,
             static_cast<uint32_t>(keySourceAddress), keySourceRead ? 1u : 0u,
             keySourceValue, static_cast<uint32_t>(contextSourceAddress),
             contextSourceRead ? 1u : 0u, contextSourceValue,
             storedKeyBefore, selectedKey, static_cast<uint32_t>(result),
             static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedManufacturerResourceRefresh(void* self, void* edx)
{
    if (!g_manufacturerResourceRefresh)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerResourceRefresh(self);

    const uint32_t hit =
        g_manufacturerResourceRefreshHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t state32 = 0, stateKey = 0, stateHeader = 0, stateOffset = 0;
    uint8_t stateE8 = 0, contextFlag = 0, contextFlag2 = 0, contextFlag3 = 0;
    ReadU32(object + 0x04, state32);
    const uintptr_t state = static_cast<uintptr_t>(state32);
    if (state) {
        ReadU8(state + 0xE8, stateE8);
        ReadU32(state + 0xE4, stateKey);
        ReadU32(state + 0xF4, stateHeader);
        ReadU32(state + 0xF8, stateOffset);
    }
    ReadU8(object + 0x2E7A, contextFlag);
    ReadU8(object + 0x2E90, contextFlag2);
    ReadU8(object + 0x2E91, contextFlag3);

    const int result = g_manufacturerResourceRefresh(self);

    uint32_t afterKey = 0, afterHeader = 0, afterOffset = 0;
    uint8_t afterE8 = 0;
    if (state) {
        ReadU8(state + 0xE8, afterE8);
        ReadU32(state + 0xE4, afterKey);
        ReadU32(state + 0xF4, afterHeader);
        ReadU32(state + 0xF8, afterOffset);
    }
    if (hit <= 128) {
        LOGF("[addon][manufacturer-resource-refresh] hit=%u self=%p state=%08X key=%08X->%08X e8=%u->%u header=%08X->%08X offset=%08X->%08X flags=%u,%u,%u result=%d caller=%08X",
             hit, self, state32, stateKey, afterKey,
             static_cast<unsigned>(stateE8), static_cast<unsigned>(afterE8),
             stateHeader, afterHeader, stateOffset, afterOffset,
             static_cast<unsigned>(contextFlag),
             static_cast<unsigned>(contextFlag2),
             static_cast<unsigned>(contextFlag3), result,
             static_cast<uint32_t>(caller));
    }
    return result;
}


struct VehicleDescriptorCatalogSnapshot {
    uint32_t loadState = 0;
    uint32_t requestStatus = 0;
    uint32_t descriptorObject = 0;
    uint32_t descriptorOffset = 0;
    uint32_t header = 0;
    uint32_t sourceArray = 0;
    uint16_t sourceCount = 0;
    bool headerReadable = false;
    bool sourceArrayReadable = false;
    uint32_t firstRecord = 0;
    uint32_t firstVehicleId = 0;
    uint32_t lastRecord = 0;
    uint32_t lastVehicleId = 0;
};

VehicleDescriptorCatalogSnapshot CaptureVehicleDescriptorCatalogSnapshot(void* self)
{
    VehicleDescriptorCatalogSnapshot snapshot{};
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();

    ReadU32(object + 0x41B8, snapshot.loadState);
    ReadU32(object + 0x418C, snapshot.requestStatus);
    if (!ReadU32(object + 0x41B0, snapshot.descriptorObject) ||
        !snapshot.descriptorObject ||
        !ReadU32(object + 0x41B4, snapshot.descriptorOffset))
        return snapshot;

    const uintptr_t descriptor =
        static_cast<uintptr_t>(snapshot.descriptorObject);
    uint32_t resourceBase32 = 0;
    if (descriptor > maxAddress - 0x2C ||
        !ReadU32(descriptor + 0x28, resourceBase32) || !resourceBase32)
        return snapshot;

    const uintptr_t resourceBase = static_cast<uintptr_t>(resourceBase32);
    if (resourceBase > maxAddress - 0x18 ||
        static_cast<uintptr_t>(snapshot.descriptorOffset) >
            maxAddress - resourceBase - 0x18)
        return snapshot;

    const uintptr_t header =
        resourceBase + static_cast<uintptr_t>(snapshot.descriptorOffset);
    snapshot.header = static_cast<uint32_t>(header);
    snapshot.headerReadable =
        ReadU16(header + 0x14, snapshot.sourceCount) &&
        ReadU32(header + 0x10, snapshot.sourceArray);
    if (!snapshot.headerReadable)
        return snapshot;

    if (snapshot.sourceCount == 0) {
        snapshot.sourceArrayReadable = true;
        return snapshot;
    }

    snapshot.sourceArrayReadable =
        snapshot.sourceArray &&
        IsValidReadArray(static_cast<uintptr_t>(snapshot.sourceArray),
                         snapshot.sourceCount, sizeof(uint32_t));
    if (!snapshot.sourceArrayReadable)
        return snapshot;

    const uintptr_t array = static_cast<uintptr_t>(snapshot.sourceArray);
    const uintptr_t lastSlot =
        array + static_cast<uintptr_t>(snapshot.sourceCount - 1) * sizeof(uint32_t);
    ReadU32(array, snapshot.firstRecord);
    ReadU32(lastSlot, snapshot.lastRecord);

    if (snapshot.firstRecord &&
        static_cast<uintptr_t>(snapshot.firstRecord) <= maxAddress - 0x28) {
        ReadU32(static_cast<uintptr_t>(snapshot.firstRecord) + 0x24,
                snapshot.firstVehicleId);
    }
    if (snapshot.lastRecord &&
        static_cast<uintptr_t>(snapshot.lastRecord) <= maxAddress - 0x28) {
        ReadU32(static_cast<uintptr_t>(snapshot.lastRecord) + 0x24,
                snapshot.lastVehicleId);
    }
    return snapshot;
}

bool VehicleDescriptorCatalogSnapshotChanged(
    const VehicleDescriptorCatalogSnapshot& before,
    const VehicleDescriptorCatalogSnapshot& after)
{
    return before.loadState != after.loadState ||
           before.requestStatus != after.requestStatus ||
           before.descriptorObject != after.descriptorObject ||
           before.descriptorOffset != after.descriptorOffset ||
           before.header != after.header ||
           before.sourceArray != after.sourceArray ||
           before.sourceCount != after.sourceCount ||
           before.sourceArrayReadable != after.sourceArrayReadable ||
           before.firstRecord != after.firstRecord ||
           before.firstVehicleId != after.firstVehicleId ||
           before.lastRecord != after.lastRecord ||
           before.lastVehicleId != after.lastVehicleId;
}

// Read-only trace of sub_6FC970. It records the async request's pair output
// before/after the native state-machine step, plus the descriptor's source
// count and edge IDs when its header becomes readable. No fields are changed.
char __fastcall HookedVehicleDescriptorCatalogLoad(void* self, void* edx)
{
    if (!g_vehicleDescriptorCatalogLoad)
        return 0;

    const uint32_t hit =
        g_vehicleDescriptorCatalogLoadHits.fetch_add(
            1, std::memory_order_relaxed) + 1;
    const VehicleDescriptorCatalogSnapshot before =
        CaptureVehicleDescriptorCatalogSnapshot(self);

    const char result = g_vehicleDescriptorCatalogLoad(self);

    const VehicleDescriptorCatalogSnapshot after =
        CaptureVehicleDescriptorCatalogSnapshot(self);
    if (hit <= 128 &&
        (hit <= 4 || VehicleDescriptorCatalogSnapshotChanged(before, after))) {
        LOGF("[addon][vehicle-descriptor-catalog] hit=%u requestKey=000E92CB requestType=17 self=%p loadState=%u->%u requestStatus=%u->%u descriptor=%08X->%08X offset=%08X->%08X header=%08X->%08X sourceCount=%u->%u sourceArray=%08X->%08X arrayReadable=%u->%u first={record:%08X,id:%u} last={record:%08X,id:%u} result=%u",
             hit, self,
             before.loadState, after.loadState,
             before.requestStatus, after.requestStatus,
             before.descriptorObject, after.descriptorObject,
             before.descriptorOffset, after.descriptorOffset,
             before.header, after.header,
             static_cast<unsigned>(before.sourceCount),
             static_cast<unsigned>(after.sourceCount),
             before.sourceArray, after.sourceArray,
             before.sourceArrayReadable ? 1u : 0u,
             after.sourceArrayReadable ? 1u : 0u,
             after.firstRecord, after.firstVehicleId,
             after.lastRecord, after.lastVehicleId,
             static_cast<unsigned>(static_cast<uint8_t>(result)));
    }
    return result;
}

// Append one addon VehicleList entry to the Solo EasyDrive catalogue after the
// native descriptor-driven pass, but before sub_814EB0 performs its text sorts.
// The Solo hook then attaches the synthetic no-spot SWAP CAR child to this row.
bool AppendEasyDriveAddonVehicle(void* self, uintptr_t vehicleList,
                                 uintptr_t imageBase, uintptr_t addonEntry,
                                 const uint32_t resourcePair[2],
                                 uint32_t hit, bool& appended)
{
    appended = false;
    if (!self || !vehicleList || !imageBase || !addonEntry || !resourcePair ||
        !resourcePair[0] ||
        !ReadableRange(addonEntry, kEntrySize))
        return false;

    static std::mutex injectMutex;
    std::lock_guard<std::mutex> lock(injectMutex);

    const auto fail = [hit](const char* reason) -> bool {
        if (hit <= 64)
            LOGF("[addon][easy-drive-inject] hit=%u result=SKIP reason=%s",
                 hit, reason);
        return false;
    };

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t vehicleId = 0;
    uint32_t modelNameString = 0;
    uint32_t manufacturerId = 0;
    if (!ReadU32(addonEntry + 0x00, vehicleId) ||
        !ReadU32(addonEntry + 0x10, modelNameString) ||
        !ReadU32(addonEntry + 0x14, manufacturerId) ||
        !vehicleId || !modelNameString || !manufacturerId)
        return fail("vehicle-record");

    if (!ReadableRange(vehicleList, 0x2104))
        return fail("manufacturer-list-owner");

    using ManufacturerFindByIdFn = void* (__thiscall*)(void*, uint32_t);
    using EasyDriveArrayResizeFn =
        void* (__thiscall*)(void*, void*, uint32_t);
    const uintptr_t findAddress = imageBase + kManufacturerFindByIdRva;
    const uintptr_t resizeAddress = imageBase + 0x00618F20; // sub_A18F20
    if (!ReadableRange(findAddress, 8) || !ReadableRange(resizeAddress, 0x14))
        return fail("game-helper-address");

    auto findManufacturer = reinterpret_cast<ManufacturerFindByIdFn>(findAddress);
    auto resizeArray = reinterpret_cast<EasyDriveArrayResizeFn>(resizeAddress);
    const uintptr_t manufacturerList = vehicleList + 0x2100;
    void* manufacturerRecord =
        findManufacturer(reinterpret_cast<void*>(manufacturerList), manufacturerId);
    uint32_t manufacturerNameString = 0;
    if (!manufacturerRecord ||
        !ReadU32(reinterpret_cast<uintptr_t>(manufacturerRecord) + 0x04,
                 manufacturerNameString) ||
        !manufacturerNameString)
        return fail("manufacturer-text-record");

    uint16_t manufacturerCount = 0;
    uint16_t manufacturerCapacity = 0;
    uint32_t manufacturerArray32 = 0;
    uint32_t allocatorContext32 = 0;
    if (!ReadU16(object + 0xC0, manufacturerCount) ||
        !ReadU16(object + 0xC2, manufacturerCapacity) ||
        !ReadU32(object + 0xC8, manufacturerArray32) ||
        !ReadU32(object + 0xCC, allocatorContext32) ||
        manufacturerCount > 1024 || manufacturerCapacity > 4096 ||
        manufacturerCount > manufacturerCapacity ||
        !allocatorContext32 ||
        !ReadableRange(static_cast<uintptr_t>(allocatorContext32), 4))
        return fail("catalog-header");

    uintptr_t manufacturerArray = static_cast<uintptr_t>(manufacturerArray32);
    if ((manufacturerCapacity && !manufacturerArray) ||
        (manufacturerArray && !ReadableRange(
            manufacturerArray,
            static_cast<size_t>(manufacturerCapacity) * 24)))
        return fail("manufacturer-array");

    int32_t manufacturerIndex = -1;
    for (uint32_t i = 0; i < manufacturerCount; ++i) {
        const uintptr_t row = manufacturerArray + static_cast<uintptr_t>(i) * 24;
        uint32_t candidateId = 0;
        if (!ReadU32(row + 0x10, candidateId))
            return fail("manufacturer-row");
        if (candidateId == manufacturerId) {
            manufacturerIndex = static_cast<int32_t>(i);
            break;
        }
    }

    const bool newManufacturer = manufacturerIndex < 0;
    if (newManufacturer && manufacturerCount == manufacturerCapacity) {
        const uint32_t needed = static_cast<uint32_t>(manufacturerCount) + 1;
        const uint32_t newCapacity = needed + (needed >> 1);
        const uint64_t bytes64 = static_cast<uint64_t>(newCapacity) * 24;
        if (!newCapacity || newCapacity > UINT16_MAX ||
            bytes64 > UINT32_MAX)
            return fail("manufacturer-capacity-overflow");

        void* resized = resizeArray(
            reinterpret_cast<void*>(static_cast<uintptr_t>(allocatorContext32)),
            reinterpret_cast<void*>(manufacturerArray),
            static_cast<uint32_t>(bytes64));
        if (!resized ||
            !ReadableRange(reinterpret_cast<uintptr_t>(resized),
                           static_cast<size_t>(bytes64)))
            return fail("manufacturer-reallocation");

        manufacturerArray = reinterpret_cast<uintptr_t>(resized);
        manufacturerArray32 = static_cast<uint32_t>(manufacturerArray);
        manufacturerCapacity = static_cast<uint16_t>(newCapacity);
        std::memcpy(reinterpret_cast<void*>(object + 0xC8),
                    &manufacturerArray32, sizeof(manufacturerArray32));
        std::memcpy(reinterpret_cast<void*>(object + 0xC2),
                    &manufacturerCapacity, sizeof(manufacturerCapacity));
    }

    uintptr_t manufacturerRow = 0;
    uint16_t modelCount = 0;
    uint16_t modelCapacity = 0;
    uint32_t modelArray32 = 0;
    uint32_t modelAllocatorContext32 = allocatorContext32;
    if (newManufacturer) {
        if (manufacturerCount >= manufacturerCapacity || !manufacturerArray)
            return fail("manufacturer-slot");
        manufacturerRow = manufacturerArray +
                          static_cast<uintptr_t>(manufacturerCount) * 24;
        if (!ReadableRange(manufacturerRow, 24))
            return fail("manufacturer-slot-unreadable");
    } else {
        manufacturerRow = manufacturerArray +
                          static_cast<uintptr_t>(manufacturerIndex) * 24;
        if (!ReadU16(manufacturerRow + 0x00, modelCount) ||
            !ReadU16(manufacturerRow + 0x02, modelCapacity) ||
            !ReadU32(manufacturerRow + 0x08, modelArray32) ||
            !ReadU32(manufacturerRow + 0x0C, modelAllocatorContext32) ||
            modelCount > 4096 || modelCapacity > 4096 ||
            modelCount > modelCapacity ||
            !modelAllocatorContext32 ||
            !ReadableRange(static_cast<uintptr_t>(modelAllocatorContext32), 4))
            return fail("model-header");

        const uintptr_t currentModels = static_cast<uintptr_t>(modelArray32);
        if ((modelCapacity && !currentModels) ||
            (currentModels && !ReadableRange(
                currentModels,
                static_cast<size_t>(modelCapacity) * 56)))
            return fail("model-array");

        for (uint32_t i = 0; i < modelCount; ++i) {
            uint32_t candidateVehicleId = 0;
            if (!ReadU32(currentModels + static_cast<uintptr_t>(i) * 56 + 0x28,
                         candidateVehicleId))
                return fail("model-row");
            if (candidateVehicleId == vehicleId)
                return true; // Already present; do not add a duplicate.
        }
    }

    if (modelCount == UINT16_MAX)
        return fail("model-count-overflow");

    if (modelCount == modelCapacity) {
        const uint32_t needed = static_cast<uint32_t>(modelCount) + 1;
        const uint32_t newCapacity = needed + (needed >> 1);
        const uint64_t bytes64 = static_cast<uint64_t>(newCapacity) * 56;
        if (!newCapacity || newCapacity > UINT16_MAX ||
            bytes64 > UINT32_MAX)
            return fail("model-capacity-overflow");

        void* resized = resizeArray(
            reinterpret_cast<void*>(static_cast<uintptr_t>(modelAllocatorContext32)),
            reinterpret_cast<void*>(static_cast<uintptr_t>(modelArray32)),
            static_cast<uint32_t>(bytes64));
        if (!resized ||
            !ReadableRange(reinterpret_cast<uintptr_t>(resized),
                           static_cast<size_t>(bytes64)))
            return fail("model-reallocation");

        modelArray32 = static_cast<uint32_t>(
            reinterpret_cast<uintptr_t>(resized));
        modelCapacity = static_cast<uint16_t>(newCapacity);
    } else if (!modelArray32) {
        return fail("model-array-null");
    }

    const uintptr_t modelArray = static_cast<uintptr_t>(modelArray32);
    const uintptr_t modelRow = modelArray +
                               static_cast<uintptr_t>(modelCount) * 56;
    if (!ReadableRange(modelRow, 56))
        return fail("model-slot-unreadable");

    uint8_t modelBytes[56]{};
    const uint16_t newModelCount = static_cast<uint16_t>(modelCount + 1);
    const uint32_t modelContext32 = modelAllocatorContext32;
    std::memcpy(modelBytes + 0x0C, &modelContext32, sizeof(modelContext32));
    std::memcpy(modelBytes + 0x1C, &modelContext32, sizeof(modelContext32));
    std::memcpy(modelBytes + 0x20, resourcePair, 2 * sizeof(uint32_t));
    std::memcpy(modelBytes + 0x28, &vehicleId, sizeof(vehicleId));
    std::memcpy(modelBytes + 0x2C, &modelNameString, sizeof(modelNameString));
    modelBytes[0x34] = 0xFF;
    std::memcpy(reinterpret_cast<void*>(modelRow), modelBytes, sizeof(modelBytes));

    if (newManufacturer) {
        uint8_t manufacturerBytes[24]{};
        std::memcpy(manufacturerBytes + 0x00, &newModelCount, sizeof(newModelCount));
        std::memcpy(manufacturerBytes + 0x02, &modelCapacity, sizeof(modelCapacity));
        std::memcpy(manufacturerBytes + 0x08, &modelArray32, sizeof(modelArray32));
        std::memcpy(manufacturerBytes + 0x0C, &modelContext32, sizeof(modelContext32));
        std::memcpy(manufacturerBytes + 0x10, &manufacturerId, sizeof(manufacturerId));
        std::memcpy(manufacturerBytes + 0x14, &manufacturerNameString, sizeof(manufacturerNameString));
        std::memcpy(reinterpret_cast<void*>(manufacturerRow),
                    manufacturerBytes, sizeof(manufacturerBytes));

        const uint16_t newManufacturerCount =
            static_cast<uint16_t>(manufacturerCount + 1);
        std::memcpy(reinterpret_cast<void*>(object + 0xC0),
                    &newManufacturerCount, sizeof(newManufacturerCount));
    } else {
        std::memcpy(reinterpret_cast<void*>(manufacturerRow + 0x00),
                    &newModelCount, sizeof(newModelCount));
        std::memcpy(reinterpret_cast<void*>(manufacturerRow + 0x02),
                    &modelCapacity, sizeof(modelCapacity));
        std::memcpy(reinterpret_cast<void*>(manufacturerRow + 0x08),
                    &modelArray32, sizeof(modelArray32));
    }

    appended = true;
    if (hit <= 64) {
        LOGF("[addon][easy-drive-inject] hit=%u result=ADDED vehicle=%u manufacturer=%08X manufacturerIndex=%u modelIndex=%u makerCount=%u makerCapacity=%u modelCount=%u modelCapacity=%u modelArray=%08X pair={%08X,%08X}",
             hit, vehicleId, manufacturerId,
             newManufacturer ? static_cast<unsigned>(manufacturerCount) :
                 static_cast<unsigned>(manufacturerIndex),
             static_cast<unsigned>(modelCount),
             static_cast<unsigned>(newManufacturer ? manufacturerCount + 1 : manufacturerCount),
             static_cast<unsigned>(manufacturerCapacity),
             static_cast<unsigned>(newModelCount),
             static_cast<unsigned>(modelCapacity), modelArray32,
             resourcePair[0], resourcePair[1]);
    }
    return true;
}


bool AppendEasyDriveAddonNoSpotChild(void* self, uintptr_t imageBase,
                                     uint32_t hit)
{
    if (!self || !imageBase)
        return false;

    static std::mutex childMutex;
    std::lock_guard<std::mutex> lock(childMutex);

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint16_t manufacturerCount = 0;
    uint16_t manufacturerCapacity = 0;
    uint32_t manufacturerArray32 = 0;
    if (!ReadU16(object + 0xC0, manufacturerCount) ||
        !ReadU16(object + 0xC2, manufacturerCapacity) ||
        !ReadU32(object + 0xC8, manufacturerArray32) ||
        manufacturerCount > 1024 || manufacturerCapacity > 4096 ||
        manufacturerCount > manufacturerCapacity || !manufacturerArray32 ||
        !IsValidReadArray(static_cast<uintptr_t>(manufacturerArray32),
                          manufacturerCount, 24)) {
        if (hit <= 16)
            LOGF("[addon][easy-drive-no-spot-child] result=SKIP reason=manufacturer-array hit=%u",
                 hit);
        return false;
    }

    uintptr_t manufacturerRow = 0;
    for (uint32_t i = 0; i < manufacturerCount; ++i) {
        const uintptr_t row =
            static_cast<uintptr_t>(manufacturerArray32) + i * 24u;
        uint32_t manufacturerId = 0;
        if (!ReadU32(row + 0x10, manufacturerId))
            return false;
        if (manufacturerId == kAddonTestManufacturerId) {
            manufacturerRow = row;
            break;
        }
    }
    if (!manufacturerRow)
        return false;

    uint16_t modelCount = 0;
    uint16_t modelCapacity = 0;
    uint32_t modelArray32 = 0;
    if (!ReadU16(manufacturerRow + 0x00, modelCount) ||
        !ReadU16(manufacturerRow + 0x02, modelCapacity) ||
        !ReadU32(manufacturerRow + 0x08, modelArray32) ||
        modelCount > 4096 || modelCapacity > 4096 ||
        modelCount > modelCapacity || !modelArray32 ||
        !IsValidReadArray(static_cast<uintptr_t>(modelArray32),
                          modelCount, 56)) {
        if (hit <= 16)
            LOGF("[addon][easy-drive-no-spot-child] result=SKIP reason=model-array hit=%u",
                 hit);
        return false;
    }

    uintptr_t modelRow = 0;
    for (uint32_t i = 0; i < modelCount; ++i) {
        const uintptr_t row =
            static_cast<uintptr_t>(modelArray32) + i * 56u;
        uint32_t vehicleId = 0;
        if (!ReadU32(row + 0x28, vehicleId))
            return false;
        if (vehicleId == kAddonTestVehicleId) {
            modelRow = row;
            break;
        }
    }
    if (!modelRow)
        return false;

    uint16_t childCount = 0;
    uint16_t childCapacity = 0;
    uint32_t childArray32 = 0;
    uint32_t childAllocatorContext32 = 0;
    if (!ReadU16(modelRow + 0x10, childCount) ||
        !ReadU16(modelRow + 0x12, childCapacity) ||
        !ReadU32(modelRow + 0x18, childArray32) ||
        !ReadU32(modelRow + 0x1C, childAllocatorContext32) ||
        childCount > 1024 || childCapacity > 4096 ||
        childCount > childCapacity ||
        (childCapacity && (!childArray32 ||
            !ReadableRange(static_cast<uintptr_t>(childArray32),
                           static_cast<size_t>(childCapacity) * 12u)))) {
        if (hit <= 16)
            LOGF("[addon][easy-drive-no-spot-child] result=SKIP reason=child-header hit=%u",
                 hit);
        return false;
    }

    for (uint32_t i = 0; i < childCount; ++i) {
        const uintptr_t child =
            static_cast<uintptr_t>(childArray32) + i * 12u;
        uint32_t selectionKey = 0;
        if (!ReadU32(child + 0x00, selectionKey))
            return false;
        if (selectionKey == kAddonTestVehicleId) {
            const bool spatialWritten =
                WriteU32Checked(child + 0x04, 0xFFFFFFFFu);
            const bool labelWritten =
                WriteU32Checked(child + 0x08, kAddonSwapCarStringId);
            if (hit <= 16)
                LOGF("[addon][easy-drive-no-spot-child] result=UPDATED hit=%u model=%08X child=%08X count=%u spatial=-1 label=%u writes={%u,%u}",
                     hit, static_cast<uint32_t>(modelRow),
                     static_cast<uint32_t>(child), childCount,
                     kAddonSwapCarStringId, spatialWritten ? 1u : 0u,
                     labelWritten ? 1u : 0u);
            return spatialWritten && labelWritten;
        }
    }

    uint16_t newCapacity = childCapacity;
    uintptr_t newChildArray = static_cast<uintptr_t>(childArray32);
    if (childCount == childCapacity) {
        const uint32_t needed = static_cast<uint32_t>(childCount) + 1;
        const uint32_t grown = needed + (needed >> 1);
        const uint64_t bytes64 = static_cast<uint64_t>(grown) * 12u;
        if (!grown || grown > std::numeric_limits<uint16_t>::max() ||
            bytes64 > std::numeric_limits<uint32_t>::max())
            return false;

        // Match AppendEasyDriveAddonVehicle: sub_A18F20 receives its
        // allocator context in ECX, then the old array and byte count on stack.
        using EasyDriveChildArrayResizeFn =
            void* (__thiscall*)(void*, void*, uint32_t);
        auto resizeArray = reinterpret_cast<EasyDriveChildArrayResizeFn>(
            imageBase + 0x00618F20);
        if (!childAllocatorContext32 ||
            !ReadableRange(static_cast<uintptr_t>(childAllocatorContext32), 4))
            return false;
        void* resized = resizeArray(
            reinterpret_cast<void*>(static_cast<uintptr_t>(childAllocatorContext32)),
            reinterpret_cast<void*>(newChildArray),
            static_cast<uint32_t>(bytes64));
        if (!resized ||
            !ReadableRange(reinterpret_cast<uintptr_t>(resized),
                           static_cast<size_t>(bytes64))) {
            if (hit <= 16)
                LOGF("[addon][easy-drive-no-spot-child] result=SKIP reason=child-reallocation hit=%u",
                     hit);
            return false;
        }

        newChildArray = reinterpret_cast<uintptr_t>(resized);
        newCapacity = static_cast<uint16_t>(grown);
    } else if (!newChildArray) {
        return false;
    }

    const uintptr_t childRow =
        newChildArray + static_cast<uintptr_t>(childCount) * 12u;
    const uint32_t childWords[3] = {
        kAddonTestVehicleId,
        0xFFFFFFFFu,
        kAddonSwapCarStringId
    };
    if (!WriteMemoryChecked(childRow, childWords, sizeof(childWords)))
        return false;

    const uint32_t newChildArray32 = static_cast<uint32_t>(newChildArray);
    if (newChildArray32 != childArray32 &&
        !WriteU32Checked(modelRow + 0x18, newChildArray32))
        return false;
    if (newCapacity != childCapacity &&
        !WriteU16Checked(modelRow + 0x12, newCapacity))
        return false;

    const uint16_t newChildCount = static_cast<uint16_t>(childCount + 1);
    if (!WriteU16Checked(modelRow + 0x10, newChildCount))
        return false;

    if (hit <= 16) {
        LOGF("[addon][easy-drive-no-spot-child] result=ADDED hit=%u model=%08X child=%08X count=%u->%u capacity=%u->%u selection=%u spatial=-1 label=%u",
             hit, static_cast<uint32_t>(modelRow),
             static_cast<uint32_t>(childRow), childCount, newChildCount,
             childCapacity, newCapacity, kAddonTestVehicleId,
             kAddonSwapCarStringId);
    }
    return true;
}

// Probe after the native Solo builder; append the test model and its no-spot child
// before the outer EasyDrive builder performs its text sorts.
int __fastcall HookedEasyDriveSoloPopulate(void* self, void* edx)
{
    if (!g_easyDriveSoloPopulate)
        return 0;

    const int result = g_easyDriveSoloPopulate(self);
    const uint32_t hit =
        g_easyDriveSoloPopulateHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!imageBase)
        return result;

    // sub_83C220 returns the global VehicleList object (VehicleManager + 0x754).
    // Do not derive it from self+0xDC: that is EasyDrive's separate context manager.
    using VehicleListAccessorFn = uintptr_t (__cdecl*)();
    using VehicleEntryFindFn = void* (__thiscall*)(void*, uint32_t);
    using VehicleResourcePairResolveFn =
        uint32_t* (__thiscall*)(void*, uint32_t*, uint32_t);

    auto getVehicleList = reinterpret_cast<VehicleListAccessorFn>(
        imageBase + 0x0043C220);
    auto findVehicleEntry = reinterpret_cast<VehicleEntryFindFn>(
        imageBase + kVehicleFindEntryByIdRva);
    auto resolveResourcePair = reinterpret_cast<VehicleResourcePairResolveFn>(
        imageBase + 0x00243B40); // sub_643B40

    const uintptr_t vehicleList = getVehicleList();
    void* addonEntry = vehicleList
        ? findVehicleEntry(reinterpret_cast<void*>(vehicleList),
                           kAddonTestVehicleId)
        : nullptr;
    void* donorEntry = vehicleList
        ? findVehicleEntry(reinterpret_cast<void*>(vehicleList),
                           kDonorVehicleId)
        : nullptr;

    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();
    uint32_t addonId = 0;
    uint32_t addonManufacturer = 0;
    uint32_t addonDescriptionString = 0;
    uint32_t addonModelString = 0;
    uint32_t addonLookupKey = 0;
    uint32_t addonFlags = 0;
    uint32_t donorLookupKey = 0;
    if (addonEntry) {
        const uintptr_t entry = reinterpret_cast<uintptr_t>(addonEntry);
        if (entry <= maxAddress - 0x68) {
            ReadU32(entry + 0x00, addonId);
            ReadU32(entry + 0x0C, addonDescriptionString);
            ReadU32(entry + 0x10, addonModelString);
            ReadU32(entry + 0x14, addonManufacturer);
            ReadU32(entry + 0x2C, addonLookupKey);
            ReadU32(entry + 0x64, addonFlags);
        }
    }
    if (donorEntry) {
        const uintptr_t entry = reinterpret_cast<uintptr_t>(donorEntry);
        if (entry <= maxAddress - 0x30)
            ReadU32(entry + 0x2C, donorLookupKey);
    }

    uint32_t manager32 = 0;
    ReadU32(reinterpret_cast<uintptr_t>(self) + 0xDC, manager32);
    uintptr_t resourceContext = 0;
    uint32_t resourceDescriptor = 0;
    uint32_t resourceOffset = 0;
    uint32_t addonPair[2]{};
    uint32_t donorPair[2]{};
    if (manager32 &&
        static_cast<uintptr_t>(manager32) <= maxAddress - 0x2AB74) {
        resourceContext = static_cast<uintptr_t>(manager32) + 0x2AB00;
        ReadU32(resourceContext + 0x6C, resourceDescriptor);
        ReadU32(resourceContext + 0x70, resourceOffset);
        if (ReadableRange(resourceContext, 0x74) && addonEntry && addonLookupKey)
            resolveResourcePair(reinterpret_cast<void*>(resourceContext),
                                addonPair, addonLookupKey);
        if (ReadableRange(resourceContext, 0x74) && donorEntry && donorLookupKey)
            resolveResourcePair(reinterpret_cast<void*>(resourceContext),
                                donorPair, donorLookupKey);
    }

    bool easyDriveEntryReady = false;
    bool easyDriveEntryAdded = false;
    if (g_addonTestRowReady.load(std::memory_order_acquire) &&
        addonEntry && addonPair[0]) {
        easyDriveEntryReady = AppendEasyDriveAddonVehicle(
            self, vehicleList, imageBase,
            reinterpret_cast<uintptr_t>(addonEntry), addonPair,
            hit, easyDriveEntryAdded);
        if (hit <= 64) {
            LOGF("[addon][easy-drive-inject] hit=%u ready=%u added=%u addonId=%u maker=%08X",
                 hit, easyDriveEntryReady ? 1u : 0u,
                 easyDriveEntryAdded ? 1u : 0u,
                 addonId, addonManufacturer);
        }
        if (easyDriveEntryReady)
            AppendEasyDriveAddonNoSpotChild(self, imageBase, hit);
    }
    // The ADDON row and direct SWAP CAR child above are functional. The rest
    // of this wrapper is a one-off RE snapshot of donor/source metadata.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return result;
    if (hit > 64)
        return result;

    const auto readPairRecordCount = [&](const uint32_t pair[2],
                                         uint16_t& count) -> bool {
        uint32_t resourceBase = 0;
        if (!pair[0] ||
            static_cast<uintptr_t>(pair[0]) > maxAddress - 0x28 ||
            !ReadU32(static_cast<uintptr_t>(pair[0]) + 0x28, resourceBase) ||
            !resourceBase ||
            static_cast<uintptr_t>(resourceBase) > maxAddress - 0x2A ||
            static_cast<uintptr_t>(pair[1]) >
                maxAddress - static_cast<uintptr_t>(resourceBase) - 0x2A)
            return false;
        return ReadU16(static_cast<uintptr_t>(resourceBase) + pair[1] + 0x28,
                       count);
    };

    uint16_t addonPairRecordCount = 0;
    uint16_t donorPairRecordCount = 0;
    const bool addonPairCountReadable =
        readPairRecordCount(addonPair, addonPairRecordCount);
    const bool donorPairCountReadable =
        readPairRecordCount(donorPair, donorPairRecordCount);

    LOGF("[addon][easy-drive-addon-entry] hit=%u self=%p manager=%08X vehicleList=%08X addonEntry=%08X addonFound=%u addonId=%u manufacturer=%08X descriptionString=%u modelString=%u lookupKey=%08X flags=%08X donorEntry=%08X donorLookupKey=%08X resourceContext=%08X resourceDescriptor=%08X resourceOffset=%08X addonPair={%08X,%08X,count:%u,countReadable:%u} donorPair={%08X,%08X,count:%u,countReadable:%u} pairSameAsDonor=%u result=%d",
         hit, self, manager32, static_cast<uint32_t>(vehicleList),
         static_cast<uint32_t>(reinterpret_cast<uintptr_t>(addonEntry)),
         addonEntry ? 1u : 0u, addonId, addonManufacturer,
         addonDescriptionString, addonModelString, addonLookupKey, addonFlags,
         static_cast<uint32_t>(reinterpret_cast<uintptr_t>(donorEntry)),
         donorLookupKey, static_cast<uint32_t>(resourceContext),
         resourceDescriptor, resourceOffset,
         addonPair[0], addonPair[1], static_cast<unsigned>(addonPairRecordCount),
         addonPairCountReadable ? 1u : 0u,
         donorPair[0], donorPair[1], static_cast<unsigned>(donorPairRecordCount),
         donorPairCountReadable ? 1u : 0u,
         (addonPair[0] == donorPair[0] && addonPair[1] == donorPair[1]) ? 1u : 0u,
         result);
    return result;
}


// Observe the selected native 56-byte model row and its nested 12-byte entries.
char __fastcall HookedEasyDriveModelSelect(void* self, void* edx, int selection)
{
    if (!g_easyDriveModelSelect) return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveModelSelect(self, selection);
    const char result = g_easyDriveModelSelect(self, selection);
    const uint32_t hit = g_easyDriveModelSelectHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit > 128) return result;

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t makerRow32 = 0, selectedModel32 = 0;
    ReadU32(object + 0xD0, makerRow32);
    ReadU32(object + 0xD4, selectedModel32);
    uint16_t makerModelCount = 0, makerModelCapacity = 0;
    uint32_t makerModelArray = 0, makerId = 0;
    if (makerRow32 && ReadableRange(makerRow32, 24)) {
        ReadU16(makerRow32 + 0x00, makerModelCount);
        ReadU16(makerRow32 + 0x02, makerModelCapacity);
        ReadU32(makerRow32 + 0x08, makerModelArray);
        ReadU32(makerRow32 + 0x10, makerId);
    }
    uint32_t vehicleId = 0, modelNameString = 0, pairObject = 0, pairOffset = 0, modelContext = 0;
    uint8_t modelState = 0xFF;
    uint16_t childCount = 0, childCapacity = 0;
    uint32_t childArray = 0;
    const bool modelReadable = selectedModel32 && ReadableRange(selectedModel32, 56);
    if (modelReadable) {
        const uintptr_t model = selectedModel32;
        ReadU32(model + 0x20, pairObject);
        ReadU32(model + 0x24, pairOffset);
        ReadU32(model + 0x28, vehicleId);
        ReadU32(model + 0x2C, modelNameString);
        ReadU32(model + 0x30, modelContext);
        ReadU8(model + 0x34, modelState);
        ReadU16(model + 0x10, childCount);
        ReadU16(model + 0x12, childCapacity);
        ReadU32(model + 0x18, childArray);
    }
    bool childArrayReadable = false;
    uint32_t w[9]{}, wordsRead = 0;
    if (modelReadable && childCount > 0 && childCount <= 3 && childArray) {
        childArrayReadable = ReadableRange(childArray, static_cast<size_t>(childCount) * 12);
        if (childArrayReadable) {
            for (uint16_t i=0;i<childCount;++i) for (uint32_t j=0;j<3;++j) {
                if (ReadU32(static_cast<uintptr_t>(childArray)+i*12+j*4,w[i*3+j])) ++wordsRead;
            }
        }
    }
    LOGF("[addon][easy-drive-model-select] hit=%u self=%08X selection=%d result=%u makerRow=%08X makerId=%08X makerModels={count:%u,capacity:%u,array:%08X} modelRow=%08X modelReadable=%u vehicleId=%u modelString=%u resourcePair={%08X,%08X} modelContext=%08X state=%02X children={count:%u,capacity:%u,array:%08X,readable:%u,wordsRead:%u,values:{%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X}}",
         hit, static_cast<uint32_t>(object), selection, static_cast<unsigned>(static_cast<uint8_t>(result)),
         makerRow32, makerId, static_cast<unsigned>(makerModelCount), static_cast<unsigned>(makerModelCapacity),
         makerModelArray, selectedModel32, modelReadable?1u:0u, vehicleId, modelNameString,
         pairObject, pairOffset, modelContext, modelState, static_cast<unsigned>(childCount),
         static_cast<unsigned>(childCapacity), childArray, childArrayReadable?1u:0u, wordsRead,
         w[0],w[1],w[2],w[3],w[4],w[5],w[6],w[7],w[8]);
    return result;
}

static void CopyCarSwapEventName(const char* source, char* destination, size_t capacity)
{
    if (!destination || capacity == 0)
        return;
    destination[0] = '\\0';
    if (!source)
        return;

    const uintptr_t address = reinterpret_cast<uintptr_t>(source);
    for (size_t i = 0; i + 1 < capacity; ++i) {
        uint8_t value = 0;
        if (!ReadU8(address + i, value))
            break;
        if (value == 0)
            break;
        destination[i] = (value >= 0x20 && value <= 0x7E)
            ? static_cast<char>(value) : '?';
        destination[i + 1] = '\\0';
    }
}

void ReadCarSwapRuntimeGlobals(uint32_t& targetKey, uint32_t& targetKeyMirror);

// Observe EasyDrive's event dispatcher separately from the CarSwap HSM.
// The ADDON no-spot action is handled after sub_803BF0 selects its child;
// at this dispatcher entry, self+0xD8 still points to the previous selection (often null).
char __fastcall HookedEasyDriveEventDispatch(
    void* self, void* edx, const char* eventName, int payload)
{
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveEventDispatch ? g_easyDriveEventDispatch(self, eventName, payload) : 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    char safeName[80]{};
    CopyCarSwapEventName(eventName, safeName, sizeof(safeName));
    const uint32_t hit =
        g_easyDriveEventDispatchHits.fetch_add(1, std::memory_order_relaxed) + 1;

    const char result = g_easyDriveEventDispatch
        ? g_easyDriveEventDispatch(self, eventName, payload) : 0;
    if (hit <= 128) {
        LOGF("[addon][easy-drive-event-dispatch] hit=%u self=%08X event=%s eventPtr=%08X payload=%08X result=%u caller=%08X",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             safeName, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(eventName)),
             static_cast<uint32_t>(payload),
             static_cast<unsigned>(static_cast<uint8_t>(result)),
             static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedEasyDriveChildSelect(
    void* self, void* edx, const char* selectionName)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    char safeSelection[80]{};
    CopyCarSwapEventName(selectionName, safeSelection, sizeof(safeSelection));
    uint32_t modelBefore = 0, childBefore = 0;
    ReadU32(object + 0xD4, modelBefore);
    ReadU32(object + 0xD8, childBefore);

    // sub_803BF0 must run first: it resolves the requested child and writes the
    // selected 12-byte child pointer to self+0xD8. Only after that is it safe to
    // match/activate our synthetic ADDON child.
    const int result = g_easyDriveChildSelect
        ? g_easyDriveChildSelect(self, selectionName) : 0;

    uint32_t modelAfter = 0, childAfter = 0, selectedVehicleId = 0;
    ReadU32(object + 0xD4, modelAfter);
    ReadU32(object + 0xD8, childAfter);
    const bool modelPointerReadable =
        modelAfter && ReadableRange(static_cast<uintptr_t>(modelAfter), 56);
    const bool modelIdReadable = modelPointerReadable &&
        ReadU32(static_cast<uintptr_t>(modelAfter) + 0x28, selectedVehicleId);
    uint32_t childWords[3]{};
    const bool childPointerReadable =
        childAfter && ReadableRange(static_cast<uintptr_t>(childAfter), 12);
    const bool childTupleReadable = childPointerReadable &&
        ReadU32(static_cast<uintptr_t>(childAfter) + 0x00, childWords[0]) &&
        ReadU32(static_cast<uintptr_t>(childAfter) + 0x04, childWords[1]) &&
        ReadU32(static_cast<uintptr_t>(childAfter) + 0x08, childWords[2]);
    const bool isAddonNoSpotChild =
        modelIdReadable &&
        selectedVehicleId == kAddonTestVehicleId &&
        childTupleReadable &&
        childWords[0] == kAddonTestVehicleId &&
        childWords[1] == 0xFFFFFFFFu &&
        childWords[2] == kAddonSwapCarStringId;

    const uint32_t hit =
        g_easyDriveChildSelectHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][easy-drive-child-select] hit=%u self=%08X input=%s inputPtr=%08X model={%08X->%08X,idReadable:%u,id:%u} child={%08X->%08X,ptrReadable:%u,tupleReadable:%u,words:{%08X,%08X,%08X}} addonChildMatch=%u result=%08X caller=%08X",
             hit, static_cast<uint32_t>(object), safeSelection,
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(selectionName)),
             modelBefore, modelAfter, modelIdReadable ? 1u : 0u,
             selectedVehicleId, childBefore, childAfter,
             childPointerReadable ? 1u : 0u, childTupleReadable ? 1u : 0u,
             childWords[0], childWords[1], childWords[2],
             isAddonNoSpotChild ? 1u : 0u,
             static_cast<uint32_t>(result),
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    }

    if (isAddonNoSpotChild) {
        uint32_t targetBefore = 0, mirrorBefore = 0;
        ReadCarSwapRuntimeGlobals(targetBefore, mirrorBefore);
        const bool activationAvailable = g_easyDriveSelectedChildActivate != nullptr;
        if (activationAvailable) {
            // Call the original sub_803C60 trampoline once, after sub_803BF0
            // has populated self+0xD8. Its own native state/player guards remain
            // authoritative; do not bypass or force them.
            g_easyDriveSelectedChildActivate(self);
        }
        uint32_t targetAfter = 0, mirrorAfter = 0;
        ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
        if (hit <= 128) {
            LOGF("[addon][easy-drive-direct-swap] stage=POST_CHILD_SELECT action=%s self=%08X model=%08X vehicle=%u child=%08X tuple={%08X,%08X,%08X} activationAvailable=%u target={%08X,%08X}->{%08X,%08X} selectResult=%08X",
                 activationAvailable ? "ACTIVATE_ADDON_CHILD" : "ACTIVATION_HOOK_MISSING",
                 static_cast<uint32_t>(object), modelAfter, selectedVehicleId,
                 childAfter, childWords[0], childWords[1], childWords[2],
                 activationAvailable ? 1u : 0u,
                 targetBefore, mirrorBefore, targetAfter, mirrorAfter,
                 static_cast<uint32_t>(result));
        }
    }

    return result;
}

void __fastcall HookedEasyDriveSelectedChildActivate(void* self, void* edx)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t model = 0, child = 0;
    ReadU32(object + 0xD4, model);
    ReadU32(object + 0xD8, child);
    uint32_t childWords[3]{};
    if (child)
        for (uint32_t i = 0; i < 3; ++i)
            ReadU32(static_cast<uintptr_t>(child) + i * 4, childWords[i]);
    uint32_t targetBefore = 0, mirrorBefore = 0;
    ReadCarSwapRuntimeGlobals(targetBefore, mirrorBefore);
    if (g_easyDriveSelectedChildActivate)
        g_easyDriveSelectedChildActivate(self);
    uint32_t targetAfter = 0, mirrorAfter = 0;
    ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
    const uint32_t hit =
        g_easyDriveSelectedChildActivateHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][easy-drive-child-activate] hit=%u self=%08X model=%08X child=%08X childWords={%08X,%08X,%08X} target={%08X,%08X}->{%08X,%08X} caller=%08X",
             hit, static_cast<uint32_t>(object), model, child,
             childWords[0], childWords[1], childWords[2],
             targetBefore, mirrorBefore, targetAfter, mirrorAfter,
             static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress())));
    }
}

char __fastcall HookedCarSwapEventDispatch(
    void* self, void* edx, const char* eventName, int payload)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    char safeName[80]{};
    CopyCarSwapEventName(eventName, safeName, sizeof(safeName));
    const uint32_t hit =
        g_carSwapEventDispatchHits.fetch_add(1, std::memory_order_relaxed) + 1;

    // EasyDrive has already published the ADDON vehicle ID through sub_73B7D0.
    // The native OnJumpToJackspot handler then calls sub_6FA850 and blindly
    // dereferences the missing Jack Spot record. For this one no-spot target,
    // consume that event and let the CarSwap HSM process the published key.
    uint32_t targetKey = 0, targetKeyMirror = 0;
    ReadCarSwapRuntimeGlobals(targetKey, targetKeyMirror);
    if (hit <= 512) {
        LOGF("[addon][carswap-event-dispatch] phase=before hit=%u self=%08X event=%s payload=%08X target={%08X,%08X} caller=%08X",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             safeName, static_cast<uint32_t>(payload),
             targetKey, targetKeyMirror, static_cast<uint32_t>(caller));
    }
    if (std::strcmp(safeName, "OnJumpToJackspot") == 0 &&
        (targetKey == kAddonTestVehicleId ||
         targetKeyMirror == kAddonTestVehicleId)) {
        if (hit <= 512) {
            LOGF("[addon][carswap-event-dispatch] action=BLOCK_NO_SPOT hit=%u self=%08X event=%s target={%08X,%08X} payload=%08X caller=%08X",
                 hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
                 safeName, targetKey, targetKeyMirror,
                 static_cast<uint32_t>(payload), static_cast<uint32_t>(caller));
        }
        return 1;
    }

    const char result = g_carSwapEventDispatch
        ? g_carSwapEventDispatch(self, eventName, payload) : 0;
    uint32_t targetAfter = 0, mirrorAfter = 0;
    ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
    if (hit <= 512) {
        LOGF("[addon][carswap-event-dispatch] phase=after hit=%u self=%08X event=%s eventPtr=%08X payload=%08X result=%u target={%08X,%08X} caller=%08X",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             safeName, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(eventName)),
             static_cast<uint32_t>(payload),
             static_cast<unsigned>(static_cast<uint8_t>(result)),
             targetAfter, mirrorAfter, static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedCarSwapAlternateTarget(void* self, void* edx)
{
    uint32_t beforeKey = 0, beforeMirror = 0;
    ReadCarSwapRuntimeGlobals(beforeKey, beforeMirror);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_carSwapAlternateTarget
        ? g_carSwapAlternateTarget(self) : 0;
    uint32_t afterKey = 0, afterMirror = 0;
    ReadCarSwapRuntimeGlobals(afterKey, afterMirror);
    const uint32_t hit =
        g_carSwapAlternateTargetHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][carswap-alternate-target] hit=%u self=%08X before={key:%08X,mirror:%08X} after={key:%08X,mirror:%08X} result=%08X caller=%08X",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             beforeKey, beforeMirror, afterKey, afterMirror,
             static_cast<uint32_t>(result), static_cast<uint32_t>(caller));
    }
    return result;
}

int __fastcall HookedCarSwapStateMachineTick(void* self, void* edx)
{
    struct Snapshot {
        uint32_t phase = 0, candidateCount = 0, selectedSlot = 0;
        uint8_t active = 0;
        uint32_t selectedKeyA = 0, selectedVehicleId = 0, selectedKeyB = 0;
        uint32_t selectedWord70 = 0, selectedState = 0, selectedAux = 0;
    };
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    auto readSnapshot = [&](Snapshot& out) {
        ReadU32(object + 38656, out.phase);
        ReadU8(object + 38696, out.active);
        ReadU32(object + 38480, out.candidateCount);
        ReadU32(object + 38536, out.selectedSlot);
        const int32_t slot = static_cast<int32_t>(out.selectedSlot);
        if (slot >= 0 && out.candidateCount <= 256 &&
            static_cast<uint32_t>(slot) < out.candidateCount) {
            const uintptr_t row = object + 80u + static_cast<uintptr_t>(slot) * 160u;
            ReadU32(row + 0x60, out.selectedKeyA);
            ReadU32(row + 0x64, out.selectedVehicleId);
            ReadU32(row + 0x68, out.selectedKeyB);
            ReadU32(row + 0x70, out.selectedWord70);
            ReadU32(row + 0x74, out.selectedState);
            ReadU32(row + 0x78, out.selectedAux);
        }
    };

    const uint32_t hit =
        g_carSwapStateMachineTickHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t targetBefore = 0, mirrorBefore = 0;
    ReadCarSwapRuntimeGlobals(targetBefore, mirrorBefore);
    const bool addonBefore =
        IsAddonVehicleId(targetBefore) || IsAddonVehicleId(mirrorBefore);

    Snapshot before{};
    uint32_t addonHit = 0;
    if (addonBefore) {
        addonHit = g_carSwapStateMachineTickAddonTraceHits.fetch_add(
                       1, std::memory_order_relaxed) + 1;
        readSnapshot(before);
        // Emit the pre-call state for a bounded number of ADDON ticks. If the
        // native HSM crashes inside this call, this is the last surviving state.
        if (addonHit <= 256) {
            LOGF("[addon][carswap-hsm-tick] phase=before hit=%u addonHit=%u self=%08X caller=%08X phase=%u active=%u candidates=%u slot=%d selected={key:%08X,vehicle:%u,keyB:%08X,word70:%08X,state:%u,aux:%u} target={%08X,%08X}",
                 hit, addonHit, static_cast<uint32_t>(object),
                 static_cast<uint32_t>(caller), before.phase,
                 static_cast<unsigned>(before.active), before.candidateCount,
                 static_cast<int32_t>(before.selectedSlot),
                 before.selectedKeyA, before.selectedVehicleId,
                 before.selectedKeyB, before.selectedWord70,
                 before.selectedState, before.selectedAux,
                 targetBefore, mirrorBefore);
        }
    }

    const int result = g_carSwapStateMachineTick
        ? g_carSwapStateMachineTick(self) : 0;

    uint32_t targetAfter = 0, mirrorAfter = 0;
    ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
    const bool addonAfter =
        IsAddonVehicleId(targetAfter) || IsAddonVehicleId(mirrorAfter);
    if (!addonBefore && !addonAfter)
        return result;

    Snapshot after{};
    readSnapshot(after);
    if (!addonBefore) {
        addonHit = g_carSwapStateMachineTickAddonTraceHits.fetch_add(
                       1, std::memory_order_relaxed) + 1;
    }

    const bool changed =
        before.phase != after.phase || before.active != after.active ||
        before.candidateCount != after.candidateCount ||
        before.selectedSlot != after.selectedSlot ||
        before.selectedKeyA != after.selectedKeyA ||
        before.selectedVehicleId != after.selectedVehicleId ||
        before.selectedKeyB != after.selectedKeyB ||
        before.selectedWord70 != after.selectedWord70 ||
        before.selectedState != after.selectedState ||
        before.selectedAux != after.selectedAux ||
        targetBefore != targetAfter || mirrorBefore != mirrorAfter;
    if (addonHit <= 256 || changed) {
        uint32_t nativeCandidateBase = 0, activeSpotIndex = 0;
        uint32_t selectedSpatialKey = 0, selectedSecondaryKey = 0;
        uint32_t selectedAuxA = 0, selectedAuxB = 0;
        ReadU32(object + 0x9714, nativeCandidateBase);
        ReadU32(object + 0x9718, activeSpotIndex);
        ReadU32(object + 0x96B0, selectedAuxA);
        ReadU32(object + 0x96B4, selectedAuxB);
        ReadU32(object + 0x96B8, selectedSpatialKey);
        ReadU32(object + 0x96BC, selectedSecondaryKey);

        LOGF("[addon][carswap-hsm-tick] phase=after hit=%u addonHit=%u self=%08X caller=%08X result=%08X phase={%u->%u} active={%u->%u} candidates={%u->%u} slot={%d->%d} selectedBefore={%08X,%u,%08X,word70:%08X,state:%u,aux:%u} selectedAfter={%08X,%u,%08X,word70:%08X,state:%u,aux:%u} target={%08X,%08X}->{%08X,%08X}",
             hit, addonHit, static_cast<uint32_t>(object),
             static_cast<uint32_t>(caller), static_cast<uint32_t>(result),
             before.phase, after.phase,
             static_cast<unsigned>(before.active), static_cast<unsigned>(after.active),
             before.candidateCount, after.candidateCount,
             static_cast<int32_t>(before.selectedSlot),
             static_cast<int32_t>(after.selectedSlot),
             before.selectedKeyA, before.selectedVehicleId, before.selectedKeyB,
             before.selectedWord70, before.selectedState, before.selectedAux,
             after.selectedKeyA, after.selectedVehicleId, after.selectedKeyB,
             after.selectedWord70, after.selectedState, after.selectedAux,
             targetBefore, mirrorBefore, targetAfter, mirrorAfter);
        LOGF("[addon][carswap-hsm-runtime] nativeBase=%u activeSpot=%d aux={%08X,%08X} selectedKeys={%08X,%08X}",
             nativeCandidateBase, static_cast<int32_t>(activeSpotIndex),
             selectedAuxA, selectedAuxB, selectedSpatialKey, selectedSecondaryKey);
    }
    return result;
}

uint64_t* __fastcall HookedCarSwapPhaseEventAppend(
    void* self, void* edx, const uint64_t* eventRecord)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t recordAddress = reinterpret_cast<uintptr_t>(eventRecord);
    uint32_t words[4]{};
    bool readable = true;
    for (uint32_t i = 0; i < 4; ++i)
        readable = ReadU32(recordAddress + i * sizeof(uint32_t), words[i]) && readable;

    if (!readable || words[0] != 24)
        return g_carSwapPhaseEventAppend
            ? g_carSwapPhaseEventAppend(self, eventRecord) : nullptr;

    uint64_t* result = g_carSwapPhaseEventAppend
        ? g_carSwapPhaseEventAppend(self, eventRecord) : nullptr;
    uint32_t stored[4]{};
    bool storedReadable = result != nullptr;
    const uintptr_t resultAddress = reinterpret_cast<uintptr_t>(result);
    for (uint32_t i = 0; i < 4 && storedReadable; ++i)
        storedReadable = ReadU32(resultAddress + i * sizeof(uint32_t), stored[i]) && storedReadable;

    const uint32_t hit =
        g_carSwapPhaseEventAppendHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][carswap-event24-append] hit=%u self=%08X caller=%08X input={%08X,%08X,%08X,%08X} stored=%08X readable=%u output={%08X,%08X,%08X,%08X}",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             static_cast<uint32_t>(caller),
             words[0], words[1], words[2], words[3],
             static_cast<uint32_t>(resultAddress), storedReadable ? 1u : 0u,
             stored[0], stored[1], stored[2], stored[3]);
    }
    return result;
}

int __stdcall HookedCarSwapEvent11Notify(int target, int value)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_carSwapEvent11Notify
        ? g_carSwapEvent11Notify(target, value) : 0;
    const uint32_t hit =
        g_carSwapEvent11NotifyHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][carswap-event11-notify] hit=%u target=%08X value=%08X result=%08X caller=%08X",
             hit, static_cast<uint32_t>(target), static_cast<uint32_t>(value),
             static_cast<uint32_t>(result), static_cast<uint32_t>(caller));
    }
    return result;
}

char __fastcall HookedCarSwapJackspotDataTick(void* self, void* edx)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t outputBefore = 0, requestBefore = 0, timerBefore = 0;
    uint8_t enabledBefore = 0, activeBefore = 0;
    ReadU32(object + 12, outputBefore);
    ReadU32(object + 16, requestBefore);
    ReadU8(object + 20, enabledBefore);
    ReadU8(object + 21, activeBefore);
    ReadU32(object + 24, timerBefore);
    const uint32_t hit =
        g_carSwapJackspotDataTickHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t targetBefore = 0, mirrorBefore = 0;
    ReadCarSwapRuntimeGlobals(targetBefore, mirrorBefore);
    const bool addonTarget =
        IsAddonVehicleId(targetBefore) || IsAddonVehicleId(mirrorBefore);
    const uint32_t addonHit = addonTarget
        ? g_carSwapJackspotDataTickAddonTraceHits.fetch_add(
              1, std::memory_order_relaxed) + 1
        : 0;
    // This function is called every frame; only a bounded window is traced,
    // with an independent budget once an ADDON is selected.
    const bool traceThisCall = hit <= 16 || (addonTarget && addonHit <= 64);
    if (traceThisCall) {
        LOGF("[addon][carswap-jackspot-tick] phase=before hit=%u addonHit=%u self=%08X caller=%08X request=%08X output=%08X enabled=%u active=%u timerBits=%08X target={%08X,%08X}",
             hit, addonHit, static_cast<uint32_t>(object), static_cast<uint32_t>(caller),
             requestBefore, outputBefore, static_cast<unsigned>(enabledBefore),
             static_cast<unsigned>(activeBefore), timerBefore,
             targetBefore, mirrorBefore);
    }

    const char result = g_carSwapJackspotDataTick
        ? g_carSwapJackspotDataTick(self) : 0;
    uint32_t outputAfter = 0, requestAfter = 0, timerAfter = 0;
    uint8_t enabledAfter = 0, activeAfter = 0;
    ReadU32(object + 12, outputAfter);
    ReadU32(object + 16, requestAfter);
    ReadU8(object + 20, enabledAfter);
    ReadU8(object + 21, activeAfter);
    ReadU32(object + 24, timerAfter);
    const bool changed =
        outputBefore != outputAfter || requestBefore != requestAfter ||
        enabledBefore != enabledAfter || activeBefore != activeAfter;
    if (traceThisCall || changed) {
        uint32_t targetAfter = 0, mirrorAfter = 0;
        ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
        LOGF("[addon][carswap-jackspot-tick] phase=after hit=%u addonHit=%u self=%08X request={%08X->%08X} output={%08X->%08X} enabled={%u->%u} active={%u->%u} timerBits={%08X->%08X} result=%u target={%08X,%08X}",
             hit, addonHit, static_cast<uint32_t>(object), requestBefore, requestAfter,
             outputBefore, outputAfter,
             static_cast<unsigned>(enabledBefore), static_cast<unsigned>(enabledAfter),
             static_cast<unsigned>(activeBefore), static_cast<unsigned>(activeAfter),
             timerBefore, timerAfter, static_cast<unsigned>(static_cast<uint8_t>(result)),
             targetAfter, mirrorAfter);
    }
    return result;
}

void ReadCarSwapRuntimeGlobals(uint32_t& targetKey, uint32_t& targetKeyMirror)
{
    targetKey = 0;
    targetKeyMirror = 0;
    static const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!imageBase)
        return;
    ReadU32(imageBase + 0x00CC5BB4u, targetKey);       // IDA dword_10C5BB4
    ReadU32(imageBase + 0x00CC5BB8u, targetKeyMirror); // IDA dword_10C5BB8
}

// sub_73B7D0 only stores the incoming target key into two globals. Capture
// the key and caller; the original function remains responsible for the writes.

bool CaptureAddonPlayerTransforms(uintptr_t hsmObject,
                                  uint32_t transformA[4],
                                  uint32_t transformB[4])
{
    if (!hsmObject || !transformA || !transformB)
        return false;

    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!imageBase)
        return false;

    using EasyDriveManagerGetFn = uintptr_t (__thiscall*)(void* self);
    using PlayerProfileGetFn = uintptr_t (__thiscall*)(void* self);
    using PlayerTransformCopyFn = void* (__thiscall*)(void* self, void* out);

    auto getManager = reinterpret_cast<EasyDriveManagerGetFn>(
        imageBase + 0x00374650); // sub_774650
    auto getPlayerProfile = reinterpret_cast<PlayerProfileGetFn>(
        imageBase + 0x002BF330); // sub_6BF330
    auto copyPositionTransform = reinterpret_cast<PlayerTransformCopyFn>(
        imageBase + 0x002B9EA0); // sub_6B9EA0
    auto copyOrientationTransform = reinterpret_cast<PlayerTransformCopyFn>(
        imageBase + 0x002BA380); // sub_6BA380

    const uintptr_t manager = getManager(reinterpret_cast<void*>(hsmObject));
    if (!manager)
        return false;
    const uintptr_t profile =
        getPlayerProfile(reinterpret_cast<void*>(manager));
    uint32_t playerEntityIndex = 0xFFFFFFFFu;
    if (!profile || !ReadableRange(profile, 0xA4) ||
        !ReadU32(profile + 0xA0, playerEntityIndex) ||
        playerEntityIndex == 0xFFFFFFFFu ||
        playerEntityIndex == 0x0000FFFFu ||
        playerEntityIndex > 0x7FFFu)
        return false;

    alignas(16) uint32_t localA[4]{};
    alignas(16) uint32_t localB[4]{};
    if (!copyPositionTransform(reinterpret_cast<void*>(profile), localA) ||
        !copyOrientationTransform(reinterpret_cast<void*>(profile), localB))
        return false;

    std::memcpy(transformA, localA, sizeof(localA));
    std::memcpy(transformB, localB, sizeof(localB));
    return true;
}

void ArmAddonCarSwapCandidate(uint32_t targetKey);

void AppendAddonCarSwapCandidate(void* self)
{
    const uint32_t hit =
        g_addonCarSwapCandidateBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    g_addonCarSwapHsmObject.store(object, std::memory_order_release);
    g_addonCarSwapCandidateIndices[0].store(-1, std::memory_order_release);

    if (!self || !g_addonTestRowReady.load(std::memory_order_acquire))
        return;

    uint32_t candidateCount = 0;
    uint32_t nativeCandidateBase = 0;
    if (!ReadU32(object + 38480, candidateCount) ||
        !ReadU32(object + 38676, nativeCandidateBase) ||
        nativeCandidateBase >= 239 ||
        candidateCount != nativeCandidateBase + 1 ||
        candidateCount >= 240 ||
        !ReadableRange(object + 80,
                      static_cast<size_t>(candidateCount + 1) * 160u)) {
        if (hit <= 16)
            LOGF("[addon][carswap-addon-candidate] result=SKIP hit=%u reason=table-header count=%u nativeBase=%u",
                 hit, candidateCount, nativeCandidateBase);
        return;
    }

    uint32_t spawnParameter = 0;
    bool donorFound = false;
    for (uint32_t i = 0; i < nativeCandidateBase; ++i) {
        const uintptr_t nativeRow =
            object + 80u + static_cast<uintptr_t>(i) * 160u;
        uint32_t vehicleId = 0;
        if (!ReadU32(nativeRow + 0x64, vehicleId))
            return;
        if (vehicleId == kDonorVehicleId) {
            donorFound = ReadU32(nativeRow + 0x70, spawnParameter);
            break;
        }
    }
    if (!donorFound) {
        if (hit <= 16)
            LOGF("[addon][carswap-addon-candidate] result=SKIP hit=%u reason=donor-spawn-parameter donor=%u",
                 hit, kDonorVehicleId);
        return;
    }

    // The row is dormant until EasyDrive publishes this selection key.
    // ArmAddonCarSwapCandidate captures the then-current player transforms
    // immediately before it writes the ADDON Vehicle ID into +0x64.
    alignas(16) uint32_t transformA[4]{};
    alignas(16) uint32_t transformB[4]{};

    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!imageBase)
        return;

    using AddonCarSwapCandidateBuildFn =
        int (__thiscall*)(void* row, uint32_t initialVehicleId,
                          uint32_t spawnParameter, uint32_t selectionKey,
                          uint32_t noSpotKey, uint32_t reservedKey,
                          const void* transformA, const void* transformB);
    auto buildCandidate = reinterpret_cast<AddonCarSwapCandidateBuildFn>(
        imageBase + 0x0033B440); // sub_73B440

    const int32_t candidateIndex = static_cast<int32_t>(candidateCount);
    const uintptr_t row = object + 80u +
        static_cast<uintptr_t>(candidateIndex) * 160u;

    // row+0x60 is the EasyDrive selection key. Both spatial keys (+0x68/+0x6C)
    // stay zero so the transition uses the transforms embedded in this row.
    // The no-spot sentinel (-1) is written to the HSM context at transition start.
    // The vehicle ID remains zero until EasyDrive actually publishes this key.
    buildCandidate(reinterpret_cast<void*>(row), 0, spawnParameter,
                   kAddonTestVehicleId, 0, 0,
                   transformA, transformB);

    uint32_t key = 0, vehicleId = 0, spatialKeyA = 0, spatialKeyB = 0;
    uint32_t spawnAfter = 0, transformMode = 0, state = 0;
    const bool rowReady =
        ReadU32(row + 0x60, key) &&
        ReadU32(row + 0x64, vehicleId) &&
        ReadU32(row + 0x68, spatialKeyA) &&
        ReadU32(row + 0x6C, spatialKeyB) &&
        ReadU32(row + 0x70, spawnAfter) &&
        ReadU32(row + 0x74, transformMode) &&
        ReadU32(row + 0x78, state) &&
        key == kAddonTestVehicleId && vehicleId == 0 &&
        spatialKeyA == 0 && spatialKeyB == 0 &&
        spawnAfter == spawnParameter && transformMode == 0xFFFFFFFFu &&
        state == 0;
    if (!rowReady ||
        !WriteU32Checked(object + 38480, candidateCount + 1)) {
        if (hit <= 16)
            LOGF("[addon][carswap-addon-candidate] result=SKIP hit=%u reason=row-validation row=%08X fields={key:%u,vehicle:%u,spatial:%u/%u,spawn:%08X,transform:%08X,state:%u}",
                 hit, static_cast<uint32_t>(row), key, vehicleId,
                 spatialKeyA, spatialKeyB, spawnAfter, transformMode, state);
        return;
    }

    g_addonCarSwapCandidateIndices[0].store(candidateIndex, std::memory_order_release);
    if (hit <= 16) {
        LOGF("[addon][carswap-addon-candidate] result=ADDED hit=%u hsm=%08X index=%d count=%u->%u nativeBase=%u row=%08X selection=%u vehicleDormant=1 spawn=%08X spatialKeys={0,0} transforms=pending-selection",
             hit, static_cast<uint32_t>(object), candidateIndex,
             candidateCount, candidateCount + 1, nativeCandidateBase,
             static_cast<uint32_t>(row), kAddonTestVehicleId,
             spawnParameter);
    }

    // The native HSM can rebuild its candidate table after EasyDrive publishes
    // the target. That rebuild replaces row 184, so the earlier target-set hook
    // may have armed a row that no longer exists. Re-arm the newly appended row
    // when the ADDON target is already active.
    uint32_t targetKey = 0, targetKeyMirror = 0;
    ReadCarSwapRuntimeGlobals(targetKey, targetKeyMirror);
    if (targetKey == kAddonTestVehicleId &&
        targetKeyMirror == kAddonTestVehicleId) {
        ArmAddonCarSwapCandidate(targetKey);

        uint32_t armedVehicleId = 0;
        uint32_t transformPosition0 = 0, transformOrientation0 = 0;
        ReadU32(row + 0x64, armedVehicleId);
        ReadU32(row + 0x40, transformPosition0);
        ReadU32(row + 0x50, transformOrientation0);
        LOGF("[addon][carswap-addon-candidate] action=rearm-after-build index=%d target={%08X,%08X} row={vehicle:%u,position0:%08X,orientation0:%08X}",
             candidateIndex, targetKey, targetKeyMirror, armedVehicleId,
             transformPosition0, transformOrientation0);
    }
}

void ArmAddonCarSwapCandidate(uint32_t targetKey)
{
    const uintptr_t hsmObject =
        g_addonCarSwapHsmObject.load(std::memory_order_acquire);
    const int32_t candidateIndex =
        g_addonCarSwapCandidateIndices[0].load(std::memory_order_acquire);
    if (!hsmObject || candidateIndex < 0 || candidateIndex >= 240)
        return;

    const uintptr_t row = hsmObject + 80u +
        static_cast<uintptr_t>(candidateIndex) * 160u;
    if (targetKey != kAddonTestVehicleId) {
        WriteU32Checked(row + 0x64, 0);
        return;
    }

    alignas(16) uint32_t transformA[4]{};
    alignas(16) uint32_t transformB[4]{};
    if (!CaptureAddonPlayerTransforms(hsmObject, transformA, transformB)) {
        WriteU32Checked(row + 0x64, 0);
        LOGF("[addon][carswap-addon-candidate] action=arm result=SKIP reason=player-transform key=%u index=%d",
             targetKey, candidateIndex);
        return;
    }

    const bool positionWritten =
        WriteMemoryChecked(row + 0x40, transformA, sizeof(transformA));
    const bool orientationWritten =
        WriteMemoryChecked(row + 0x50, transformB, sizeof(transformB));
    const bool vehicleWritten =
        positionWritten && orientationWritten &&
        WriteU32Checked(row + 0x64, kAddonTestVehicleId);
    if (!vehicleWritten) {
        WriteU32Checked(row + 0x64, 0);
        LOGF("[addon][carswap-addon-candidate] action=arm result=SKIP reason=row-write index=%d writes={%u,%u}",
             candidateIndex, positionWritten ? 1u : 0u,
             orientationWritten ? 1u : 0u);
        return;
    }

    LOGF("[addon][carswap-addon-candidate] action=arm result=READY vehicle=%u index=%d transform=player",
         kAddonTestVehicleId, candidateIndex);
}

int __fastcall HookedCarSwapCandidateTableBuild(void* self, void* edx)
{
    const int result = g_carSwapCandidateTableBuild
        ? g_carSwapCandidateTableBuild(self) : 0;
    AppendAddonCarSwapCandidate(self);
    return result;
}

int __fastcall HookedCarSwapTransitionBegin(void* self, void* edx)
{
    const int result = g_carSwapTransitionBegin
        ? g_carSwapTransitionBegin(self) : 0;

    const uintptr_t hsmObject =
        g_addonCarSwapHsmObject.load(std::memory_order_acquire);
    const int32_t candidateIndex =
        g_addonCarSwapCandidateIndices[0].load(std::memory_order_acquire);
    if (hsmObject == reinterpret_cast<uintptr_t>(self) &&
        candidateIndex >= 0 && candidateIndex < 240) {
        uint32_t selectedIndex = 0xFFFFFFFFu;
        if (ReadU32(hsmObject + 38536, selectedIndex) &&
            selectedIndex == static_cast<uint32_t>(candidateIndex)) {
            // The selection branch temporarily copies row+0x68 (zero) here.
            // Keep both spatial keys at zero in the candidate so phase 3 uses
            // the embedded transforms, then set the separate HSM no-spot sentinel.
            if (WriteU32Checked(hsmObject + 38584, 0xFFFFFFFFu)) {
                LOGF("[addon][carswap-addon-candidate] action=transition-begin index=%d rowSpatialKeys={0,0} hsmSpotKey=-1",
                     candidateIndex);
            }
        }
    }
    return result;
}

void __fastcall HookedCarSwapCandidateCleanup(void* self, void* edx,
                                             int candidateIndex)
{
    const uintptr_t hsmObject =
        g_addonCarSwapHsmObject.load(std::memory_order_acquire);
    const int32_t syntheticIndex =
        g_addonCarSwapCandidateIndices[0].load(std::memory_order_acquire);
    if (hsmObject == reinterpret_cast<uintptr_t>(self) &&
        candidateIndex == syntheticIndex && syntheticIndex >= 0) {
        const uint32_t hit =
            g_carSwapCandidateCleanupHits.fetch_add(1, std::memory_order_relaxed) + 1;
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        const uintptr_t row = object + 80u +
            static_cast<uintptr_t>(syntheticIndex) * 160u;
        uint32_t rowState = 0;

        // Native sub_7596B0 first runs sub_758B00 when row+0x78 == 3.
        // Preserve that active-state release for our row, but skip the rest
        // of sub_7596B0 because it indexes the native Jack Spot descriptor
        // catalogue using candidateIndex.
        if (ReadU32(row + 0x78, rowState) && rowState == 3) {
            uint32_t context32 = 0, stateOwner32 = 0, gameState32 = 0;
            const bool gameStateReady =
                ReadU32(object + 0x18, context32) && context32 &&
                ReadU32(static_cast<uintptr_t>(context32) + 0x28, stateOwner32) &&
                stateOwner32 &&
                ReadU32(static_cast<uintptr_t>(stateOwner32) + 0x04, gameState32) &&
                gameState32;
            const uintptr_t imageBase =
                reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            if (gameStateReady && imageBase &&
                ReadableRange(imageBase + 0x00358B00, 0x20)) {
                using ActiveRowCleanupFn =
                    int (__thiscall*)(void* candidateRow, void* gameState);
                auto cleanupActiveRow = reinterpret_cast<ActiveRowCleanupFn>(
                    imageBase + 0x00358B00); // sub_758B00
                cleanupActiveRow(reinterpret_cast<void*>(row),
                                 reinterpret_cast<void*>(static_cast<uintptr_t>(gameState32)));
                if (hit <= 16)
                    LOGF("[addon][carswap-addon-candidate] action=release-active-row index=%d state=3 row=%08X",
                         candidateIndex, static_cast<uint32_t>(row));
            } else if (hit <= 16) {
                LOGF("[addon][carswap-addon-candidate] action=release-active-row result=SKIP index=%d reason=game-state",
                     candidateIndex);
            }
        } else if (hit <= 16) {
            LOGF("[addon][carswap-addon-candidate] action=skip-native-descriptor-cleanup index=%d state=%u",
                 candidateIndex, rowState);
        }
        return;
    }

    if (g_carSwapCandidateCleanup)
        g_carSwapCandidateCleanup(self, candidateIndex);
}

bool __fastcall HookedCarSwapUsedSpotBefore(void* self, void* edx,
                                            void* spotRecord)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t targetKey = 0, targetMirror = 0;
    ReadCarSwapRuntimeGlobals(targetKey, targetMirror);
    if (!spotRecord) {
        const uint32_t hit =
            g_carSwapUsedSpotBeforeNullHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 64)
            LOGF("[addon][carswap-used-spot-before] phase=null hit=%u self=%08X target={%08X,%08X} result=FALSE caller=%08X",
                 hit, static_cast<uint32_t>(object), targetKey, targetMirror,
                 static_cast<uint32_t>(caller));
        return false;
    }

    const uintptr_t record = reinterpret_cast<uintptr_t>(spotRecord);
    uint32_t words[4]{};
    const bool recordReadable = ReadableRange(record, sizeof(words));
    if (recordReadable) {
        for (uint32_t i = 0; i < 4; ++i)
            ReadU32(record + i * sizeof(uint32_t), words[i]);
    }
    const uint32_t hit =
        g_carSwapUsedSpotBeforeTraceHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][carswap-used-spot-before] phase=before hit=%u self=%08X record=%08X readable=%u words={%08X,%08X,%08X,%08X} target={%08X,%08X} caller=%08X",
             hit, static_cast<uint32_t>(object), static_cast<uint32_t>(record),
             recordReadable ? 1u : 0u, words[0], words[1], words[2], words[3],
             targetKey, targetMirror, static_cast<uint32_t>(caller));
    }

    const bool result = g_carSwapUsedSpotBefore
        ? g_carSwapUsedSpotBefore(self, spotRecord) : false;
    if (hit <= 128) {
        uint32_t targetAfter = 0, mirrorAfter = 0;
        ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
        LOGF("[addon][carswap-used-spot-before] phase=after hit=%u result=%u target={%08X,%08X}",
             hit, result ? 1u : 0u, targetAfter, mirrorAfter);
    }
    return result;
}

void __fastcall HookedEasyDriveSetDestination(void* self, void* edx, int argument)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t selectedChild = 0;
    uint32_t spatialKey = 0;
    if (ReadU32(object + 216, selectedChild) && selectedChild &&
        ReadU32(static_cast<uintptr_t>(selectedChild) + 0x04, spatialKey) &&
        spatialKey == 0xFFFFFFFFu) {
        const uint32_t hit =
            g_easyDriveSetDestinationBlockedHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 16)
            LOGF("[addon][easy-drive-no-spot-child] SET DESTINATION blocked hit=%u child=%08X spatialKey=-1",
                 hit, selectedChild);
        return;
    }

    if (g_easyDriveSetDestination)
        g_easyDriveSetDestination(self, argument);
}

int __cdecl HookedCarSwapTargetSet(int targetKey)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t beforeKey = 0, beforeMirror = 0;
    ReadCarSwapRuntimeGlobals(beforeKey, beforeMirror);
    const int result = g_carSwapTargetSet ? g_carSwapTargetSet(targetKey) : targetKey;
    ArmAddonCarSwapCandidate(static_cast<uint32_t>(targetKey));
    uint32_t afterKey = 0, afterMirror = 0;
    ReadCarSwapRuntimeGlobals(afterKey, afterMirror);
    const uint32_t hit =
        g_carSwapTargetSetHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 256) {
        LOGF("[addon][carswap-target-set] hit=%u input=%08X before={key:%08X,mirror:%08X} after={key:%08X,mirror:%08X} result=%08X caller=%08X",
             hit, static_cast<uint32_t>(targetKey), beforeKey, beforeMirror,
             afterKey, afterMirror, static_cast<uint32_t>(result),
             static_cast<uint32_t>(caller));
    }
    return result;
}

// sub_742400 compares the selected target key with candidate fields +0x60/+0x68
// and checks the candidate vehicle at +0x64. Log only candidates matching the
// active target so ordinary per-frame candidate scans remain quiet.
int __fastcall HookedCarSwapCandidateEligibility(void* self, void* edx, int gameState)
{
    uint32_t targetKey = 0, targetMirror = 0;
    ReadCarSwapRuntimeGlobals(targetKey, targetMirror);
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    uint32_t keyA = 0, candidateVehicleId = 0, keyB = 0;
    ReadU32(object + 0x60, keyA);
    ReadU32(object + 0x64, candidateVehicleId);
    ReadU32(object + 0x68, keyB);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_carSwapCandidateEligibility
        ? g_carSwapCandidateEligibility(self, gameState) : 0;
    if (targetKey && (keyA == targetKey || keyB == targetKey)) {
        uint8_t eligibleByte = 0xFF;
        ReadU8(object + 0x98, eligibleByte);
        const uint32_t hit =
            g_carSwapCandidateEligibilityHits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= 256) {
            LOGF("[addon][carswap-candidate] hit=%u self=%08X gameState=%08X caller=%08X target={key:%08X,mirror:%08X} candidate={key60:%08X,vehicleId:%u,key68:%08X} result=%d eligibleByte98=%02X",
                 hit, static_cast<uint32_t>(object), static_cast<uint32_t>(gameState),
                 static_cast<uint32_t>(caller), targetKey, targetMirror,
                 keyA, candidateVehicleId, keyB, result, eligibleByte);
        }
    }
    return result;
}

// sub_73B440 initializes a 160-byte candidate row. Its nearby-spot caller
// deliberately supplies a zero spatial key and embeds both transforms.
int __fastcall HookedCarSwapCandidateBuild(
    void* self, void* edx, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, const void* transformA, const void* transformB)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const int result = g_carSwapCandidateBuild
        ? g_carSwapCandidateBuild(self, a2, a3, a4, a5, a6, transformA, transformB) : 0;
    const uint32_t hit =
        g_carSwapCandidateBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 32) {
        const uintptr_t row = reinterpret_cast<uintptr_t>(self);
        uint32_t keyA = 0, vehicleId = 0, keyB = 0, field6C = 0, field70 = 0;
        uint32_t transform[8]{};
        ReadU32(row + 0x60, keyA);
        ReadU32(row + 0x64, vehicleId);
        ReadU32(row + 0x68, keyB);
        ReadU32(row + 0x6C, field6C);
        ReadU32(row + 0x70, field70);
        for (uint32_t i = 0; i < 8; ++i)
            ReadU32(row + 0x40u + i * 4u, transform[i]);
        LOGF("[addon][carswap-candidate-build] hit=%u row=%08X caller=%08X args={%08X,%08X,%08X,%08X,%08X} keys={%08X,%u,%08X,%08X,%08X} transforms={%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X} result=%d",
             hit, static_cast<uint32_t>(row), static_cast<uint32_t>(caller),
             a2, a3, a4, a5, a6, keyA, vehicleId, keyB, field6C, field70,
             transform[0], transform[1], transform[2], transform[3],
             transform[4], transform[5], transform[6], transform[7], result);
    }
    return result;
}

// The two hot-path probes below deliberately avoid ReadableRange/VirtualQuery,
// per-call formatting, and disk I/O. They only increment counters in memory.
void MaybeLogCarSwapCallRate()
{
    const DWORD now = GetTickCount();
    uint32_t windowStart = g_carSwapRateWindowStartMs.load(std::memory_order_relaxed);
    if (!windowStart) {
        g_carSwapRateWindowStartMs.compare_exchange_strong(
            windowStart, now, std::memory_order_relaxed);
        return;
    }

    const DWORD elapsed = now - windowStart; // unsigned arithmetic handles GetTickCount wraparound
    if (elapsed < 1000u)
        return;

    if (!g_carSwapRateWindowStartMs.compare_exchange_strong(
            windowStart, now, std::memory_order_relaxed))
        return;

    const uint32_t lookupCalls =
        g_carSwapRateJackspotLookupCalls.exchange(0, std::memory_order_relaxed);
    const uint32_t sentinelCalls =
        g_carSwapRateJackspotSentinelCalls.exchange(0, std::memory_order_relaxed);
    const uint32_t candidateCalls =
        g_carSwapRateCandidateUpdateCalls.exchange(0, std::memory_order_relaxed);

    const unsigned long long lookupRate =
        (static_cast<unsigned long long>(lookupCalls) * 1000ull) / elapsed;
    const unsigned long long sentinelRate =
        (static_cast<unsigned long long>(sentinelCalls) * 1000ull) / elapsed;
    const unsigned long long candidateRate =
        (static_cast<unsigned long long>(candidateCalls) * 1000ull) / elapsed;

    LOGF("[addon][carswap-call-rate] interval_ms=%lu lookup={calls:%lu,per_sec:%llu} sentinel_0_or_minus1={calls:%lu,per_sec:%llu} candidate_update={calls:%lu,per_sec:%llu}",
         static_cast<unsigned long>(elapsed),
         static_cast<unsigned long>(lookupCalls), lookupRate,
         static_cast<unsigned long>(sentinelCalls), sentinelRate,
         static_cast<unsigned long>(candidateCalls), candidateRate);
}

void* __fastcall HookedCarSwapJackspotLookup(void* self, void* edx, int key)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t hit =
        g_carSwapJackspotLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t targetKey = 0, targetMirror = 0;
    ReadCarSwapRuntimeGlobals(targetKey, targetMirror);
    const bool addonTarget =
        IsAddonVehicleId(targetKey) || IsAddonVehicleId(targetMirror);
    const uint32_t addonHit = addonTarget
        ? g_carSwapJackspotLookupAddonTraceHits.fetch_add(
              1, std::memory_order_relaxed) + 1
        : 0;
    // Keep a small vanilla baseline, but reserve a separate bounded budget for
    // calls made while an ADDON is the active CarSwap target. The original
    // global-only cap hid every lookup after the first 128 startup queries.
    const bool traceThisCall = hit <= 32 || (addonTarget && addonHit <= 128);
    if (traceThisCall) {
        LOGF("[addon][carswap-jackspot-map] phase=before hit=%u addonHit=%u addonTarget=%u self=%08X key=%08X target={%08X,%08X} caller=%08X",
             hit, addonHit, addonTarget ? 1u : 0u,
             static_cast<uint32_t>(object), static_cast<uint32_t>(key),
             targetKey, targetMirror, static_cast<uint32_t>(caller));
    }

    void* result = g_carSwapJackspotLookup
        ? g_carSwapJackspotLookup(self, key) : nullptr;
    g_carSwapRateJackspotLookupCalls.fetch_add(1, std::memory_order_relaxed);
    if (key == 0 || key == -1)
        g_carSwapRateJackspotSentinelCalls.fetch_add(1, std::memory_order_relaxed);
    MaybeLogCarSwapCallRate();

    if (traceThisCall) {
        const uintptr_t record = reinterpret_cast<uintptr_t>(result);
        uint32_t words[4]{};
        const bool recordReadable = record && ReadableRange(record, sizeof(words));
        if (recordReadable) {
            for (uint32_t i = 0; i < 4; ++i)
                ReadU32(record + i * sizeof(uint32_t), words[i]);
        }
        uint32_t targetAfter = 0, mirrorAfter = 0;
        ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
        LOGF("[addon][carswap-jackspot-map] phase=after hit=%u addonHit=%u key=%08X result=%08X readable=%u words={%08X,%08X,%08X,%08X} target={%08X,%08X}",
             hit, addonHit, static_cast<uint32_t>(key), static_cast<uint32_t>(record),
             recordReadable ? 1u : 0u, words[0], words[1], words[2], words[3],
             targetAfter, mirrorAfter);
    }
    return result;
}

char __fastcall HookedCarSwapCandidateUpdate(void* self, void* edx, void* gameState)
{
    const char result = g_carSwapCandidateUpdate
        ? g_carSwapCandidateUpdate(self, gameState) : 0;
    g_carSwapRateCandidateUpdateCalls.fetch_add(1, std::memory_order_relaxed);
    MaybeLogCarSwapCallRate();
    return result;
}

// HSM property callback for IsSwapSpotFound receives key+1. Keep both forms
// in the trace and preserve its native return value.
char __fastcall HookedCarSwapIsJackspotFound(void* self, void* edx, int keyPlusOne)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uint32_t normalizedKey = static_cast<uint32_t>(keyPlusOne) - 1u;
    const uint32_t hit =
        g_carSwapIsJackspotFoundHits.fetch_add(1, std::memory_order_relaxed) + 1;
    bool logThisKey = false;
    if (normalizedKey != 0) {
        for (auto& slot : g_carSwapIsJackspotFoundLoggedKeys) {
            uint32_t existing = slot.load(std::memory_order_relaxed);
            if (existing == normalizedKey)
                break;
            if (existing == 0 &&
                slot.compare_exchange_strong(existing, normalizedKey,
                                             std::memory_order_relaxed)) {
                logThisKey = true;
                break;
            }
        }
    }
    uint32_t targetBefore = 0, mirrorBefore = 0;
    ReadCarSwapRuntimeGlobals(targetBefore, mirrorBefore);
    const bool addonTarget =
        IsAddonVehicleId(targetBefore) || IsAddonVehicleId(mirrorBefore);
    const uint32_t addonHit = addonTarget
        ? g_carSwapIsJackspotFoundAddonTraceHits.fetch_add(
              1, std::memory_order_relaxed) + 1
        : 0;
    // A native lookup may have consumed this key during startup, so the
    // key-deduplication alone cannot reveal the later ADDON-specific result.
    const bool traceThisCall =
        logThisKey || (addonTarget && addonHit <= 128);
    if (traceThisCall) {
        LOGF("[addon][carswap-is-swap-spot-found] phase=before hit=%u addonHit=%u self=%08X keyPlusOne=%08X normalizedKey=%08X target={%08X,%08X} caller=%08X",
             hit, addonHit, static_cast<uint32_t>(object),
             static_cast<uint32_t>(keyPlusOne), normalizedKey,
             targetBefore, mirrorBefore, static_cast<uint32_t>(caller));
    }

    const char result = g_carSwapIsJackspotFound
        ? g_carSwapIsJackspotFound(self, keyPlusOne) : 0;
    if (traceThisCall) {
        uint32_t targetAfter = 0, mirrorAfter = 0;
        ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
        LOGF("[addon][carswap-is-swap-spot-found] phase=after hit=%u addonHit=%u normalizedKey=%08X result=%u target={%08X,%08X}",
             hit, addonHit, normalizedKey,
             static_cast<unsigned>(static_cast<uint8_t>(result)),
             targetAfter, mirrorAfter);
    }
    return result;
}

// This HSM state invokes GetJackspotData on the Jackspots component. The
// request key lives at state+0x10; capture the state before/after the query.
char __fastcall HookedCarSwapJackspotDataLookup(void* self, void* edx)
{
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t stateValueBefore = 0, jackspotId = 0;
    ReadU32(object + 0x0C, stateValueBefore);
    ReadU32(object + 0x10, jackspotId);
    const uint32_t hit =
        g_carSwapJackspotDataLookupHits.fetch_add(1, std::memory_order_relaxed) + 1;
    uint32_t targetBefore = 0, mirrorBefore = 0;
    ReadCarSwapRuntimeGlobals(targetBefore, mirrorBefore);
    if (hit <= 256) {
        LOGF("[addon][carswap-jackspot-data] phase=before hit=%u self=%08X requestId=%08X state12=%08X target={%08X,%08X} caller=%08X",
             hit, static_cast<uint32_t>(object), jackspotId, stateValueBefore,
             targetBefore, mirrorBefore, static_cast<uint32_t>(caller));
    }

    const char result = g_carSwapJackspotDataLookup
        ? g_carSwapJackspotDataLookup(self) : 0;
    uint32_t stateValueAfter = 0;
    ReadU32(object + 0x0C, stateValueAfter);
    uint32_t targetAfter = 0, mirrorAfter = 0;
    ReadCarSwapRuntimeGlobals(targetAfter, mirrorAfter);
    if (hit <= 256) {
        LOGF("[addon][carswap-jackspot-data] phase=after hit=%u requestId=%08X state12={before:%08X,after:%08X} result=%u target={%08X,%08X}",
             hit, jackspotId, stateValueBefore, stateValueAfter,
             static_cast<unsigned>(static_cast<uint8_t>(result)),
             targetAfter, mirrorAfter);
    }
    return result;
}

char __fastcall HookedEasyDriveModelStateInit(void* self, void* edx, int vehicleId)
{
    if (!g_easyDriveModelStateInit) return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveModelStateInit(self, vehicleId);
    const char result = g_easyDriveModelStateInit(self, vehicleId);
    if (static_cast<uint32_t>(vehicleId)!=kAddonTestVehicleId &&
        static_cast<uint32_t>(vehicleId)!=kDonorVehicleId) return result;
    const uintptr_t obj = reinterpret_cast<uintptr_t>(self);
    uint32_t parent=0, stored=0, a=0, b=0, c0=0;
    ReadU32(obj+0x04,parent); ReadU32(obj+9011u*4u,stored);
    ReadU32(obj+9187u*4u,a); ReadU32(obj+9188u*4u,b); ReadU32(obj+9192u*4u,c0);
    const uint32_t hit=g_easyDriveModelStateInitHits.fetch_add(1,std::memory_order_relaxed)+1;
    LOGF("[addon][easy-drive-model-state-init] hit=%u self=%08X parent=%08X requestedVehicle=%u storedVehicle=%u state={a:%08X,b:%08X,c:%08X} result=%u",
         hit,static_cast<uint32_t>(obj),parent,static_cast<uint32_t>(vehicleId),stored,a,b,c0,
         static_cast<unsigned>(static_cast<uint8_t>(result)));
    return result;
}

char __fastcall HookedEasyDriveModelStateResolve(void* self, void* edx, int vehicleId)
{
    if (!g_easyDriveModelStateResolve) return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveModelStateResolve(self, vehicleId);
    const char result=g_easyDriveModelStateResolve(self,vehicleId);
    if (static_cast<uint32_t>(vehicleId)!=kAddonTestVehicleId &&
        static_cast<uint32_t>(vehicleId)!=kDonorVehicleId) return result;
    uint32_t stored=0; ReadU32(reinterpret_cast<uintptr_t>(self)+9011u*4u,stored);
    const uint32_t hit=g_easyDriveModelStateResolveHits.fetch_add(1,std::memory_order_relaxed)+1;
    LOGF("[addon][easy-drive-model-state-resolve] hit=%u self=%08X requestedVehicle=%u storedVehicle=%u result=%u",
         hit,static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
         static_cast<uint32_t>(vehicleId),stored,
         static_cast<unsigned>(static_cast<uint8_t>(result)));
    return result;
}

int __fastcall HookedEasyDriveResourceRecordFind(
    void* self, void* edx, int vehicleId, int resourceId, uint32_t* outSlot, int* outGroup)
{
    if (!g_easyDriveResourceRecordFind) return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveResourceRecordFind(self, vehicleId, resourceId, outSlot, outGroup);
    const int result=g_easyDriveResourceRecordFind(self,vehicleId,resourceId,outSlot,outGroup);
    if (static_cast<uint32_t>(vehicleId)!=kAddonTestVehicleId &&
        static_cast<uint32_t>(vehicleId)!=kDonorVehicleId) return result;
    uint32_t slot=UINT32_MAX,group=UINT32_MAX;
    const bool slotRead=outSlot && ReadU32(reinterpret_cast<uintptr_t>(outSlot),slot);
    const bool groupRead=outGroup && ReadU32(reinterpret_cast<uintptr_t>(outGroup),group);
    const uint32_t hit=g_easyDriveResourceRecordFindHits.fetch_add(1,std::memory_order_relaxed)+1;
    LOGF("[addon][easy-drive-resource-record-find] hit=%u self=%08X vehicleId=%u resourceId=%08X result=%08X outSlot={%u,read:%u} outGroup={%u,read:%u}",
         hit,static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
         static_cast<uint32_t>(vehicleId),static_cast<uint32_t>(resourceId),
         static_cast<uint32_t>(result),slot,slotRead?1u:0u,group,groupRead?1u:0u);
    return result;
}

unsigned int __fastcall HookedEasyDriveManufacturerListBuild(void* self, void* edx)
{
    if (!g_easyDriveManufacturerListBuild)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveManufacturerListBuild(self);

    const uint32_t hit =
        g_easyDriveManufacturerListBuildHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t maxAddress = std::numeric_limits<uintptr_t>::max();

    uint8_t forceOnlineMode = 0xFF;
    const bool modeReadable = ReadU8(object + 0xE0, forceOnlineMode);

    // sub_80E6F0 publishes the text resolver object here. EasyDrive's two
    // sort comparators call its vtable slot +4 with the stored string IDs.
    // This probe only records the object/vtable/method addresses; it never
    // calls the resolver or changes its state.
    constexpr uintptr_t kTextResolverGlobalAddress = 0x0117F0F4;
    uint32_t textResolverObject32 = 0;
    uint32_t textResolverVtable32 = 0;
    uint32_t textResolverLookupMethod32 = 0;
    const bool textResolverGlobalReadable =
        ReadU32(kTextResolverGlobalAddress, textResolverObject32);
    bool textResolverObjectReadable = false;
    bool textResolverVtableReadable = false;
    if (textResolverGlobalReadable && textResolverObject32 &&
        static_cast<uintptr_t>(textResolverObject32) <= maxAddress - 4) {
        const uintptr_t textResolverObject =
            static_cast<uintptr_t>(textResolverObject32);
        textResolverObjectReadable =
            ReadableRange(textResolverObject, sizeof(uint32_t)) &&
            ReadU32(textResolverObject, textResolverVtable32);
        if (textResolverObjectReadable && textResolverVtable32 &&
            static_cast<uintptr_t>(textResolverVtable32) <= maxAddress - 8) {
            const uintptr_t textResolverVtable =
                static_cast<uintptr_t>(textResolverVtable32);
            textResolverVtableReadable =
                ReadableRange(textResolverVtable + 4, sizeof(uint32_t)) &&
                ReadU32(textResolverVtable + 4, textResolverLookupMethod32);
        }
    }

    uint32_t manager32 = 0;
    ReadU32(object + 0xDC, manager32);

    uintptr_t resourceManager = 0;
    uintptr_t descriptorObject = 0;
    uintptr_t descriptorHeader = 0;
    uint32_t descriptorOffset = 0;
    uint32_t itemArray32 = 0;
    uint16_t sourceCount = 0;
    uint32_t addonSourceCount = 0;
    uint32_t donorSourceCount = 0;
    uint32_t addonSourceIndex = UINT32_MAX;
    uint32_t donorSourceIndex = UINT32_MAX;
    constexpr uint32_t kDonorSourceSampleCapacity = 3;
    uint32_t donorSourceIndices[kDonorSourceSampleCapacity]{
        UINT32_MAX, UINT32_MAX, UINT32_MAX
    };
    uint32_t donorSourceRecords[kDonorSourceSampleCapacity]{};
    uint32_t donorSourceWord03[kDonorSourceSampleCapacity]{};
    uint32_t donorSourceWord08[kDonorSourceSampleCapacity]{};
    uint32_t donorSourceWord10[kDonorSourceSampleCapacity]{};
    uint32_t donorSourceWord11[kDonorSourceSampleCapacity]{};
    bool donorSourceFieldsReadable[kDonorSourceSampleCapacity]{};
    uint32_t firstSourceVehicle = 0;
    uint32_t lastSourceVehicle = 0;
    bool sourceHeaderReadable = false;
    bool sourceItemsReadable = false;

    // In Solo mode sub_8130E0 enumerates the currently selected descriptor:
    // manager+0x14E40 -> descriptor manager; +0x41B0 -> descriptor object;
    // descriptorObject+0x28 -> resource header; +0x41B4 -> header offset.
    if (modeReadable && forceOnlineMode == 0 && manager32 &&
        static_cast<uintptr_t>(manager32) <= maxAddress - 0x14E40) {
        const uintptr_t manager = static_cast<uintptr_t>(manager32);
        if (ReadPointer(manager + 0x14E40, resourceManager) &&
            resourceManager <= maxAddress - 0x41B8 &&
            ReadPointer(resourceManager + 0x41B0, descriptorObject) &&
            ReadU32(resourceManager + 0x41B4, descriptorOffset) &&
            descriptorObject <= maxAddress - 0x2C &&
            ReadPointer(descriptorObject + 0x28, descriptorHeader) &&
            descriptorHeader <= maxAddress - 0x18 &&
            static_cast<uintptr_t>(descriptorOffset) <=
                maxAddress - descriptorHeader - 0x18) {
            const uintptr_t entryHeader =
                descriptorHeader + static_cast<uintptr_t>(descriptorOffset);
            sourceHeaderReadable =
                ReadU16(entryHeader + 0x14, sourceCount) &&
                ReadU32(entryHeader + 0x10, itemArray32);
        }
    }

    const uintptr_t itemArray = static_cast<uintptr_t>(itemArray32);
    if (sourceHeaderReadable && sourceCount <= 256) {
        sourceItemsReadable = sourceCount == 0 ||
            (itemArray && ReadableRange(itemArray,
                static_cast<size_t>(sourceCount) * sizeof(uint32_t)));
        const bool dumpSourceRecords =
            sourceItemsReadable && sourceCount != 0 &&
            !g_easyDriveSourceRecordDumped.exchange(true, std::memory_order_relaxed);
        // sub_742400 and sub_73B810 use these values for a special ONLINE
        // Jack Spot exception. This is not a generic Solo direct-swap sentinel.
        // Keep them as comparison probes only while scanning all 183 records.
        constexpr uint32_t kOnlineJackSpotKey = 0x00127EAE;
        constexpr uint32_t kOnlineJackSpotKeyOneBased = 0x00127EAF;
        uint32_t onlineKeyField03Count = 0;
        uint32_t onlineKeyField08Count = 0;
        uint32_t onlineKeyField10Count = 0;
        uint32_t onlineKeyField11Count = 0;
        uint32_t onlineOneBasedField03Count = 0;
        uint32_t onlineOneBasedField08Count = 0;
        uint32_t onlineOneBasedField10Count = 0;
        uint32_t onlineOneBasedField11Count = 0;
        uint32_t zeroSpatialKeyCount = 0;
        uint32_t invalidSpatialKeyCount = 0;

        uintptr_t sourceVehicleList = 0;
        const uintptr_t imageBase =
            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        if (imageBase && imageBase <= maxAddress - 0x43C224) {
            using VehicleListAccessorFn = uintptr_t (__cdecl*)();
            auto getVehicleList = reinterpret_cast<VehicleListAccessorFn>(
                imageBase + 0x0043C220); // sub_83C220
            sourceVehicleList = getVehicleList();
        }

        // Use the direct, already-used VehicleList lookup routine here rather
        // than the optional detour trampoline. The previous snapshot showed
        // that g_vehicleFindEntryById was unavailable in this run, leaving
        // every metadata field zero even though the direct lookup path works.
        using SpatialKeyResolveFn = void* (__cdecl*)(uint32_t);
        const VehicleFindEntryByIdFn findSourceVehicleEntry =
            imageBase && imageBase <= maxAddress - kVehicleFindEntryByIdRva
                ? reinterpret_cast<VehicleFindEntryByIdFn>(
                      imageBase + kVehicleFindEntryByIdRva)
                : nullptr;
        const SpatialKeyResolveFn resolveSourceSpatialKey =
            imageBase && imageBase <= maxAddress - kSpatialKeyResolveRva
                ? reinterpret_cast<SpatialKeyResolveFn>(
                      imageBase + kSpatialKeyResolveRva)
                : nullptr;
        uint32_t spatialProbeAttempted = 0;
        uint32_t spatialProbeResolved = 0;
        uint32_t spatialProbeMissing = 0;

        if (sourceItemsReadable && sourceCount) {
            for (uint32_t i = 0; i < sourceCount; ++i) {
                uint32_t item32 = 0;
                uint32_t vehicleId = 0;
                if (!ReadU32(itemArray + static_cast<uintptr_t>(i) * 4, item32) ||
                    !item32 || static_cast<uintptr_t>(item32) > maxAddress - 0x30)
                    continue;

                const uintptr_t sourceRecord = static_cast<uintptr_t>(item32);
                if (!ReadableRange(sourceRecord, 0x30))
                    continue;

                uint32_t field03 = 0;
                uint32_t field08 = 0;
                uint32_t field10 = 0;
                uint32_t field11 = 0;
                const bool sourceFieldsReadable =
                    ReadU32(sourceRecord + 0x0C, field03) &&
                    ReadU32(sourceRecord + 0x20, field08) &&
                    ReadU32(sourceRecord + 0x24, vehicleId) &&
                    ReadU32(sourceRecord + 0x28, field10) &&
                    ReadU32(sourceRecord + 0x2C, field11);
                if (!sourceFieldsReadable)
                    continue;

                if (i == 0)
                    firstSourceVehicle = vehicleId;
                if (i + 1 == sourceCount)
                    lastSourceVehicle = vehicleId;
                if (vehicleId == kAddonTestVehicleId) {
                    ++addonSourceCount;
                    if (addonSourceIndex == UINT32_MAX)
                        addonSourceIndex = i;
                }
                if (vehicleId == kDonorVehicleId) {
                    const uint32_t donorSample = donorSourceCount;
                    ++donorSourceCount;
                    if (donorSourceIndex == UINT32_MAX)
                        donorSourceIndex = i;

                    // A model row aggregates one 12-byte child for every source
                    // record with this vehicle ID. Keep the donor samples so
                    // the child array can be matched against the source records.
                    if (donorSample < kDonorSourceSampleCapacity) {
                        donorSourceIndices[donorSample] = i;
                        donorSourceRecords[donorSample] = item32;
                        donorSourceFieldsReadable[donorSample] = true;
                        donorSourceWord03[donorSample] = field03;
                        donorSourceWord08[donorSample] = field08;
                        donorSourceWord10[donorSample] = field10;
                        donorSourceWord11[donorSample] = field11;
                    }
                }

                if (field03 == kOnlineJackSpotKey)
                    ++onlineKeyField03Count;
                if (field08 == kOnlineJackSpotKey)
                    ++onlineKeyField08Count;
                if (field10 == kOnlineJackSpotKey)
                    ++onlineKeyField10Count;
                if (field11 == kOnlineJackSpotKey)
                    ++onlineKeyField11Count;
                if (field03 == kOnlineJackSpotKeyOneBased)
                    ++onlineOneBasedField03Count;
                if (field08 == kOnlineJackSpotKeyOneBased)
                    ++onlineOneBasedField08Count;
                if (field10 == kOnlineJackSpotKeyOneBased)
                    ++onlineOneBasedField10Count;
                if (field11 == kOnlineJackSpotKeyOneBased)
                    ++onlineOneBasedField11Count;
                if (field10 == 0)
                    ++zeroSpatialKeyCount;
                if (field10 == 0xFFFFFFFFu)
                    ++invalidSpatialKeyCount;

                if (dumpSourceRecords) {
                    uintptr_t spatialRecord = 0;
                    if (resolveSourceSpatialKey) {
                        ++spatialProbeAttempted;
                        spatialRecord = reinterpret_cast<uintptr_t>(
                            resolveSourceSpatialKey(field10));
                        if (spatialRecord)
                            ++spatialProbeResolved;
                        else
                            ++spatialProbeMissing;
                    }

                    uint32_t modelString = 0;
                    uint32_t manufacturerId = 0;
                    uint32_t descriptionString = 0;
                    uint32_t lookupKey = 0;
                    uint32_t vehicleFlags = 0;
                    uint32_t vehicleEntry32 = 0;
                    void* vehicleEntry = sourceVehicleList && findSourceVehicleEntry
                        ? findSourceVehicleEntry(
                              reinterpret_cast<void*>(sourceVehicleList), vehicleId)
                        : nullptr;
                    if (vehicleEntry) {
                        const uintptr_t entry =
                            reinterpret_cast<uintptr_t>(vehicleEntry);
                        if (ReadableRange(entry, 0x68)) {
                            vehicleEntry32 = static_cast<uint32_t>(entry);
                            ReadU32(entry + 0x0C, descriptionString);
                            ReadU32(entry + 0x10, modelString);
                            ReadU32(entry + 0x14, manufacturerId);
                            ReadU32(entry + 0x2C, lookupKey);
                            ReadU32(entry + 0x64, vehicleFlags);
                        }
                    }

                    // sub_8130E0 copies each source into a 12-byte EasyDrive
                    // child as {record[8], record[10], record[3]}:
                    // child[0] is matched by SelectLocation/JackIt,
                    // child[1] is passed to the spatial resolver by SetWaypointToJackspot,
                    // child[2] remains logged for identifying its display/metadata role.
                    LOGF("[addon][easy-drive-source-record] index=%u record=%08X vehicleId=%u entry=%08X modelTextId=%u manufacturerId=%08X descriptionTextId=%u vehicleLookupKey=%08X flags=%08X child={selectKey:%08X,spatialKey:%08X,third:%08X} spatialProbe={available:%u,record:%08X,found:%u} onlineKey={03:%u,08:%u,10:%u,11:%u} onlineOneBased={03:%u,08:%u,10:%u,11:%u}",
                         i, item32, vehicleId, vehicleEntry32, modelString,
                         manufacturerId, descriptionString, lookupKey, vehicleFlags,
                         field08, field10, field03,
                         resolveSourceSpatialKey ? 1u : 0u,
                         static_cast<uint32_t>(spatialRecord),
                         spatialRecord ? 1u : 0u,
                         field03 == kOnlineJackSpotKey ? 1u : 0u,
                         field08 == kOnlineJackSpotKey ? 1u : 0u,
                         field10 == kOnlineJackSpotKey ? 1u : 0u,
                         field11 == kOnlineJackSpotKey ? 1u : 0u,
                         field03 == kOnlineJackSpotKeyOneBased ? 1u : 0u,
                         field08 == kOnlineJackSpotKeyOneBased ? 1u : 0u,
                         field10 == kOnlineJackSpotKeyOneBased ? 1u : 0u,
                         field11 == kOnlineJackSpotKeyOneBased ? 1u : 0u);
                }
            }

            if (dumpSourceRecords) {
                LOGF("[addon][easy-drive-source-record-summary] sourceCount=%u vehicleList=%08X entryLookupAvailable=%u spatialResolverAvailable=%u spatialProbe={attempted:%u,resolved:%u,missing:%u} zeroSpatialKeys=%u invalidSpatialKeys=%u onlineKey={field03:%u,field08:%u,field10:%u,field11:%u} onlineOneBased={field03:%u,field08:%u,field10:%u,field11:%u}",
                     sourceCount, static_cast<uint32_t>(sourceVehicleList),
                     findSourceVehicleEntry ? 1u : 0u,
                     resolveSourceSpatialKey ? 1u : 0u,
                     spatialProbeAttempted, spatialProbeResolved, spatialProbeMissing,
                     zeroSpatialKeyCount, invalidSpatialKeyCount,
                     onlineKeyField03Count, onlineKeyField08Count,
                     onlineKeyField10Count, onlineKeyField11Count,
                     onlineOneBasedField03Count, onlineOneBasedField08Count,
                     onlineOneBasedField10Count, onlineOneBasedField11Count);
            }
        }
    }

    if (hit <= 64) {
        LOGF("[addon][easy-drive-manufacturers] phase=before hit=%u self=%p modeReadable=%u forceOnlineMode=%u manager=%08X resourceManager=%08X descriptor=%08X header=%08X offset=%08X sourceReadable=%u sourceCount=%u itemArray=%08X firstVehicle=%u lastVehicle=%u addonCount=%u addonIndex=%u donorCount=%u donorIndex=%u",
             hit, self, modeReadable ? 1u : 0u,
             static_cast<unsigned>(forceOnlineMode), manager32,
             static_cast<uint32_t>(resourceManager),
             static_cast<uint32_t>(descriptorObject),
             static_cast<uint32_t>(descriptorHeader), descriptorOffset,
             sourceItemsReadable ? 1u : 0u, sourceCount, itemArray32,
             firstSourceVehicle, lastSourceVehicle, addonSourceCount,
             addonSourceIndex, donorSourceCount, donorSourceIndex);
    }

    const unsigned int result = g_easyDriveManufacturerListBuild(self);

    uint16_t manufacturerCount = 0;
    uint16_t manufacturerCapacity = 0;
    uint32_t manufacturerArray32 = 0;
    const bool outputHeaderReadable =
        ReadU16(object + 0xC0, manufacturerCount) &&
        ReadU16(object + 0xC2, manufacturerCapacity) &&
        ReadU32(object + 0xC8, manufacturerArray32);
    const uintptr_t manufacturerArray =
        static_cast<uintptr_t>(manufacturerArray32);

    bool outputArrayReadable = false;
    uint32_t donorManufacturerIndex = UINT32_MAX;
    uint32_t donorModelIndex = UINT32_MAX;
    uint32_t donorMakerWords[6]{};
    uint32_t donorModelWords[14]{};
    uint16_t donorChildCount = 0;
    uint16_t donorChildCapacity = 0;
    uint32_t donorChildArray32 = 0;
    uint32_t donorChildWords[9]{};
    uint32_t addonManufacturerIndex = UINT32_MAX;
    uint32_t addonManufacturerNameString = 0;
    uint16_t addonManufacturerModelCount = 0;
    uint32_t addonManufacturerModels = 0;
    uint32_t addonModelIndex = UINT32_MAX;
    uint32_t addonCarManufacturerIndex = UINT32_MAX;
    uint32_t addonCarManufacturerId = 0;

    // Native manufacturer rows are 24 bytes; each nested model row is 56 bytes.
    // The test vehicle ID is stored at model-row +0x28 in both native builders.
    if (outputHeaderReadable && manufacturerCount <= 128 &&
        (manufacturerCount == 0 ||
         (manufacturerArray && ReadableRange(manufacturerArray,
             static_cast<size_t>(manufacturerCount) * 24)))) {
        outputArrayReadable = true;
        for (uint32_t i = 0; i < manufacturerCount; ++i) {
            const uintptr_t makerRow = manufacturerArray +
                                       static_cast<uintptr_t>(i) * 24;
            uint32_t manufacturerId = 0;
            uint16_t modelCount = 0;
            uint32_t modelArray32 = 0;
            if (!ReadU32(makerRow + 0x10, manufacturerId) ||
                !ReadU16(makerRow, modelCount) ||
                !ReadU32(makerRow + 0x08, modelArray32))
                continue;

            if (manufacturerId == kAddonTestManufacturerId) {
                addonManufacturerIndex = i;
                ReadU32(makerRow + 0x14, addonManufacturerNameString);
                addonManufacturerModelCount = modelCount;
                addonManufacturerModels = modelArray32;
            }

            const uintptr_t modelArray = static_cast<uintptr_t>(modelArray32);
            if (!modelCount || modelCount > 256 || !modelArray ||
                !ReadableRange(modelArray,
                    static_cast<size_t>(modelCount) * 56))
                continue;

            for (uint32_t j = 0; j < modelCount; ++j) {
                uint32_t modelVehicleId = 0;
                const uintptr_t modelRow = modelArray +
                                           static_cast<uintptr_t>(j) * 56;
                if (ReadU32(modelRow + 0x28, modelVehicleId)) {
                    if (modelVehicleId == kAddonTestVehicleId) {
                        addonModelIndex = j;
                        addonCarManufacturerIndex = i;
                        addonCarManufacturerId = manufacturerId;
                    }
                    if (modelVehicleId == kDonorVehicleId &&
                        donorModelIndex == UINT32_MAX) {
                        donorManufacturerIndex = i;
                        donorModelIndex = j;
                        for (uint32_t word = 0; word < 6; ++word)
                            ReadU32(makerRow + word * 4, donorMakerWords[word]);
                        for (uint32_t word = 0; word < 14; ++word)
                            ReadU32(modelRow + word * 4, donorModelWords[word]);
                        ReadU16(modelRow + 0x10, donorChildCount);
                        ReadU16(modelRow + 0x12, donorChildCapacity);
                        ReadU32(modelRow + 0x18, donorChildArray32);
                        const uintptr_t childArray =
                            static_cast<uintptr_t>(donorChildArray32);
                        if (donorChildCount && donorChildCount <= 256 &&
                            childArray &&
                            ReadableRange(childArray,
                                static_cast<size_t>(donorChildCount) * 12)) {
                            const uint32_t childSampleCount =
                                donorChildCount < 3 ? donorChildCount : 3;
                            for (uint32_t child = 0; child < childSampleCount; ++child) {
                                for (uint32_t word = 0; word < 3; ++word) {
                                    ReadU32(childArray +
                                                static_cast<uintptr_t>(child) * 12 +
                                                word * 4,
                                            donorChildWords[child * 3 + word]);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (hit <= 64) {
        LOGF("[addon][easy-drive-text-resolver] hit=%u global=%08X globalReadable=%u object=%08X objectReadable=%u vtable=%08X vtableReadable=%u lookupMethod=%08X",
             hit, static_cast<uint32_t>(kTextResolverGlobalAddress),
             textResolverGlobalReadable ? 1u : 0u,
             textResolverObject32, textResolverObjectReadable ? 1u : 0u,
             textResolverVtable32, textResolverVtableReadable ? 1u : 0u,
             textResolverLookupMethod32);

        LOGF("[addon][easy-drive-manufacturers] phase=after hit=%u self=%p mode=%u result=%08X outputHeaderReadable=%u outputArrayReadable=%u manufacturerCount=%u capacity=%u manufacturerArray=%08X addonManufacturerIndex=%u addonManufacturerNameString=%u addonManufacturerModels=%08X addonManufacturerModelCount=%u addonCarManufacturerIndex=%u addonCarManufacturerId=%08X addonModelIndex=%u",
             hit, self, static_cast<unsigned>(forceOnlineMode), result,
             outputHeaderReadable ? 1u : 0u, outputArrayReadable ? 1u : 0u,
             manufacturerCount, manufacturerCapacity, manufacturerArray32,
             addonManufacturerIndex, addonManufacturerNameString,
             addonManufacturerModels, addonManufacturerModelCount,
             addonCarManufacturerIndex, addonCarManufacturerId,
             addonModelIndex);

        if (donorSourceCount || donorModelIndex != UINT32_MAX) {
            LOGF("[addon][easy-drive-donor-template] sourceCount=%u sourceSamples:[{index:%u,record:%08X,fieldsReadable:%u,word03:%08X,word08:%08X,word10:%08X,word11:%08X},{index:%u,record:%08X,fieldsReadable:%u,word03:%08X,word08:%08X,word10:%08X,word11:%08X},{index:%u,record:%08X,fieldsReadable:%u,word03:%08X,word08:%08X,word10:%08X,word11:%08X}] output={manufacturerIndex:%u,modelIndex:%u,makerWords:{%08X,%08X,%08X,%08X,%08X,%08X},modelWords:{%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X},child:{count:%u,capacity:%u,array:%08X,entries:[{%08X,%08X,%08X},{%08X,%08X,%08X},{%08X,%08X,%08X}]}}",
                 donorSourceCount,
                 donorSourceIndices[0], donorSourceRecords[0],
                 donorSourceFieldsReadable[0] ? 1u : 0u,
                 donorSourceWord03[0], donorSourceWord08[0],
                 donorSourceWord10[0], donorSourceWord11[0],
                 donorSourceIndices[1], donorSourceRecords[1],
                 donorSourceFieldsReadable[1] ? 1u : 0u,
                 donorSourceWord03[1], donorSourceWord08[1],
                 donorSourceWord10[1], donorSourceWord11[1],
                 donorSourceIndices[2], donorSourceRecords[2],
                 donorSourceFieldsReadable[2] ? 1u : 0u,
                 donorSourceWord03[2], donorSourceWord08[2],
                 donorSourceWord10[2], donorSourceWord11[2],
                 donorManufacturerIndex, donorModelIndex,
                 donorMakerWords[0], donorMakerWords[1],
                 donorMakerWords[2], donorMakerWords[3],
                 donorMakerWords[4], donorMakerWords[5],
                 donorModelWords[0], donorModelWords[1],
                 donorModelWords[2], donorModelWords[3],
                 donorModelWords[4], donorModelWords[5],
                 donorModelWords[6], donorModelWords[7],
                 donorModelWords[8], donorModelWords[9],
                 donorModelWords[10], donorModelWords[11],
                 donorModelWords[12], donorModelWords[13],
                 donorChildCount, donorChildCapacity, donorChildArray32,
                 donorChildWords[0], donorChildWords[1], donorChildWords[2],
                 donorChildWords[3], donorChildWords[4], donorChildWords[5],
                 donorChildWords[6], donorChildWords[7], donorChildWords[8]);
        }
    }
    return result;
}

int __fastcall HookedManufacturerResourceSelect(void* self, void* edx,
                                                  uint32_t key, uint32_t mode)
{
    if (!g_manufacturerResourceSelect)
        return 0;
    // The EasyDrive resource-table scan below walks up to 1024 descriptors and
    // their component chains. It is observational only; never run it by default.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerResourceSelect(self, key, mode);

    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uint32_t hit =
        g_manufacturerResourceSelectHits.fetch_add(1, std::memory_order_relaxed) + 1;

    // Scan the resource table only for sub_30BAA0 call sites. Log a small sample
    // of other callers too, so address mismatches cannot silently hide calls.
    const bool fromEasyDriveResourceRefresh =
        caller == imageBase + 0x0030CB31u || caller == imageBase + 0x0030CB5Du;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed) &&
        !fromEasyDriveResourceRefresh) {
        if (hit <= 32) {
            LOGF("[addon][manufacturer-resource-select-other] hit=%u self=%p key=%08X mode=%u caller=%08X imageBase=%08X",
                 hit, self, key, mode, static_cast<uint32_t>(caller),
                 static_cast<uint32_t>(imageBase));
        }
        return g_manufacturerResourceSelect(self, key, mode);
    }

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_vehicleMenuRefresh(enabled);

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

uint64_t __cdecl HookedVehicleMenuRefreshBinding(void* properties)
{
    if (!g_vehicleMenuRefreshBinding)
        return 0;
    // The Scaleform property-table walk is diagnostic only. Do not run it in normal play.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_vehicleMenuRefreshBinding(properties);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    uint32_t propertyKey = 0;
    ReadU32(0x1177A70, propertyKey);

    uint16_t count = 0;
    uint32_t entries = 0;
    ReadU16(reinterpret_cast<uintptr_t>(properties) + 0x08, count);
    ReadU32(reinterpret_cast<uintptr_t>(properties) + 0x10, entries);

    uint32_t valueObject = 0;
    uint32_t valueType = 0;
    uint8_t valueByte = 0;
    bool entryFound = false;
    bool valueReadable = false;
    const bool listReadable =
        entries != 0 && count <= 4096 &&
        ReadableRange(static_cast<uintptr_t>(entries),
                      static_cast<size_t>(count) * 12);
    if (listReadable) {
        for (uint16_t i = 0; i < count; ++i) {
            const uintptr_t entry =
                static_cast<uintptr_t>(entries) + static_cast<uintptr_t>(i) * 12;
            uint32_t key = 0;
            if (!ReadU32(entry + 4, key))
                break;
            if (key == propertyKey) {
                entryFound = ReadU32(entry + 8, valueObject);
                break;
            }
        }
    }

    if (entryFound && valueObject != 0) {
        const uintptr_t value = static_cast<uintptr_t>(valueObject);
        if (ReadU32(value + 4, valueType) && valueType == 5)
            valueReadable = ReadU8(value + 8, valueByte);
    }

    const uint64_t result = g_vehicleMenuRefreshBinding(properties);
    const uint32_t hit =
        g_vehicleMenuRefreshBindingHits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= 128) {
        LOGF("[addon][vehicle-menu-refresh-binding] hit=%u caller=%08X properties=%p key=%08X count=%u entries=%08X listReadable=%u found=%u valueObject=%08X type=%u boolReadable=%u boolValue=%u return=%08X:%08X",
             hit, static_cast<uint32_t>(caller), properties, propertyKey,
             static_cast<unsigned>(count), entries, listReadable ? 1u : 0u,
             entryFound ? 1u : 0u, valueObject, valueType,
             valueReadable ? 1u : 0u, static_cast<unsigned>(valueByte),
             static_cast<uint32_t>(result >> 32),
             static_cast<uint32_t>(result));
    }
    return result;
}

int __fastcall HookedChangeCarAction(void* self, void* edx)
{
    if (!g_changeCarAction)
        return 0;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_changeCarAction(self);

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_changeCarSelection(self);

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

using VehicleResourcePairScanFn =
    int (__thiscall*)(void* self, const uint32_t* pair);
VehicleResourcePairScanFn g_vehicleResourcePairScan = nullptr;
std::atomic<uint32_t> g_vehicleResourcePairScanHits{0};

using VehicleResourcePairResetFn =
    int (__thiscall*)(void* self, int arg1, int arg2, int arg3, int slot);
VehicleResourcePairResetFn g_vehicleResourcePairReset = nullptr;
std::atomic<uint32_t> g_vehicleResourcePairResetHits{0};

using VehicleResourceRequestFn =
    int (__thiscall*)(void* self, int mode, int32_t vehicleId, int slot,
                      int arg5, void* resourceManager);
VehicleResourceRequestFn g_vehicleResourceRequest = nullptr;
std::atomic<uint32_t> g_vehicleResourceRequestHits{0};

using VehicleContextUpdateFn = int (__thiscall*)(void* self, int slot);
VehicleContextUpdateFn g_vehicleContextUpdate = nullptr;
std::atomic<uint32_t> g_vehicleContextUpdateHits{0};

using VehicleContextGlobalUpdateFn = int (__thiscall*)(void* self);
using VehicleContextSlotReadyFn = bool (__thiscall*)(void* self, int slot);
using VehicleContextCommitFn =
    int (__thiscall*)(void* self, int slot, int arg0, __m128* arg4);
VehicleContextGlobalUpdateFn g_vehicleContextGlobalUpdate = nullptr;
VehicleContextSlotReadyFn g_vehicleContextSlotReady = nullptr;
VehicleContextUpdateFn g_vehicleContextUpdateEntry = nullptr;
VehicleContextCommitFn g_vehicleContextCommit = nullptr;
std::atomic<uint32_t> g_vehicleContextNullResourceSkips[16]{};

using VehicleLoadSchedulerFn = char (__fastcall*)(void* self, void* edx);
VehicleLoadSchedulerFn g_vehicleLoadScheduler = nullptr;
std::atomic<uint32_t> g_vehicleLoadSchedulerHits{0};

using VehicleResourceManagerFinalizeFn =
    uint32_t (__thiscall*)(void* self, int arg1, int arg2, int arg3, int arg4);
VehicleResourceManagerFinalizeFn g_vehicleResourceManagerFinalize = nullptr;
std::atomic<uint32_t> g_vehicleResourceManagerFinalizeHits{0};
std::atomic<uintptr_t> g_addonTestResourceManager{0};
std::atomic<uintptr_t> g_addonTestPairAddress{0};
std::atomic<uintptr_t> g_addonVehiclePairAddresses[16]{};
std::atomic<uint32_t> g_addonContextPairTraceHits{0};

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

uint32_t* __fastcall HookedChangeCarCandidateValue(
    void* self, void* edx, uint32_t* outValue)
{
    if (!g_changeCarCandidateValue)
        return outValue;
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_changeCarCandidateValue(self, outValue);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    // sub_3272B0 is a thiscall method: ECX carries its context object while
    // the output pointer is the sole stack argument. Preserve both at the trampoline.
    uint32_t* result = g_changeCarCandidateValue(self, outValue);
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
    return result;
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
    if (slot >= 0 && slot < 16) {
        const uintptr_t slotPairAddress =
            object + 0x428 + static_cast<uintptr_t>(slot) * 8;
        if (IsAddonVehicleId(static_cast<uint32_t>(vehicleId)) && resourceManager) {
            g_addonVehiclePairAddresses[slot].store(
                slotPairAddress, std::memory_order_relaxed);
            if (vehicleId == static_cast<int32_t>(kAddonTestVehicleId)) {
                g_addonTestResourceManager.store(
                    reinterpret_cast<uintptr_t>(resourceManager), std::memory_order_relaxed);
                g_addonTestPairAddress.store(slotPairAddress, std::memory_order_relaxed);
            }
        } else if (!IsAddonVehicleId(static_cast<uint32_t>(vehicleId))) {
            g_addonVehiclePairAddresses[slot].store(0, std::memory_order_relaxed);
        }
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

int __fastcall HookedVehicleContextBatchUpdate(
    void* self, void*, int arg0, __m128* arg4)
{
    if (!g_vehicleContextGlobalUpdate || !g_vehicleContextSlotReady ||
        !g_vehicleContextUpdateEntry || !g_vehicleContextCommit)
        return 0;

    // Preserve sub_595150's native pre-loop update.
    int result = g_vehicleContextGlobalUpdate(self);
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);

    for (int slot = 0; slot < 16; ++slot) {
        const uintptr_t slotOffset = static_cast<uintptr_t>(slot) * 7232;
        const uintptr_t addonPairAddress =
            object + 0x428 + static_cast<uintptr_t>(slot) * 8;
        const bool trackedAddon =
            g_addonVehiclePairAddresses[slot].load(std::memory_order_relaxed) ==
            addonPairAddress;

        // Match the native loop's direct flag reads; avoid VirtualQuery work
        // on all sixteen slots in this per-frame path.
        const auto* readyFlags =
            reinterpret_cast<const volatile uint8_t*>(object + 12392 + slotOffset);
        const uint8_t previousReady = readyFlags[0];
        const uint8_t ready = readyFlags[1];

        if (previousReady != 0 || ready == 0 ||
            !g_vehicleContextSlotReady(self, slot))
            continue;

        if (trackedAddon) {
            uint32_t requiredResourceObject = 0;
            uint32_t requiredResourceOffset = 0;
            const uintptr_t requiredPairAddress =
                object + 0x4A8 + static_cast<uintptr_t>(slot) * 8;
            const bool requiredPairRead =
                ReadU32(requiredPairAddress, requiredResourceObject) &&
                ReadU32(requiredPairAddress + 4, requiredResourceOffset);

            // sub_593AC0 dereferences (this + slot*8 + 0x4A8) + 0x28
            // without a null check. ADDON LO contexts can be scheduled before
            // this shared resource pair exists. Defer both native context
            // operations for that ADDON slot; retry on the next batch update.
            if (!requiredPairRead || !requiredResourceObject) {
                const uint32_t hit =
                    g_vehicleContextNullResourceSkips[slot].fetch_add(
                        1, std::memory_order_relaxed) + 1;
                if (hit <= 8) {
                    LOGF("[addon][vehicle-context-null-resource-guard] slot=%d hit=%u addonPair=%08X requiredPair={%08X,%08X} pairRead=%u flags={%u,%u} action=DEFER_CONTEXT_UPDATE",
                         slot, hit, static_cast<uint32_t>(addonPairAddress),
                         requiredResourceObject, requiredResourceOffset,
                         static_cast<unsigned>(requiredPairRead),
                         static_cast<unsigned>(previousReady),
                         static_cast<unsigned>(ready));
                }
                continue;
            }
        }

        g_vehicleContextUpdateEntry(self, slot);
        result = g_vehicleContextCommit(self, slot, arg0, arg4);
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

__declspec(noinline) int __fastcall HookedVehicleResourcePairScan(
    void* self, void* edx, const uint32_t* pair)
{
    if (!g_vehicleResourcePairScan)
        return 0;

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uintptr_t callerRva = caller >= imageBase ? caller - imageBase : 0;
    // Return addresses immediately after the two direct calls in the game.
    const bool contextUpdateCaller = callerRva == 0x00193AFA;
    const bool knownCaller = contextUpdateCaller ||
        callerRva == 0x001EFC47;   // sub_1EEC20, IDA 0x1EEC42 + call length
    const uintptr_t pairAddress = reinterpret_cast<uintptr_t>(pair);

    uint32_t addonSlot = 0xFFFFFFFFu;
    uint32_t hit = 0;
    uint32_t addonTraceHit = 0;
    if (knownCaller) {
        hit = g_vehicleResourcePairScanHits.fetch_add(
                  1, std::memory_order_relaxed) + 1;
        if (contextUpdateCaller && pair) {
            for (uint32_t i = 0; i < 16; ++i) {
                if (g_addonVehiclePairAddresses[i].load(std::memory_order_relaxed) ==
                    pairAddress) {
                    addonSlot = i;
                    addonTraceHit = g_addonContextPairTraceHits.fetch_add(
                                        1, std::memory_order_relaxed) + 1;
                    break;
                }
            }
        }

        uint32_t pairObject = 0;
        uint32_t pairOffset = 0;
        uint32_t objectField = 0;
        uint32_t resourcePointer = 0;
        const bool pairRead = pair &&
            ReadU32(pairAddress, pairObject) &&
            ReadU32(pairAddress + sizeof(uint32_t), pairOffset);
        const bool objectFieldRead = pairRead && pairObject &&
            ReadU32(static_cast<uintptr_t>(pairObject) + 0x28, objectField);
        const bool resourcePointerRead = objectFieldRead && objectField &&
            ReadU32(static_cast<uintptr_t>(objectField) + pairOffset + 0x0C,
                    resourcePointer);

        // A crash inside the original function will still leave this pre-call
        // record in the log. ReadU32 uses VirtualQuery before touching memory.
        if (hit <= 64 || addonSlot < 16 || !pairRead || !pairObject ||
            !objectFieldRead || !objectField || !resourcePointerRead) {
            LOGF("[addon][resource-pair-scan] phase=before hit=%u addonHit=%u addonSlot=%u self=%p pair=%p pairRead=%u object=%08X offset=%08X objectField=%08X objectFieldRead=%u resourcePointer=%08X resourcePointerRead=%u caller=%08X callerRva=%08X",
                 hit, addonTraceHit, addonSlot, self, pair,
                 static_cast<unsigned>(pairRead),
                 pairObject, pairOffset, objectField,
                 static_cast<unsigned>(objectFieldRead),
                 resourcePointer, static_cast<unsigned>(resourcePointerRead),
                 static_cast<uint32_t>(caller),
                 static_cast<uint32_t>(callerRva));
        }

        if (addonSlot < 16 && addonTraceHit <= 64) {
            uint8_t slotFlagA = 0, slotFlagB = 0;
            const uintptr_t slotContext = reinterpret_cast<uintptr_t>(self);
            const bool slotFlagARead = ReadU8(slotContext + 0x18, slotFlagA);
            const bool slotFlagBRead = ReadU8(slotContext + 0x19, slotFlagB);

            uint32_t pair4A8Object = 0, pair4A8Offset = 0;
            uint32_t pair528Object = 0, pair528Offset = 0;
            uint32_t pair5A8Object = 0, pair5A8Offset = 0;
            uint32_t pair628Object = 0, pair628Offset = 0;
            const bool pair4A8Read =
                ReadU32(pairAddress + 0x80, pair4A8Object) &&
                ReadU32(pairAddress + 0x84, pair4A8Offset);
            const bool pair528Read =
                ReadU32(pairAddress + 0x100, pair528Object) &&
                ReadU32(pairAddress + 0x104, pair528Offset);
            const bool pair5A8Read =
                ReadU32(pairAddress + 0x180, pair5A8Object) &&
                ReadU32(pairAddress + 0x184, pair5A8Offset);
            const bool pair628Read =
                ReadU32(pairAddress + 0x200, pair628Object) &&
                ReadU32(pairAddress + 0x204, pair628Offset);

            uint32_t pair4A8Field28 = 0;
            const bool pair4A8Field28Read = pair4A8Read && pair4A8Object &&
                ReadU32(static_cast<uintptr_t>(pair4A8Object) + 0x28,
                        pair4A8Field28);
            uint32_t pair4A8Data40 = 0, pair4A8Data44 = 0;
            bool pair4A8DataRead = false;
            if (pair4A8Field28Read) {
                // A zero pair offset is valid: several native resources use
                // the resource object's base address directly.
                const uintptr_t dataBase =
                    static_cast<uintptr_t>(pair4A8Field28) + pair4A8Offset;
                if (dataBase <= std::numeric_limits<uintptr_t>::max() - 0x44) {
                    pair4A8DataRead =
                        ReadU32(dataBase + 0x40, pair4A8Data40) &&
                        ReadU32(dataBase + 0x44, pair4A8Data44);
                }
            }

            uint32_t pair5A8Field28 = 0;
            const bool pair5A8Field28Read = pair5A8Read && pair5A8Object &&
                ReadU32(static_cast<uintptr_t>(pair5A8Object) + 0x28,
                        pair5A8Field28);
            uint32_t pair5A8Data40 = 0, pair5A8Data44 = 0;
            bool pair5A8DataRead = false;
            if (pair5A8Field28Read) {
                const uintptr_t dataBase =
                    static_cast<uintptr_t>(pair5A8Field28) + pair5A8Offset;
                if (dataBase <= std::numeric_limits<uintptr_t>::max() - 0x44) {
                    pair5A8DataRead =
                        ReadU32(dataBase + 0x40, pair5A8Data40) &&
                        ReadU32(dataBase + 0x44, pair5A8Data44);
                }
            }

            const uintptr_t rootAddress =
                pairAddress - 0x428 - static_cast<uintptr_t>(addonSlot) * 8;
            const uintptr_t expectedSlotContext = rootAddress +
                static_cast<uintptr_t>(addonSlot) * 7232 + 12368;
            const bool slotContextMatch = expectedSlotContext == slotContext;

            LOGF("[addon][vehicle-context-resource-pairs] phase=before hit=%u addonHit=%u slot=%u self=%08X contextMatch=%u flags={%02X,%02X} flagReads={%u,%u} pair428={%08X,%08X,read:%u} pair4A8={%08X,%08X,read:%u} pair4A8Field28={%08X,read:%u} pair4A8Data={%08X,%08X,read:%u} pair528={%08X,%08X,read:%u} pair5A8={%08X,%08X,read:%u} pair5A8Field28={%08X,read:%u} pair5A8Data={%08X,%08X,read:%u} pair628={%08X,%08X,read:%u}",
                 hit, addonTraceHit, addonSlot, static_cast<uint32_t>(slotContext),
                 static_cast<unsigned>(slotContextMatch),
                 static_cast<unsigned>(slotFlagA), static_cast<unsigned>(slotFlagB),
                 static_cast<unsigned>(slotFlagARead), static_cast<unsigned>(slotFlagBRead),
                 pairObject, pairOffset, static_cast<unsigned>(pairRead),
                 pair4A8Object, pair4A8Offset, static_cast<unsigned>(pair4A8Read),
                 pair4A8Field28, static_cast<unsigned>(pair4A8Field28Read),
                 pair4A8Data40, pair4A8Data44, static_cast<unsigned>(pair4A8DataRead),
                 pair528Object, pair528Offset, static_cast<unsigned>(pair528Read),
                 pair5A8Object, pair5A8Offset, static_cast<unsigned>(pair5A8Read),
                 pair5A8Field28, static_cast<unsigned>(pair5A8Field28Read),
                 pair5A8Data40, pair5A8Data44, static_cast<unsigned>(pair5A8DataRead),
                 pair628Object, pair628Offset, static_cast<unsigned>(pair628Read));
        }
    }

    const int result = g_vehicleResourcePairScan(self, pair);

    if (addonSlot < 16 && addonTraceHit <= 64) {
        uint32_t pair4A8ObjectAfter = 0, pair4A8OffsetAfter = 0;
        const bool pair4A8ReadAfter =
            ReadU32(pairAddress + 0x80, pair4A8ObjectAfter) &&
            ReadU32(pairAddress + 0x84, pair4A8OffsetAfter);
        uint32_t pair4A8Field28After = 0;
        const bool pair4A8Field28ReadAfter =
            pair4A8ReadAfter && pair4A8ObjectAfter &&
            ReadU32(static_cast<uintptr_t>(pair4A8ObjectAfter) + 0x28,
                    pair4A8Field28After);
        LOGF("[addon][vehicle-context-resource-pairs] phase=after hit=%u addonHit=%u slot=%u result=%d pair4A8={%08X,%08X,read:%u} field28={%08X,read:%u}",
             hit, addonTraceHit, addonSlot, result,
             pair4A8ObjectAfter, pair4A8OffsetAfter,
             static_cast<unsigned>(pair4A8ReadAfter),
             pair4A8Field28After,
             static_cast<unsigned>(pair4A8Field28ReadAfter));
    }

    return result;
}

void InstallVehicleResourcePairScanTraceHook(const lm_module_t& module)
{
    const lm_address_t target =
        static_cast<lm_address_t>(module.base + kVehicleResourcePairScanRva);
    if (LM_SigScan(kVehicleResourcePairScanSignature, target, 64) != target) {
        LOGF("[addon] resource-pair-scan trace signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        return;
    }

    lm_address_t trampoline = 0;
    if (LM_HookCode(target,
                    reinterpret_cast<lm_address_t>(&HookedVehicleResourcePairScan),
                    &trampoline)) {
        g_vehicleResourcePairScan =
            reinterpret_cast<VehicleResourcePairScanFn>(trampoline);
        LOGF("[addon] resource-pair-scan trace installed target=%p trampoline=%p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
             reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
    } else {
        LOGF("[addon] resource-pair-scan trace installation failed at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
    }
}

__declspec(noinline) int __fastcall HookedVehicleResourcePairReset(
    void* self, void* edx, int arg1, int arg2, int arg3, int slot)
{
    if (!g_vehicleResourcePairReset)
        return slot;

    if (slot != 0)
        return g_vehicleResourcePairReset(self, arg1, arg2, arg3, slot);

    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uintptr_t callerRva = caller >= imageBase ? caller - imageBase : 0;
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);

    uint32_t mainObjectBefore = 0, mainOffsetBefore = 0;
    uint32_t pair4A8ObjectBefore = 0, pair4A8OffsetBefore = 0;
    uint32_t pair528ObjectBefore = 0, pair528OffsetBefore = 0;
    uint32_t pair5A8ObjectBefore = 0, pair5A8OffsetBefore = 0;
    uint32_t pair628ObjectBefore = 0, pair628OffsetBefore = 0;

    const bool mainReadBefore =
        ReadU32(object + 0x428, mainObjectBefore) &&
        ReadU32(object + 0x42C, mainOffsetBefore);
    const bool pair4A8ReadBefore =
        ReadU32(object + 0x4A8, pair4A8ObjectBefore) &&
        ReadU32(object + 0x4AC, pair4A8OffsetBefore);
    const bool pair528ReadBefore =
        ReadU32(object + 0x528, pair528ObjectBefore) &&
        ReadU32(object + 0x52C, pair528OffsetBefore);
    const bool pair5A8ReadBefore =
        ReadU32(object + 0x5A8, pair5A8ObjectBefore) &&
        ReadU32(object + 0x5AC, pair5A8OffsetBefore);
    const bool pair628ReadBefore =
        ReadU32(object + 0x628, pair628ObjectBefore) &&
        ReadU32(object + 0x62C, pair628OffsetBefore);

    const uint32_t hit =
        g_vehicleResourcePairResetHits.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool meaningfulBefore =
        mainObjectBefore || mainOffsetBefore ||
        pair4A8ObjectBefore || pair4A8OffsetBefore ||
        pair528ObjectBefore || pair528OffsetBefore ||
        pair5A8ObjectBefore || pair5A8OffsetBefore ||
        pair628ObjectBefore || pair628OffsetBefore;

    // This helper really clears these fields. Capture the old values before
    // forwarding so the log identifies whether it invalidated the live slot.
    if (hit <= 64 || meaningfulBefore) {
        LOGF("[addon][resource-pair-reset] phase=before hit=%u self=%p slot=%d args={%08X,%08X,%08X} main={%08X,%08X}/read=%u pair4A8={%08X,%08X}/read=%u pair528={%08X,%08X}/read=%u pair5A8={%08X,%08X}/read=%u pair628={%08X,%08X}/read=%u caller=%08X callerRva=%08X",
             hit, self, slot,
             static_cast<uint32_t>(arg1), static_cast<uint32_t>(arg2),
             static_cast<uint32_t>(arg3),
             mainObjectBefore, mainOffsetBefore,
             static_cast<unsigned>(mainReadBefore),
             pair4A8ObjectBefore, pair4A8OffsetBefore,
             static_cast<unsigned>(pair4A8ReadBefore),
             pair528ObjectBefore, pair528OffsetBefore,
             static_cast<unsigned>(pair528ReadBefore),
             pair5A8ObjectBefore, pair5A8OffsetBefore,
             static_cast<unsigned>(pair5A8ReadBefore),
             pair628ObjectBefore, pair628OffsetBefore,
             static_cast<unsigned>(pair628ReadBefore),
             static_cast<uint32_t>(caller),
             static_cast<uint32_t>(callerRva));
    }

    const int result = g_vehicleResourcePairReset(self, arg1, arg2, arg3, slot);

    uint32_t mainObjectAfter = 0, mainOffsetAfter = 0;
    const bool mainReadAfter =
        ReadU32(object + 0x428, mainObjectAfter) &&
        ReadU32(object + 0x42C, mainOffsetAfter);
    if (hit <= 64 || meaningfulBefore ||
        mainObjectAfter != mainObjectBefore ||
        mainOffsetAfter != mainOffsetBefore) {
        LOGF("[addon][resource-pair-reset] phase=after hit=%u self=%p slot=%d result=%d main={%08X,%08X}/read=%u callerRva=%08X",
             hit, self, slot, result,
             mainObjectAfter, mainOffsetAfter,
             static_cast<unsigned>(mainReadAfter),
             static_cast<uint32_t>(callerRva));
    }
    return result;
}

void InstallVehicleResourcePairResetTraceHook(const lm_module_t& module)
{
    const lm_address_t target =
        static_cast<lm_address_t>(module.base + kVehicleResourcePairResetRva);
    if (LM_SigScan(kVehicleResourcePairResetSignature, target, 64) != target) {
        LOGF("[addon] resource-pair-reset trace signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        return;
    }

    lm_address_t trampoline = 0;
    if (LM_HookCode(target,
                    reinterpret_cast<lm_address_t>(&HookedVehicleResourcePairReset),
                    &trampoline)) {
        g_vehicleResourcePairReset =
            reinterpret_cast<VehicleResourcePairResetFn>(trampoline);
        LOGF("[addon] resource-pair-reset trace installed target=%p trampoline=%p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
             reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
    } else {
        LOGF("[addon] resource-pair-reset trace installation failed at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
    }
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
    const uint64_t start = g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)
        ? LoadPerfCounter() : 0;
    g_vehicleResourceQueue3Consume(self);
    const uint64_t elapsedUs = start ? LoadPerfElapsedUs(start) : 0;
    g_traceAddonResourceDescriptorManager = previousManager;
    g_traceAddonResourceDescriptorLookup = previousTrace;
    if (start)
        RecordAddonLoadPerf("queue3-consume", g_perfQueue3Consume, elapsedUs);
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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const uint64_t start = LoadPerfCounter();
        const uint32_t result = g_vehicleResourceDescriptorLookup(self, key);
        RecordAddonLoadPerf("descriptor-lookup", g_perfDescriptorLookup,
                            LoadPerfElapsedUs(start));
        return result;
    }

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const uint64_t start = LoadPerfCounter();
        const char result = g_vehicleResourceBundleParse(self);
        RecordAddonLoadPerf("bundle-parse", g_perfBundleParse,
                            LoadPerfElapsedUs(start));
        return result;
    }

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const uint64_t start = LoadPerfCounter();
        const int result = g_vehicleResourceRecordInsert(
            self, input, outputRecord, recordIndex, mode);
        RecordAddonLoadPerf("record-insert", g_perfRecordInsert,
                            LoadPerfElapsedUs(start));
        return result;
    }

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const uint64_t start = LoadPerfCounter();
        const int result = g_vehicleResourceSlotResolve(
            self, inputList, outputList, count, cleanup);
        RecordAddonLoadPerf("slot-resolve", g_perfSlotResolve,
                            LoadPerfElapsedUs(start));
        return result;
    }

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
            pathCopy[sizeof(pathCopy) - 1] = '\0';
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

    const bool performanceTrace =
        g_enableLoadPerformanceTrace.load(std::memory_order_relaxed) &&
        g_traceAddonQueue2ResourceLookup;
    const uint64_t performanceStart = performanceTrace ? LoadPerfCounter() : 0;
    const int primaryResult = g_vehicleResourceQueue2KeyLookup(
        self, key, resourceType, outContext, allowInactive, mask, resourceIndex);
    int result = primaryResult;
    uint32_t lookupKey = key;
    bool resourceFallbackTried = false;

    // ADDON model records are still keyed by the donor vehicle ID. The
    // vehicle and competitor sound resources use separate CRC32 keys generated
    // from "<vehicle-id>_VEHICLESOUND" and "<vehicle-id>_COMPETITORSOUND".
    // Resolve either key through that ADDON definition's donor, without
    // hardcoding a particular ADDON vehicle ID or sound hash.
    if (!result && g_traceAddonQueue2ResourceLookup) {
        if (key == kAddonTestVehicleId) {
            resourceFallbackTried = true;
            lookupKey = kDonorVehicleId;
        } else if (resourceType == 0) {
            const AddonDefinition* soundDefinition =
                FindAddonDefinitionBySoundKey(key);
            const AddonDefinition* competitorSoundDefinition =
                soundDefinition ? nullptr :
                    FindAddonDefinitionByCompetitorSoundKey(key);
            if (soundDefinition) {
                resourceFallbackTried = true;
                lookupKey = VehicleSoundKey(soundDefinition->donorVehicleId);
            } else if (competitorSoundDefinition) {
                resourceFallbackTried = true;
                lookupKey =
                    CompetitorSoundKey(competitorSoundDefinition->donorVehicleId);
            }
        }
        if (resourceFallbackTried) {
            result = g_vehicleResourceQueue2KeyLookup(
                self, lookupKey, resourceType, outContext, allowInactive,
                mask, resourceIndex);
        }
    }

    if (performanceTrace) {
        RecordAddonLoadPerf("queue2-key-lookup", g_perfQueue2Lookup,
                            LoadPerfElapsedUs(performanceStart));
        return result;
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
        LOGF("[addon][vehicle-resource-queue2-key-lookup] hit=%u slotContext=%08X key=%08X lookupKey=%08X type=%08X resourceFallbackTried=%u primaryResult=%08X allowInactive=%u mask=%02X outPtr=%08X out={%08X,read:%u} indexPtr=%08X index={%08X,read:%u} result=%08X",
             hit, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(self)),
             key, lookupKey, resourceType,
             resourceFallbackTried ? 1u : 0u,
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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        g_vehicleResourceQueue2TraceRemaining.fetch_sub(1, std::memory_order_relaxed);
        const bool previousLookupTrace = g_traceAddonQueue2ResourceLookup;
        g_traceAddonQueue2ResourceLookup = true;
        const uint64_t start = LoadPerfCounter();
        const int result = g_vehicleResourceQueue2Consume(self);
        const uint64_t elapsedUs = LoadPerfElapsedUs(start);
        g_traceAddonQueue2ResourceLookup = previousLookupTrace;
        RecordAddonLoadPerf("queue2-consume", g_perfQueue2Consume, elapsedUs);
        if (!g_perfSummaryLogged.exchange(true, std::memory_order_relaxed))
            LogAddonLoadPerfSummary("first-queue2-consume");
        return result;
    }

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const bool previousComponentTrace = g_traceAddonResourceRecordResolve;
        g_traceAddonResourceRecordResolve = true;
        const uint64_t start = LoadPerfCounter();
        g_vehicleResourceQueuePump(self, updateFlag, allowDrain);
        const uint64_t elapsedUs = LoadPerfElapsedUs(start);
        g_traceAddonResourceRecordResolve = previousComponentTrace;
        RecordAddonLoadPerf("queue-pump", g_perfQueuePump, elapsedUs);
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

    // Keep the lightweight probe focused on the ADDON's resource key; the
    // normal path still calls the original lookup without snapshot overhead.
    if (!pathReadable || std::strstr(path, "2000000001") == nullptr)
        return g_vehicleResourceLookup(self, mode, outValue);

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const uintptr_t object = reinterpret_cast<uintptr_t>(self);
        char path[160]{};
        bool pathReadable = false;
        CopyVehicleResourcePath(object, mode, path, pathReadable);
        if (!pathReadable || std::strstr(path, "VEH_2000000001_") == nullptr)
            return g_vehicleResourcePrepare(self, mode, outRequest);
        const uint64_t start = LoadPerfCounter();
        const int result = g_vehicleResourcePrepare(self, mode, outRequest);
        RecordAddonLoadPerf("resource-prepare", g_perfPrepare,
                            LoadPerfElapsedUs(start));
        return result;
    }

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        const uint64_t start = LoadPerfCounter();
        const char result = g_vehicleResourceRecordResolve(
            self, resourceRecord, component, arg4, fallbackManager, arg6, arg7, arg8);
        RecordAddonLoadPerf("component-resolve", g_perfComponentResolve,
                            LoadPerfElapsedUs(start));
        return result;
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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        uint32_t primaryStream = 0;
        uint32_t alternateStream = 0;
        ReadU32(object + 0x238, primaryStream);
        ReadU32(object + 0x34C, alternateStream);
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

        const uintptr_t imageBase =
            reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        const uintptr_t callbackTarget = imageBase + kVehicleResourceCallbackRva;
        const uintptr_t secondaryCallbackTarget =
            imageBase + kVehicleSecondaryStreamCallbackRva;
        const bool callbackScopeMatch =
            stream && streamMethod0 == callbackTarget;
        const bool secondaryScopeMatch =
            secondaryStream && secondaryMethod0 == secondaryCallbackTarget;

        uintptr_t previousTargetCallback = 0;
        if (callbackScopeMatch) {
            previousTargetCallback = g_addonTestResourceCallback.exchange(
                static_cast<uintptr_t>(stream), std::memory_order_relaxed);
        }
        uintptr_t previousSecondaryStream = 0;
        if (secondaryScopeMatch) {
            previousSecondaryStream = g_addonTestSecondaryStream.exchange(
                static_cast<uintptr_t>(secondaryStream), std::memory_order_relaxed);
        }

        const uint64_t start = LoadPerfCounter();
        const int result = g_vehicleResourceCompletion(self, edx);
        const uint64_t elapsedUs = LoadPerfElapsedUs(start);

        if (secondaryScopeMatch)
            g_addonTestSecondaryStream.store(previousSecondaryStream, std::memory_order_relaxed);
        if (callbackScopeMatch)
            g_addonTestResourceCallback.store(previousTargetCallback, std::memory_order_relaxed);

        RecordAddonLoadPerf("resource-completion", g_perfCompletion, elapsedUs);
        return result;
    }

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

    if (g_enableLoadPerformanceTrace.load(std::memory_order_relaxed)) {
        if (std::strstr(pathBefore, "VEH_2000000001_") == nullptr)
            return g_vehicleResourceStateMachine(self, edx);

        const bool previousComponentTrace = g_traceAddonResourceRecordResolve;
        g_traceAddonResourceRecordResolve = true;
        const uint64_t start = LoadPerfCounter();
        const uint32_t result = g_vehicleResourceStateMachine(self, edx);
        const uint64_t elapsedUs = LoadPerfElapsedUs(start);
        g_traceAddonResourceRecordResolve = previousComponentTrace;
        RecordAddonLoadPerf("state-machine", g_perfStateMachine, elapsedUs);
        return result;
    }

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerResourceSlotActive(self, slotIndex);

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
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_manufacturerResourceBuild(self);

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
    // Per-refresh snapshots/hash-set work is for RE only, not normal EasyDrive navigation.
    if (!g_enableDiagnostics.load(std::memory_order_relaxed))
        return g_easyDriveContextRefresh(self);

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

void InstallVehicleContextBatchGuardHook(const lm_module_t& module)
{
    const lm_address_t target =
        static_cast<lm_address_t>(module.base + kVehicleContextBatchUpdateRva);
    if (LM_SigScan(kVehicleContextBatchUpdateSignature, target, 64) != target) {
        LOGF("[addon] vehicle-context batch guard signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        return;
    }

    g_vehicleContextGlobalUpdate =
        reinterpret_cast<VehicleContextGlobalUpdateFn>(
            module.base + kVehicleContextGlobalUpdateRva);
    g_vehicleContextSlotReady =
        reinterpret_cast<VehicleContextSlotReadyFn>(
            module.base + kVehicleContextSlotReadyRva);
    // Call through the entry address so an optional VehicleContextTrace hook
    // remains in the call path when that diagnostic option is enabled.
    g_vehicleContextUpdateEntry =
        reinterpret_cast<VehicleContextUpdateFn>(
            module.base + kVehicleContextUpdateRva);
    g_vehicleContextCommit =
        reinterpret_cast<VehicleContextCommitFn>(
            module.base + kVehicleContextCommitRva);

    lm_address_t trampoline = 0;
    if (LM_HookCode(target,
                    reinterpret_cast<lm_address_t>(&HookedVehicleContextBatchUpdate),
                    &trampoline)) {
        LOGF("[addon] vehicle-context batch null-resource guard installed target=%p trampoline=%p helpers={%p,%p,%p,%p}",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
             reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)),
             reinterpret_cast<void*>(module.base + kVehicleContextGlobalUpdateRva),
             reinterpret_cast<void*>(module.base + kVehicleContextSlotReadyRva),
             reinterpret_cast<void*>(module.base + kVehicleContextUpdateRva),
             reinterpret_cast<void*>(module.base + kVehicleContextCommitRva));
    } else {
        LOGF("[addon] vehicle-context batch null-resource guard installation failed at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        g_vehicleContextGlobalUpdate = nullptr;
        g_vehicleContextSlotReady = nullptr;
        g_vehicleContextUpdateEntry = nullptr;
        g_vehicleContextCommit = nullptr;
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


void InstallVehicleResourceTargetTraceHooks(const lm_module_t& module)
{
    // This traces the resource-key lookup for "2000000001_VEHICLESOUND",
    // then the ADDON HI/LO bundle state machine and its component resolver.
    // The wrappers are path-filtered / thread-local, so unrelated resources
    // retain the original fast path in lightweight mode.
    const auto install = [&module](uintptr_t rva, const char* signature,
                                   lm_address_t hook, void** destination,
                                   const char* label) {
        const lm_address_t target = static_cast<lm_address_t>(module.base + rva);
        if (LM_SigScan(signature, target, 64) != target) {
            LOGF("[addon] lightweight %s signature mismatch at %p",
                 label, reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
            return;
        }

        lm_address_t trampoline = 0;
        if (LM_HookCode(target, hook, &trampoline)) {
            *destination = reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline));
            LOGF("[addon] lightweight %s trace installed target=%p trampoline=%p",
                 label, reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
        } else {
            LOGF("[addon] lightweight %s trace installation failed at %p",
                 label, reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        }
    };

    if (!g_vehicleResourceLookup) {
        void* trampoline = nullptr;
        install(kVehicleResourceLookupRva, kVehicleResourceLookupSignature,
                reinterpret_cast<lm_address_t>(&HookedVehicleResourceLookup),
                &trampoline, "vehicle-resource-lookup");
        g_vehicleResourceLookup =
            reinterpret_cast<VehicleResourceLookupFn>(trampoline);
    }

    if (!g_vehicleResourceRecordResolve) {
        void* trampoline = nullptr;
        install(kVehicleResourceRecordResolveRva, kVehicleResourceRecordResolveSignature,
                reinterpret_cast<lm_address_t>(&HookedVehicleResourceRecordResolve),
                &trampoline, "vehicle-resource-record-resolve");
        g_vehicleResourceRecordResolve =
            reinterpret_cast<VehicleResourceRecordResolveFn>(trampoline);
    }

    if (!g_vehicleResourceCompletion) {
        void* trampoline = nullptr;
        install(kVehicleResourceCompletionRva, kVehicleResourceCompletionSignature,
                reinterpret_cast<lm_address_t>(&HookedVehicleResourceCompletion),
                &trampoline, "vehicle-resource-completion");
        g_vehicleResourceCompletion =
            reinterpret_cast<VehicleResourceCompletionFn>(trampoline);
    }

    if (!g_vehicleResourceStateMachine) {
        void* trampoline = nullptr;
        install(kVehicleResourceStateMachineRva, kVehicleResourceStateMachineSignature,
                reinterpret_cast<lm_address_t>(&HookedVehicleResourceStateMachine),
                &trampoline, "vehicle-resource-state-machine");
        g_vehicleResourceStateMachine =
            reinterpret_cast<VehicleResourceStateMachineFn>(trampoline);
    }
}

void InstallVehicleResourcePairLifecycleTraceHooks(const lm_module_t& module)
{
    // Observe the existing per-slot resource request and its asynchronous
    // manager finalization without enabling the broader context diagnostics.
    // The request wrapper filters output to slot 0 / the ADDON test vehicle;
    // the finalizer wrapper follows only the manager captured by that request.
    if (!g_vehicleResourceRequest) {
        const lm_address_t target =
            static_cast<lm_address_t>(module.base + kVehicleResourceRequestRva);
        if (LM_SigScan(kVehicleResourceRequestSignature, target, 64) == target) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(target,
                            reinterpret_cast<lm_address_t>(&HookedVehicleResourceRequest),
                            &trampoline)) {
                g_vehicleResourceRequest =
                    reinterpret_cast<VehicleResourceRequestFn>(trampoline);
                LOGF("[addon] lightweight vehicle resource-request trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] lightweight vehicle resource-request trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
            }
        } else {
            LOGF("[addon] lightweight vehicle resource-request signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        }
    }

    if (!g_vehicleResourceManagerFinalize) {
        const lm_address_t target =
            static_cast<lm_address_t>(module.base + kVehicleResourceManagerFinalizeRva);
        if (LM_SigScan(kVehicleResourceManagerFinalizeSignature, target, 64) == target) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(target,
                            reinterpret_cast<lm_address_t>(&HookedVehicleResourceManagerFinalize),
                            &trampoline)) {
                g_vehicleResourceManagerFinalize =
                    reinterpret_cast<VehicleResourceManagerFinalizeFn>(trampoline);
                LOGF("[addon] lightweight vehicle resource-manager-finalize trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(target)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] lightweight vehicle resource-manager-finalize trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
            }
        } else {
            LOGF("[addon] lightweight vehicle resource-manager-finalize signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(target)));
        }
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
    const bool enableLoadPerformanceTrace = (options & 0x8) != 0;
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

        const lm_address_t coreVehicleMetadataPropertyQueryTarget =
            static_cast<lm_address_t>(module.base + kVehicleMetadataPropertyQueryRva);
        if (LM_SigScan(kVehicleMetadataPropertyQuerySignature,
                       coreVehicleMetadataPropertyQueryTarget, 64) ==
            coreVehicleMetadataPropertyQueryTarget) {
            lm_address_t coreVehicleMetadataPropertyQueryTrampoline = 0;
            if (LM_HookCode(
                    coreVehicleMetadataPropertyQueryTarget,
                    reinterpret_cast<lm_address_t>(&HookedVehicleMetadataPropertyQuery),
                    &coreVehicleMetadataPropertyQueryTrampoline)) {
                g_vehicleMetadataPropertyQuery =
                    reinterpret_cast<VehicleMetadataPropertyQueryFn>(
                        coreVehicleMetadataPropertyQueryTrampoline);
                LOGF("[addon] Vehicle metadata-property donor-alias hook installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreVehicleMetadataPropertyQueryTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreVehicleMetadataPropertyQueryTrampoline)));
            } else {
                LOGF("[addon] Vehicle metadata-property donor-alias hook installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreVehicleMetadataPropertyQueryTarget)));
            }
        } else {
            LOGF("[addon] Vehicle metadata-property signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreVehicleMetadataPropertyQueryTarget)));
        }

        // Keep the next availability gate observable in lightweight mode.
        // The addon-specific hook logs only when the test vehicle is queried,
        // while the caller-filtered path captures the actual Change Car selection.
        const lm_address_t coreVehicleFilterAvailableTarget =
            static_cast<lm_address_t>(module.base + kVehicleFilterIsVehicleAvailableRva);
        if (LM_SigScan(kVehicleFilterIsVehicleAvailableSignature,
                       coreVehicleFilterAvailableTarget, 66) ==
            coreVehicleFilterAvailableTarget) {
            lm_address_t coreVehicleFilterAvailableTrampoline = 0;
            if (LM_HookCode(coreVehicleFilterAvailableTarget,
                            reinterpret_cast<lm_address_t>(&HookedVehicleFilterIsAvailable),
                            &coreVehicleFilterAvailableTrampoline)) {
                g_vehicleFilterIsAvailable =
                    reinterpret_cast<VehicleFilterIsAvailableFn>(
                        coreVehicleFilterAvailableTrampoline);
                LOGF("[addon] VehicleFilter IsVehicleAvailable lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterAvailableTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterAvailableTrampoline)));
            } else {
                LOGF("[addon] VehicleFilter IsVehicleAvailable lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterAvailableTarget)));
            }
        } else {
            LOGF("[addon] VehicleFilter IsVehicleAvailable lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreVehicleFilterAvailableTarget)));
        }

        // Keep the actual EasyDrive Change Car path observable without enabling
        // the broad diagnostic mode. These hooks are read-only and bounded.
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
                LOGF("[addon] Change Car action lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTrampoline)));
            } else {
                LOGF("[addon] Change Car action lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarActionTarget)));
            }
        } else {
            LOGF("[addon] Change Car action lightweight signature mismatch at %p",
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
                LOGF("[addon] Change Car selection lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTrampoline)));
            } else {
                LOGF("[addon] Change Car selection lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarSelectionTarget)));
            }
        } else {
            LOGF("[addon] Change Car selection lightweight signature mismatch at %p",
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
                LOGF("[addon] Change Car candidate-value lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTrampoline)));
            } else {
                LOGF("[addon] Change Car candidate-value lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTarget)));
            }
        } else {
            LOGF("[addon] Change Car candidate-value lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(changeCarCandidateValueTarget)));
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
                LOGF("[addon] Vehicle menu-refresh lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTrampoline)));
            } else {
                LOGF("[addon] Vehicle menu-refresh lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTarget)));
            }
        } else {
            LOGF("[addon] Vehicle menu-refresh lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleMenuRefreshTarget)));
        }

        const lm_address_t vehicleMenuRefreshBindingTarget =
            static_cast<lm_address_t>(module.base + kVehicleMenuRefreshBindingRva);
        if (LM_SigScan(kVehicleMenuRefreshBindingSignature,
                       vehicleMenuRefreshBindingTarget, 64) ==
            vehicleMenuRefreshBindingTarget) {
            lm_address_t vehicleMenuRefreshBindingTrampoline = 0;
            if (LM_HookCode(
                    vehicleMenuRefreshBindingTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedVehicleMenuRefreshBinding),
                    &vehicleMenuRefreshBindingTrampoline)) {
                g_vehicleMenuRefreshBinding =
                    reinterpret_cast<VehicleMenuRefreshBindingFn>(
                        vehicleMenuRefreshBindingTrampoline);
                LOGF("[addon] Vehicle menu-refresh Scaleform-binding trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         vehicleMenuRefreshBindingTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         vehicleMenuRefreshBindingTrampoline)));
            } else {
                LOGF("[addon] Vehicle menu-refresh Scaleform-binding trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         vehicleMenuRefreshBindingTarget)));
            }
        } else {
            LOGF("[addon] Vehicle menu-refresh Scaleform-binding signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleMenuRefreshBindingTarget)));
        }

        // Trace the next catalogue stage: resolving the ADDON's manufacturer row.
        // These wrappers only observe lookups for the reserved test manufacturer.
        const lm_address_t coreManufacturerFindByIdTarget =
            static_cast<lm_address_t>(module.base + kManufacturerFindByIdRva);
        if (LM_SigScan(kManufacturerFindByIdSignature,
                       coreManufacturerFindByIdTarget, 64) ==
            coreManufacturerFindByIdTarget) {
            lm_address_t coreManufacturerFindByIdTrampoline = 0;
            if (LM_HookCode(coreManufacturerFindByIdTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerFindById),
                            &coreManufacturerFindByIdTrampoline)) {
                g_manufacturerFindById =
                    reinterpret_cast<ManufacturerFindByIdFn>(
                        coreManufacturerFindByIdTrampoline);
                LOGF("[addon] ManufacturerList FindById lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindByIdTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindByIdTrampoline)));
            } else {
                LOGF("[addon] ManufacturerList FindById lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindByIdTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerList FindById lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindByIdTarget)));
        }

        const lm_address_t coreManufacturerFindIndexByIdTarget =
            static_cast<lm_address_t>(module.base + kManufacturerFindIndexByIdRva);
        if (LM_SigScan(kManufacturerFindIndexByIdSignature,
                       coreManufacturerFindIndexByIdTarget, 64) ==
            coreManufacturerFindIndexByIdTarget) {
            lm_address_t coreManufacturerFindIndexByIdTrampoline = 0;
            if (LM_HookCode(coreManufacturerFindIndexByIdTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerFindIndexById),
                            &coreManufacturerFindIndexByIdTrampoline)) {
                g_manufacturerFindIndexById =
                    reinterpret_cast<ManufacturerFindIndexByIdFn>(
                        coreManufacturerFindIndexByIdTrampoline);
                LOGF("[addon] ManufacturerList FindIndexById lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindIndexByIdTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindIndexByIdTrampoline)));
            } else {
                LOGF("[addon] ManufacturerList FindIndexById lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindIndexByIdTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerList FindIndexById lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerFindIndexByIdTarget)));
        }

        // Reuse the established ManufacturerGroup Update-A/B hooks and exact
        // signatures in lightweight mode. Do not install a second detour on the
        // same two functions with alternate wrappers.
        const lm_address_t coreManufacturerGroupUpdateATarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupUpdateARva);
        if (LM_SigScan(kManufacturerGroupUpdateASignature,
                       coreManufacturerGroupUpdateATarget, 64) ==
            coreManufacturerGroupUpdateATarget) {
            lm_address_t coreManufacturerGroupUpdateATrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupUpdateATarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupUpdateA),
                            &coreManufacturerGroupUpdateATrampoline)) {
                g_manufacturerGroupUpdateA =
                    reinterpret_cast<ManufacturerGroupUpdateFn>(
                        coreManufacturerGroupUpdateATrampoline);
                LOGF("[addon] ManufacturerGroup Update-A lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateATarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateATrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup Update-A lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateATarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup Update-A lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateATarget)));
        }

        const lm_address_t coreManufacturerGroupUpdateBTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupUpdateBRva);
        if (LM_SigScan(kManufacturerGroupUpdateBSignature,
                       coreManufacturerGroupUpdateBTarget, 64) ==
            coreManufacturerGroupUpdateBTarget) {
            lm_address_t coreManufacturerGroupUpdateBTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupUpdateBTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupUpdateB),
                            &coreManufacturerGroupUpdateBTrampoline)) {
                g_manufacturerGroupUpdateB =
                    reinterpret_cast<ManufacturerGroupUpdateFn>(
                        coreManufacturerGroupUpdateBTrampoline);
                LOGF("[addon] ManufacturerGroup Update-B lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateBTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateBTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup Update-B lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateBTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup Update-B lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupUpdateBTarget)));
        }

        // Observe the final native catalogue predicate in lightweight mode.
        // This is the third condition after dirty20 and state+0xE8; its result
        // determines whether Update-A/B actually call sub_305C90.
        const lm_address_t coreManufacturerGroupGateTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupGateContainsRva);
        if (LM_SigScan(kManufacturerGroupGateContainsSignature,
                       coreManufacturerGroupGateTarget, 64) ==
            coreManufacturerGroupGateTarget) {
            lm_address_t coreManufacturerGroupGateTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupGateTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupGateContains),
                            &coreManufacturerGroupGateTrampoline)) {
                g_manufacturerGroupGateContains =
                    reinterpret_cast<ManufacturerGroupGateContainsFn>(
                        coreManufacturerGroupGateTrampoline);
                LOGF("[addon] ManufacturerGroup gate lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupGateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupGateTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup gate lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupGateTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup gate lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupGateTarget)));
        }

        // Trace the native parent->child hierarchy gate used by sub_305C90.
        // This records only the ADDON row and the single root/category setup.
        const lm_address_t coreManufacturerGroupInsertTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupInsertRva);
        if (LM_SigScan(kManufacturerGroupInsertSignature,
                       coreManufacturerGroupInsertTarget, 64) ==
            coreManufacturerGroupInsertTarget) {
            lm_address_t coreManufacturerGroupInsertTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupInsertTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupInsert),
                            &coreManufacturerGroupInsertTrampoline)) {
                g_manufacturerGroupInsert =
                    reinterpret_cast<ManufacturerGroupInsertFn>(
                        coreManufacturerGroupInsertTrampoline);
                LOGF("[addon] ManufacturerGroup parent-child insertion lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupInsertTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupInsertTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup parent-child insertion lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupInsertTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup parent-child insertion lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupInsertTarget)));
        }

        // Observe the actual EasyDrive-menu query against the manufacturer
        // hierarchy. If it asks for the ADDON keys, log the result returned by
        // the native recursive availability test.
        const lm_address_t coreManufacturerGroupQueryTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupQueryRva);
        if (LM_SigScan(kManufacturerGroupQuerySignature,
                       coreManufacturerGroupQueryTarget, 64) ==
            coreManufacturerGroupQueryTarget) {
            lm_address_t coreManufacturerGroupQueryTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupQueryTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupQuery),
                            &coreManufacturerGroupQueryTrampoline)) {
                g_manufacturerGroupQuery =
                    reinterpret_cast<ManufacturerGroupQueryFn>(
                        coreManufacturerGroupQueryTrampoline);
                LOGF("[addon] ManufacturerGroup menu-query lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupQueryTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupQueryTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup menu-query lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupQueryTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup menu-query lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupQueryTarget)));
        }

        // Observe leaf checks in the recursive hierarchy evaluator. This
        // catches reads made by consumers other than the sub_300CA0 wrapper.
        const lm_address_t coreManufacturerGroupRecursiveQueryTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerGroupRecursiveQueryRva);
        if (LM_SigScan(kManufacturerGroupRecursiveQuerySignature,
                       coreManufacturerGroupRecursiveQueryTarget, 64) ==
            coreManufacturerGroupRecursiveQueryTarget) {
            lm_address_t coreManufacturerGroupRecursiveQueryTrampoline = 0;
            if (LM_HookCode(
                    coreManufacturerGroupRecursiveQueryTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerGroupRecursiveQuery),
                    &coreManufacturerGroupRecursiveQueryTrampoline)) {
                g_manufacturerGroupRecursiveQuery =
                    reinterpret_cast<ManufacturerGroupRecursiveQueryFn>(
                        coreManufacturerGroupRecursiveQueryTrampoline);
                LOGF("[addon] ManufacturerGroup recursive menu-query trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerGroupRecursiveQueryTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerGroupRecursiveQueryTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup recursive menu-query trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerGroupRecursiveQueryTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup recursive menu-query signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerGroupRecursiveQueryTarget)));
        }

        // Trace the common hierarchy-node selection path used by the
        // manufacturer/vehicle UI callbacks. This is separate from the
        // recursive root query above and records the actual selected key.
        const lm_address_t coreManufacturerGroupSelectTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupSelectRva);
        if (LM_SigScan(kManufacturerGroupSelectSignature,
                       coreManufacturerGroupSelectTarget, 64) ==
            coreManufacturerGroupSelectTarget) {
            lm_address_t coreManufacturerGroupSelectTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupSelectTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupSelect),
                            &coreManufacturerGroupSelectTrampoline)) {
                g_manufacturerGroupSelect =
                    reinterpret_cast<ManufacturerGroupSelectFn>(
                        coreManufacturerGroupSelectTrampoline);
                LOGF("[addon] ManufacturerGroup selection-path lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupSelectTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupSelectTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup selection-path lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupSelectTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup selection-path lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupSelectTarget)));
        }

        // Observe the two EasyDrive UI adapters that lead into the native
        // manufacturer/vehicle hierarchy selection path. These hooks only
        // record their incoming values and preserve the original behavior.
        const lm_address_t coreManufacturerScalarCallbackTarget =
            static_cast<lm_address_t>(module.base + kManufacturerScalarCallbackRva);
        if (LM_SigScan(kManufacturerScalarCallbackSignature,
                       coreManufacturerScalarCallbackTarget, 64) ==
            coreManufacturerScalarCallbackTarget) {
            lm_address_t coreManufacturerScalarCallbackTrampoline = 0;
            if (LM_HookCode(
                    coreManufacturerScalarCallbackTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerScalarCallback),
                    &coreManufacturerScalarCallbackTrampoline)) {
                g_manufacturerScalarCallback =
                    reinterpret_cast<ManufacturerScalarCallbackFn>(
                        coreManufacturerScalarCallbackTrampoline);
                LOGF("[addon] Manufacturer scalar UI-callback trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarCallbackTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarCallbackTrampoline)));
            } else {
                LOGF("[addon] Manufacturer scalar UI-callback trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarCallbackTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer scalar UI-callback signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerScalarCallbackTarget)));
        }

        const lm_address_t coreManufacturerScalarSelectBranchTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerScalarSelectBranchRva);
        if (LM_SigScan(kManufacturerScalarSelectBranchSignature,
                       coreManufacturerScalarSelectBranchTarget, 64) ==
            coreManufacturerScalarSelectBranchTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(
                    coreManufacturerScalarSelectBranchTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerScalarSelectBranch),
                    &trampoline)) {
                g_manufacturerScalarSelectBranch =
                    reinterpret_cast<ManufacturerScalarSelectBranchFn>(
                        trampoline);
                LOGF("[addon] Manufacturer scalar selection-branch trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarSelectBranchTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         trampoline)));
            } else {
                LOGF("[addon] Manufacturer scalar selection-branch trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarSelectBranchTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer scalar selection-branch signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerScalarSelectBranchTarget)));
        }

        const lm_address_t coreManufacturerScalarFallbackTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerScalarFallbackRva);
        if (LM_SigScan(kManufacturerScalarFallbackSignature,
                       coreManufacturerScalarFallbackTarget, 64) ==
            coreManufacturerScalarFallbackTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(
                    coreManufacturerScalarFallbackTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerScalarFallback),
                    &trampoline)) {
                g_manufacturerScalarFallback =
                    reinterpret_cast<ManufacturerScalarFallbackFn>(
                        trampoline);
                LOGF("[addon] Manufacturer scalar fallback-branch trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarFallbackTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         trampoline)));
            } else {
                LOGF("[addon] Manufacturer scalar fallback-branch trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarFallbackTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer scalar fallback-branch signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerScalarFallbackTarget)));
        }

        const lm_address_t coreManufacturerSoloModeGateTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerSoloModeGateRva);
        if (LM_SigScan(kManufacturerSoloModeGateSignature,
                       coreManufacturerSoloModeGateTarget, 64) ==
            coreManufacturerSoloModeGateTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(
                    coreManufacturerSoloModeGateTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerSoloModeGate),
                    &trampoline)) {
                g_manufacturerSoloModeGate =
                    reinterpret_cast<ManufacturerSoloModeGateFn>(trampoline);
                LOGF("[addon] Manufacturer Solo-mode gate trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerSoloModeGateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         trampoline)));
            } else {
                LOGF("[addon] Manufacturer Solo-mode gate trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerSoloModeGateTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer Solo-mode gate signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerSoloModeGateTarget)));
        }

        const lm_address_t coreManufacturerScalarLookupTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerScalarLookupRva);
        if (LM_SigScan(kManufacturerScalarLookupSignature,
                       coreManufacturerScalarLookupTarget, 64) ==
            coreManufacturerScalarLookupTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(
                    coreManufacturerScalarLookupTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerScalarLookup),
                    &trampoline)) {
                g_manufacturerScalarLookup =
                    reinterpret_cast<ManufacturerScalarLookupFn>(trampoline);
                LOGF("[addon] Manufacturer scalar lookup trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarLookupTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         trampoline)));
            } else {
                LOGF("[addon] Manufacturer scalar lookup trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerScalarLookupTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer scalar lookup signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerScalarLookupTarget)));
        }

        const lm_address_t coreManufacturerPairCallbackTarget =
            static_cast<lm_address_t>(module.base + kManufacturerPairCallbackRva);
        if (LM_SigScan(kManufacturerPairCallbackSignature,
                       coreManufacturerPairCallbackTarget, 64) ==
            coreManufacturerPairCallbackTarget) {
            lm_address_t coreManufacturerPairCallbackTrampoline = 0;
            if (LM_HookCode(
                    coreManufacturerPairCallbackTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerPairCallback),
                    &coreManufacturerPairCallbackTrampoline)) {
                g_manufacturerPairCallback =
                    reinterpret_cast<ManufacturerPairCallbackFn>(
                        coreManufacturerPairCallbackTrampoline);
                LOGF("[addon] Manufacturer pair UI-callback trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerPairCallbackTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerPairCallbackTrampoline)));
            } else {
                LOGF("[addon] Manufacturer pair UI-callback trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerPairCallbackTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer pair UI-callback signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerPairCallbackTarget)));
        }

        // Trace the parallel category-based menu builder. Its source array
        // is not the VehicleList table; log its count and whether the ADDON ID
        // is present before it populates the secondary category hierarchy.
        const lm_address_t coreManufacturerSecondaryCatalogBuildTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerSecondaryCatalogBuildRva);
        if (LM_SigScan(kManufacturerSecondaryCatalogBuildSignature,
                       coreManufacturerSecondaryCatalogBuildTarget, 64) ==
            coreManufacturerSecondaryCatalogBuildTarget) {
            lm_address_t coreManufacturerSecondaryCatalogBuildTrampoline = 0;
            if (LM_HookCode(
                    coreManufacturerSecondaryCatalogBuildTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerSecondaryCatalogBuild),
                    &coreManufacturerSecondaryCatalogBuildTrampoline)) {
                g_manufacturerSecondaryCatalogBuild =
                    reinterpret_cast<ManufacturerSecondaryCatalogBuildFn>(
                        coreManufacturerSecondaryCatalogBuildTrampoline);
                LOGF("[addon] Secondary category catalogue lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerSecondaryCatalogBuildTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerSecondaryCatalogBuildTrampoline)));
            } else {
                LOGF("[addon] Secondary category catalogue lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerSecondaryCatalogBuildTarget)));
            }
        } else {
            LOGF("[addon] Secondary category catalogue lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerSecondaryCatalogBuildTarget)));
        }

        // Observe which entries sub_3029D0 activates from the current
        // resource-derived key set. This distinguishes a successful hierarchy
        // insertion from a key that never becomes active/visible in Solo.
        const lm_address_t coreManufacturerGroupMarkTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupMarkRva);
        if (LM_SigScan(kManufacturerGroupMarkSignature,
                       coreManufacturerGroupMarkTarget, 64) ==
            coreManufacturerGroupMarkTarget) {
            lm_address_t coreManufacturerGroupMarkTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupMarkTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupMark),
                            &coreManufacturerGroupMarkTrampoline)) {
                g_manufacturerGroupMark =
                    reinterpret_cast<ManufacturerGroupMarkFn>(
                        coreManufacturerGroupMarkTrampoline);
                LOGF("[addon] ManufacturerGroup active-key marker lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupMarkTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupMarkTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup active-key marker lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupMarkTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup active-key marker lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupMarkTarget)));
        }

        // Trace the exact native resource predicates that reject records
        // before sub_3029D0 marks manufacturer-category keys active.
        const lm_address_t coreManufacturerResourceRecordFilterTarget =
            static_cast<lm_address_t>(
                module.base + kManufacturerResourceRecordFilterRva);
        if (LM_SigScan(kManufacturerResourceRecordFilterSignature,
                       coreManufacturerResourceRecordFilterTarget, 64) ==
            coreManufacturerResourceRecordFilterTarget) {
            lm_address_t coreManufacturerResourceRecordFilterTrampoline = 0;
            if (LM_HookCode(
                    coreManufacturerResourceRecordFilterTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedManufacturerResourceRecordFilter),
                    &coreManufacturerResourceRecordFilterTrampoline)) {
                g_manufacturerResourceRecordFilter =
                    reinterpret_cast<ManufacturerResourceRecordFilterFn>(
                        coreManufacturerResourceRecordFilterTrampoline);
                LOGF("[addon] Manufacturer resource-record predicate reject trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerResourceRecordFilterTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerResourceRecordFilterTrampoline)));
            } else {
                LOGF("[addon] Manufacturer resource-record predicate reject trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreManufacturerResourceRecordFilterTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer resource-record predicate reject trace signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreManufacturerResourceRecordFilterTarget)));
        }

        // Observe the two native notifications that can set the EasyDrive
        // manufacturer-group refresh flag. Keep these probes in lightweight mode
        // so we can identify why Update-A/B never see dirty20 become 1.
        const lm_address_t coreManufacturerGroupDirtyConditionalTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupDirtyConditionalRva);
        if (LM_SigScan(kManufacturerGroupDirtyConditionalSignature,
                       coreManufacturerGroupDirtyConditionalTarget, 64) ==
            coreManufacturerGroupDirtyConditionalTarget) {
            lm_address_t coreManufacturerGroupDirtyConditionalTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupDirtyConditionalTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupDirtyConditional),
                            &coreManufacturerGroupDirtyConditionalTrampoline)) {
                g_manufacturerGroupDirtyConditional =
                    reinterpret_cast<ManufacturerGroupDirtyConditionalFn>(
                        coreManufacturerGroupDirtyConditionalTrampoline);
                LOGF("[addon] ManufacturerGroup conditional-dirty lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtyConditionalTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtyConditionalTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup conditional-dirty lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtyConditionalTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup conditional-dirty lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtyConditionalTarget)));
        }

        const lm_address_t coreManufacturerGroupDirtySetTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupDirtySetRva);
        if (LM_SigScan(kManufacturerGroupDirtySetSignature,
                       coreManufacturerGroupDirtySetTarget, 64) ==
            coreManufacturerGroupDirtySetTarget) {
            lm_address_t coreManufacturerGroupDirtySetTrampoline = 0;
            if (LM_HookCode(coreManufacturerGroupDirtySetTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupDirtySet),
                            &coreManufacturerGroupDirtySetTrampoline)) {
                g_manufacturerGroupDirtySet =
                    reinterpret_cast<ManufacturerGroupDirtySetFn>(
                        coreManufacturerGroupDirtySetTrampoline);
                LOGF("[addon] ManufacturerGroup dirty-set lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtySetTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtySetTrampoline)));
            } else {
                LOGF("[addon] ManufacturerGroup dirty-set lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtySetTarget)));
            }
        } else {
            LOGF("[addon] ManufacturerGroup dirty-set lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerGroupDirtySetTarget)));
        }

        // Trace the native state initializer that computes state+0xE8 by
        // checking for the 0x45D55 component marker. This wrapper deliberately
        // avoids the full resource-candidate scan used by diagnostics mode.
        const lm_address_t coreManufacturerStateInitializeTarget =
            static_cast<lm_address_t>(module.base + kManufacturerStateInitializeRva);
        if (LM_SigScan(kManufacturerStateInitializeSignature,
                       coreManufacturerStateInitializeTarget, 64) ==
            coreManufacturerStateInitializeTarget) {
            lm_address_t coreManufacturerStateInitializeTrampoline = 0;
            if (LM_HookCode(coreManufacturerStateInitializeTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerStateInitializeLightweight),
                            &coreManufacturerStateInitializeTrampoline)) {
                g_manufacturerStateInitialize =
                    reinterpret_cast<ManufacturerStateInitializeFn>(
                        coreManufacturerStateInitializeTrampoline);
                LOGF("[addon] Manufacturer state-initialize lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateInitializeTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateInitializeTrampoline)));
            } else {
                LOGF("[addon] Manufacturer state-initialize lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateInitializeTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer state-initialize lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateInitializeTarget)));
        }

        // Include the context-index/key mapping in lightweight traces. This
        // is the native updater that selects the resource key from the context
        // table before initializing the EasyDrive resource state.
        const lm_address_t coreManufacturerContextUpdateTarget =
            static_cast<lm_address_t>(module.base + kManufacturerContextUpdateRva);
        if (LM_SigScan(kManufacturerContextUpdateSignature,
                       coreManufacturerContextUpdateTarget, 64) ==
            coreManufacturerContextUpdateTarget) {
            lm_address_t coreManufacturerContextUpdateTrampoline = 0;
            if (LM_HookCode(coreManufacturerContextUpdateTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerContextUpdate),
                            &coreManufacturerContextUpdateTrampoline)) {
                g_manufacturerContextUpdate =
                    reinterpret_cast<ManufacturerContextUpdateFn>(
                        coreManufacturerContextUpdateTrampoline);
                LOGF("[addon] Manufacturer context-update lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextUpdateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextUpdateTrampoline)));
            } else {
                LOGF("[addon] Manufacturer context-update lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextUpdateTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer context-update lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextUpdateTarget)));
        }

        const lm_address_t coreManufacturerContextSelectTarget =
            static_cast<lm_address_t>(module.base + kManufacturerContextSelectRva);
        if (LM_SigScan(kManufacturerContextSelectSignature,
                       coreManufacturerContextSelectTarget, 64) ==
            coreManufacturerContextSelectTarget) {
            lm_address_t coreManufacturerContextSelectTrampoline = 0;
            if (LM_HookCode(coreManufacturerContextSelectTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerContextSelect),
                            &coreManufacturerContextSelectTrampoline)) {
                g_manufacturerContextSelect =
                    reinterpret_cast<ManufacturerContextSelectFn>(
                        coreManufacturerContextSelectTrampoline);
                LOGF("[addon] Manufacturer context-source lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextSelectTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextSelectTrampoline)));
            } else {
                LOGF("[addon] Manufacturer context-source lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextSelectTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer context-source lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerContextSelectTarget)));
        }

        const lm_address_t coreManufacturerStateEnableTarget =
            static_cast<lm_address_t>(module.base + kManufacturerGroupStateEnableRva);
        if (LM_SigScan(kManufacturerGroupStateEnableSignature,
                       coreManufacturerStateEnableTarget, 64) ==
            coreManufacturerStateEnableTarget) {
            lm_address_t coreManufacturerStateEnableTrampoline = 0;
            if (LM_HookCode(coreManufacturerStateEnableTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerGroupStateEnable),
                            &coreManufacturerStateEnableTrampoline)) {
                g_manufacturerGroupStateEnable =
                    reinterpret_cast<ManufacturerGroupStateEnableFn>(
                        coreManufacturerStateEnableTrampoline);
                LOGF("[addon] Manufacturer state-enable lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateEnableTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateEnableTrampoline)));
            } else {
                LOGF("[addon] Manufacturer state-enable lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateEnableTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer state-enable lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerStateEnableTarget)));
        }

        // Observe entry into the EasyDrive resource-refresh routine itself.
        const lm_address_t coreManufacturerResourceRefreshTarget =
            static_cast<lm_address_t>(module.base + kManufacturerResourceRefreshRva);
        if (LM_SigScan(kManufacturerResourceRefreshSignature,
                       coreManufacturerResourceRefreshTarget, 64) ==
            coreManufacturerResourceRefreshTarget) {
            lm_address_t coreManufacturerResourceRefreshTrampoline = 0;
            if (LM_HookCode(coreManufacturerResourceRefreshTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerResourceRefresh),
                            &coreManufacturerResourceRefreshTrampoline)) {
                g_manufacturerResourceRefresh =
                    reinterpret_cast<ManufacturerResourceRefreshFn>(
                        coreManufacturerResourceRefreshTrampoline);
                LOGF("[addon] Manufacturer resource-refresh lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceRefreshTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceRefreshTrampoline)));
            } else {
                LOGF("[addon] Manufacturer resource-refresh lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceRefreshTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer resource-refresh lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceRefreshTarget)));
        }

        // Trace the sibling-resource selector used by sub_30BAA0. The hook
        // itself filters to those two call sites in lightweight mode, so the
        // bounded descriptor scan runs only during an EasyDrive refresh.
        const lm_address_t coreManufacturerResourceSelectTarget =
            static_cast<lm_address_t>(module.base + kManufacturerResourceSelectRva);
        if (LM_SigScan(kManufacturerResourceSelectSignature,
                       coreManufacturerResourceSelectTarget, 64) ==
            coreManufacturerResourceSelectTarget) {
            lm_address_t coreManufacturerResourceSelectTrampoline = 0;
            if (LM_HookCode(coreManufacturerResourceSelectTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerResourceSelect),
                            &coreManufacturerResourceSelectTrampoline)) {
                g_manufacturerResourceSelect =
                    reinterpret_cast<ManufacturerResourceSelectFn>(
                        coreManufacturerResourceSelectTrampoline);
                LOGF("[addon] Manufacturer resource-select lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceSelectTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceSelectTrampoline)));
            } else {
                LOGF("[addon] Manufacturer resource-select lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceSelectTarget)));
            }
        } else {
            LOGF("[addon] Manufacturer resource-select lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerResourceSelectTarget)));
        }


        const lm_address_t vehicleDescriptorCatalogLoadTarget =
            static_cast<lm_address_t>(module.base + kVehicleDescriptorCatalogLoadRva);
        if (LM_SigScan(kVehicleDescriptorCatalogLoadSignature,
                       vehicleDescriptorCatalogLoadTarget, 64) ==
            vehicleDescriptorCatalogLoadTarget) {
            lm_address_t vehicleDescriptorCatalogLoadTrampoline = 0;
            if (LM_HookCode(
                    vehicleDescriptorCatalogLoadTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedVehicleDescriptorCatalogLoad),
                    &vehicleDescriptorCatalogLoadTrampoline)) {
                g_vehicleDescriptorCatalogLoad =
                    reinterpret_cast<VehicleDescriptorCatalogLoadFn>(
                        vehicleDescriptorCatalogLoadTrampoline);
                LOGF("[addon] vehicle-descriptor catalog passive trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         vehicleDescriptorCatalogLoadTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         vehicleDescriptorCatalogLoadTrampoline)));
            } else {
                LOGF("[addon] vehicle-descriptor catalog passive trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         vehicleDescriptorCatalogLoadTarget)));
            }
        } else {
            LOGF("[addon] vehicle-descriptor catalog signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleDescriptorCatalogLoadTarget)));
        }

        const lm_address_t coreEasyDriveSoloPopulateTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveSoloPopulateRva);
        if (LM_SigScan(kEasyDriveSoloPopulateSignature,
                       coreEasyDriveSoloPopulateTarget, 64) ==
            coreEasyDriveSoloPopulateTarget) {
            lm_address_t coreEasyDriveSoloPopulateTrampoline = 0;
            if (LM_HookCode(
                    coreEasyDriveSoloPopulateTarget,
                    reinterpret_cast<lm_address_t>(&HookedEasyDriveSoloPopulate),
                    &coreEasyDriveSoloPopulateTrampoline)) {
                g_easyDriveSoloPopulate =
                    reinterpret_cast<EasyDriveSoloPopulateFn>(
                        coreEasyDriveSoloPopulateTrampoline);
                LOGF("[addon] EasyDrive Solo descriptor-population trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreEasyDriveSoloPopulateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreEasyDriveSoloPopulateTrampoline)));
            } else {
                LOGF("[addon] EasyDrive Solo descriptor-population trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreEasyDriveSoloPopulateTarget)));
            }
        } else {
            LOGF("[addon] EasyDrive Solo descriptor-population signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreEasyDriveSoloPopulateTarget)));
        }

        const lm_address_t easyDriveModelSelectTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveModelSelectRva);
        if (LM_SigScan(kEasyDriveModelSelectSignature,easyDriveModelSelectTarget,64)==easyDriveModelSelectTarget) {
            lm_address_t trampoline=0;
            if (LM_HookCode(easyDriveModelSelectTarget,reinterpret_cast<lm_address_t>(&HookedEasyDriveModelSelect),&trampoline)) {
                g_easyDriveModelSelect=reinterpret_cast<EasyDriveModelSelectFn>(trampoline);
                LOGF("[addon] EasyDrive model-selection trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelSelectTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else LOGF("[addon] EasyDrive model-selection trace installation failed at %p",
                        reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelSelectTarget)));
        } else LOGF("[addon] EasyDrive model-selection signature mismatch at %p",
                    reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelSelectTarget)));

        if (kEnableCarSwapActionTrace) {
        // Trace EasyDrive's click dispatcher. sub_80E7A0 is not the CarSwap HSM
        // dispatcher: it decodes EasyDrive events and routes child selection.
        const lm_address_t easyDriveEventDispatchTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveEventDispatchRva);
        if (LM_SigScan(kEasyDriveEventDispatchSignature,
                       easyDriveEventDispatchTarget, 64) ==
            easyDriveEventDispatchTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(easyDriveEventDispatchTarget,
                            reinterpret_cast<lm_address_t>(&HookedEasyDriveEventDispatch),
                            &trampoline)) {
                g_easyDriveEventDispatch =
                    reinterpret_cast<EasyDriveEventDispatchFn>(trampoline);
                LOGF("[addon] EasyDrive action-event trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveEventDispatchTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] EasyDrive action-event trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveEventDispatchTarget)));
            }
        } else {
            LOGF("[addon] EasyDrive action-event signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveEventDispatchTarget)));
        }

        const lm_address_t easyDriveChildSelectTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveChildSelectRva);
        if (LM_SigScan(kEasyDriveChildSelectSignature,
                       easyDriveChildSelectTarget, 64) ==
            easyDriveChildSelectTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(easyDriveChildSelectTarget,
                            reinterpret_cast<lm_address_t>(&HookedEasyDriveChildSelect),
                            &trampoline)) {
                g_easyDriveChildSelect =
                    reinterpret_cast<EasyDriveChildSelectFn>(trampoline);
                LOGF("[addon] EasyDrive child-selection trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveChildSelectTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] EasyDrive child-selection trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveChildSelectTarget)));
            }
        } else {
            LOGF("[addon] EasyDrive child-selection signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveChildSelectTarget)));
        }

        const lm_address_t easyDriveSelectedChildActivateTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveSelectedChildActivateRva);
        if (LM_SigScan(kEasyDriveSelectedChildActivateSignature,
                       easyDriveSelectedChildActivateTarget, 64) ==
            easyDriveSelectedChildActivateTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(
                    easyDriveSelectedChildActivateTarget,
                    reinterpret_cast<lm_address_t>(&HookedEasyDriveSelectedChildActivate),
                    &trampoline)) {
                g_easyDriveSelectedChildActivate =
                    reinterpret_cast<EasyDriveSelectedChildActivateFn>(trampoline);
                LOGF("[addon] EasyDrive selected-child activation trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         easyDriveSelectedChildActivateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] EasyDrive selected-child activation trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         easyDriveSelectedChildActivateTarget)));
            }
        } else {
            LOGF("[addon] EasyDrive selected-child activation signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     easyDriveSelectedChildActivateTarget)));
        }

        // Trace HSM callback names to identify which event handles each livery selection.
        const lm_address_t carSwapEventDispatchTarget =
            static_cast<lm_address_t>(module.base + kCarSwapEventDispatchRva);
        if (LM_SigScan(kCarSwapEventDispatchSignature, carSwapEventDispatchTarget, 64) ==
            carSwapEventDispatchTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapEventDispatchTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapEventDispatch),
                            &trampoline)) {
                g_carSwapEventDispatch = reinterpret_cast<CarSwapEventDispatchFn>(trampoline);
                LOGF("[addon] CarSwap event-dispatch trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapEventDispatchTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap event-dispatch trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapEventDispatchTarget)));
            }
        } else {
            LOGF("[addon] CarSwap event-dispatch signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapEventDispatchTarget)));
        }

        // This observer snapshots many HSM fields on every game tick. Keep it
        // strictly opt-in: it is not part of the functional no-spot CarSwap path.
        if (kEnableCarSwapDetailedTracing) {
            const lm_address_t carSwapStateMachineTickTarget =
                static_cast<lm_address_t>(module.base + kCarSwapStateMachineTickRva);
            if (LM_SigScan(kCarSwapStateMachineTickSignature,
                           carSwapStateMachineTickTarget, 64) ==
                carSwapStateMachineTickTarget) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(
                        carSwapStateMachineTickTarget,
                        reinterpret_cast<lm_address_t>(&HookedCarSwapStateMachineTick),
                        &trampoline)) {
                    g_carSwapStateMachineTick =
                        reinterpret_cast<CarSwapStateMachineTickFn>(trampoline);
                    LOGF("[addon] CarSwap state-machine tick diagnostic installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(
                             carSwapStateMachineTickTarget)),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                } else {
                    LOGF("[addon] CarSwap state-machine tick diagnostic installation failed at %p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(
                             carSwapStateMachineTickTarget)));
                }
            } else {
                LOGF("[addon] CarSwap state-machine tick diagnostic signature mismatch at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapStateMachineTickTarget)));
            }
        }

        }

        if (kEnableCarSwapDetailedTracing) {
        // Capture async GetJackspotData request/result transitions, not every tick.
        const lm_address_t carSwapJackspotDataTickTarget =
            static_cast<lm_address_t>(module.base + kCarSwapJackspotDataTickRva);
        if (LM_SigScan(kCarSwapJackspotDataTickSignature,
                       carSwapJackspotDataTickTarget, 64) ==
            carSwapJackspotDataTickTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapJackspotDataTickTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapJackspotDataTick),
                            &trampoline)) {
                g_carSwapJackspotDataTick =
                    reinterpret_cast<CarSwapJackspotDataTickFn>(trampoline);
                LOGF("[addon] CarSwap Jackspot-data tick trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapJackspotDataTickTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap Jackspot-data tick trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapJackspotDataTickTarget)));
            }
        } else {
            LOGF("[addon] CarSwap Jackspot-data tick signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     carSwapJackspotDataTickTarget)));
        }

        // Observe the type-24 phase-completion records emitted by sub_761D70.
        const lm_address_t carSwapPhaseEventAppendTarget =
            static_cast<lm_address_t>(module.base + kCarSwapPhaseEventAppendRva);
        if (LM_SigScan(kCarSwapPhaseEventAppendSignature,
                       carSwapPhaseEventAppendTarget, 64) ==
            carSwapPhaseEventAppendTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapPhaseEventAppendTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapPhaseEventAppend),
                            &trampoline)) {
                g_carSwapPhaseEventAppend =
                    reinterpret_cast<CarSwapPhaseEventAppendFn>(trampoline);
                LOGF("[addon] CarSwap event-24 append trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapPhaseEventAppendTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap event-24 append trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapPhaseEventAppendTarget)));
            }
        } else {
            LOGF("[addon] CarSwap event-24 append signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     carSwapPhaseEventAppendTarget)));
        }

        // sub_844660 packages a type-11 record with target/value fields.
        const lm_address_t carSwapEvent11NotifyTarget =
            static_cast<lm_address_t>(module.base + kCarSwapEvent11NotifyRva);
        if (LM_SigScan(kCarSwapEvent11NotifySignature,
                       carSwapEvent11NotifyTarget, 64) ==
            carSwapEvent11NotifyTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapEvent11NotifyTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapEvent11Notify),
                            &trampoline)) {
                g_carSwapEvent11Notify =
                    reinterpret_cast<CarSwapEvent11NotifyFn>(trampoline);
                LOGF("[addon] CarSwap event-11 notify trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapEvent11NotifyTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap event-11 notify trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapEvent11NotifyTarget)));
            }
        } else {
            LOGF("[addon] CarSwap event-11 notify signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     carSwapEvent11NotifyTarget)));
        }

        // sub_8017F0 is the alternate known path that also publishes a CarSwap key.
        const lm_address_t carSwapAlternateTarget =
            static_cast<lm_address_t>(module.base + kCarSwapAlternateTargetRva);
        if (LM_SigScan(kCarSwapAlternateTargetSignature, carSwapAlternateTarget, 64) ==
            carSwapAlternateTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapAlternateTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapAlternateTarget),
                            &trampoline)) {
                g_carSwapAlternateTarget = reinterpret_cast<CarSwapAlternateTargetFn>(trampoline);
                LOGF("[addon] CarSwap alternate-target trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapAlternateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap alternate-target trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapAlternateTarget)));
            }
        } else {
            LOGF("[addon] CarSwap alternate-target signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapAlternateTarget)));
        }

        const lm_address_t carSwapCandidateEligibilityTarget =
            static_cast<lm_address_t>(module.base + kCarSwapCandidateEligibilityRva);
        if (LM_SigScan(kCarSwapCandidateEligibilitySignature,
                       carSwapCandidateEligibilityTarget, 64) ==
            carSwapCandidateEligibilityTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapCandidateEligibilityTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapCandidateEligibility),
                            &trampoline)) {
                g_carSwapCandidateEligibility =
                    reinterpret_cast<CarSwapCandidateEligibilityFn>(trampoline);
                LOGF("[addon] CarSwap candidate trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateEligibilityTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap candidate trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateEligibilityTarget)));
            }
        } else {
            LOGF("[addon] CarSwap candidate signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateEligibilityTarget)));
        }

        const lm_address_t carSwapCandidateBuildTarget =
            static_cast<lm_address_t>(module.base + kCarSwapCandidateBuildRva);
        if (LM_SigScan(kCarSwapCandidateBuildSignature,
                       carSwapCandidateBuildTarget, 64) == carSwapCandidateBuildTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapCandidateBuildTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapCandidateBuild),
                            &trampoline)) {
                g_carSwapCandidateBuild = reinterpret_cast<CarSwapCandidateBuildFn>(trampoline);
                LOGF("[addon] CarSwap candidate-row build trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateBuildTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap candidate-row build trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateBuildTarget)));
            }
        } else {
            LOGF("[addon] CarSwap candidate-row build signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateBuildTarget)));
        }

        const lm_address_t carSwapJackspotLookupTarget =
            static_cast<lm_address_t>(module.base + kCarSwapJackspotLookupRva);
        if (LM_SigScan(kCarSwapJackspotLookupSignature,
                       carSwapJackspotLookupTarget, 64) ==
            carSwapJackspotLookupTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapJackspotLookupTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapJackspotLookup),
                            &trampoline)) {
                g_carSwapJackspotLookup =
                    reinterpret_cast<CarSwapJackspotLookupFn>(trampoline);
                LOGF("[addon] CarSwap Jackspots-map trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotLookupTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap Jackspots-map trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotLookupTarget)));
            }
        } else {
            LOGF("[addon] CarSwap Jackspots-map signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotLookupTarget)));
        }

        const lm_address_t carSwapCandidateUpdateTarget =
            static_cast<lm_address_t>(module.base + kCarSwapCandidateUpdateRva);
        if (LM_SigScan(kCarSwapCandidateUpdateSignature,
                       carSwapCandidateUpdateTarget, 64) ==
            carSwapCandidateUpdateTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapCandidateUpdateTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapCandidateUpdate),
                            &trampoline)) {
                g_carSwapCandidateUpdate =
                    reinterpret_cast<CarSwapCandidateUpdateFn>(trampoline);
                LOGF("[addon] CarSwap zero-spatial candidate-update trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateUpdateTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap candidate-update trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateUpdateTarget)));
            }
        } else {
            LOGF("[addon] CarSwap candidate-update signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateUpdateTarget)));
        }

        const lm_address_t carSwapIsJackspotFoundTarget =
            static_cast<lm_address_t>(module.base + kCarSwapIsJackspotFoundRva);
        if (LM_SigScan(kCarSwapIsJackspotFoundSignature,
                       carSwapIsJackspotFoundTarget, 64) ==
            carSwapIsJackspotFoundTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapIsJackspotFoundTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapIsJackspotFound),
                            &trampoline)) {
                g_carSwapIsJackspotFound =
                    reinterpret_cast<CarSwapIsJackspotFoundFn>(trampoline);
                LOGF("[addon] CarSwap IsSwapSpotFound trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapIsJackspotFoundTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap IsSwapSpotFound trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapIsJackspotFoundTarget)));
            }
        } else {
            LOGF("[addon] CarSwap IsSwapSpotFound signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapIsJackspotFoundTarget)));
        }

        const lm_address_t carSwapJackspotDataLookupTarget =
            static_cast<lm_address_t>(module.base + kCarSwapJackspotDataLookupRva);
        if (LM_SigScan(kCarSwapJackspotDataLookupSignature,
                       carSwapJackspotDataLookupTarget, 64) ==
            carSwapJackspotDataLookupTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapJackspotDataLookupTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapJackspotDataLookup),
                            &trampoline)) {
                g_carSwapJackspotDataLookup =
                    reinterpret_cast<CarSwapJackspotDataLookupFn>(trampoline);
                LOGF("[addon] CarSwap Jackspot-data trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataLookupTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap Jackspot-data trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataLookupTarget)));
            }
        } else {
            LOGF("[addon] CarSwap Jackspot-data signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataLookupTarget)));
        }

        }



        // Targeted Jack Spot diagnostics. Keep the high-frequency candidate-update
        // and whole-HSM tick observers disabled; these four hooks only cover the
        // Jack Spot lookup / data-request path used by a physical swap location.
        if (kEnableCarSwapJackspotDiagnostics && !kEnableCarSwapDetailedTracing) {
            const lm_address_t carSwapJackspotLookupTarget =
                static_cast<lm_address_t>(module.base + kCarSwapJackspotLookupRva);
            if (LM_SigScan(kCarSwapJackspotLookupSignature,
                           carSwapJackspotLookupTarget, 64) == carSwapJackspotLookupTarget) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(carSwapJackspotLookupTarget,
                                reinterpret_cast<lm_address_t>(&HookedCarSwapJackspotLookup),
                                &trampoline)) {
                    g_carSwapJackspotLookup =
                        reinterpret_cast<CarSwapJackspotLookupFn>(trampoline);
                    LOGF("[addon] targeted CarSwap Jack Spot map trace installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotLookupTarget)),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                } else {
                    LOGF("[addon] targeted CarSwap Jack Spot map trace installation failed at %p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotLookupTarget)));
                }
            } else {
                LOGF("[addon] targeted CarSwap Jack Spot map signature mismatch at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotLookupTarget)));
            }

            const lm_address_t carSwapIsJackspotFoundTarget =
                static_cast<lm_address_t>(module.base + kCarSwapIsJackspotFoundRva);
            if (LM_SigScan(kCarSwapIsJackspotFoundSignature,
                           carSwapIsJackspotFoundTarget, 64) == carSwapIsJackspotFoundTarget) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(carSwapIsJackspotFoundTarget,
                                reinterpret_cast<lm_address_t>(&HookedCarSwapIsJackspotFound),
                                &trampoline)) {
                    g_carSwapIsJackspotFound =
                        reinterpret_cast<CarSwapIsJackspotFoundFn>(trampoline);
                    LOGF("[addon] targeted CarSwap Jack Spot presence trace installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapIsJackspotFoundTarget)),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                } else {
                    LOGF("[addon] targeted CarSwap Jack Spot presence trace installation failed at %p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapIsJackspotFoundTarget)));
                }
            } else {
                LOGF("[addon] targeted CarSwap Jack Spot presence signature mismatch at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapIsJackspotFoundTarget)));
            }

            const lm_address_t carSwapJackspotDataLookupTarget =
                static_cast<lm_address_t>(module.base + kCarSwapJackspotDataLookupRva);
            if (LM_SigScan(kCarSwapJackspotDataLookupSignature,
                           carSwapJackspotDataLookupTarget, 64) == carSwapJackspotDataLookupTarget) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(carSwapJackspotDataLookupTarget,
                                reinterpret_cast<lm_address_t>(&HookedCarSwapJackspotDataLookup),
                                &trampoline)) {
                    g_carSwapJackspotDataLookup =
                        reinterpret_cast<CarSwapJackspotDataLookupFn>(trampoline);
                    LOGF("[addon] targeted CarSwap Jack Spot data trace installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataLookupTarget)),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                } else {
                    LOGF("[addon] targeted CarSwap Jack Spot data trace installation failed at %p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataLookupTarget)));
                }
            } else {
                LOGF("[addon] targeted CarSwap Jack Spot data signature mismatch at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataLookupTarget)));
            }

            const lm_address_t carSwapJackspotDataTickTarget =
                static_cast<lm_address_t>(module.base + kCarSwapJackspotDataTickRva);
            if (LM_SigScan(kCarSwapJackspotDataTickSignature,
                           carSwapJackspotDataTickTarget, 64) == carSwapJackspotDataTickTarget) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(carSwapJackspotDataTickTarget,
                                reinterpret_cast<lm_address_t>(&HookedCarSwapJackspotDataTick),
                                &trampoline)) {
                    g_carSwapJackspotDataTick =
                        reinterpret_cast<CarSwapJackspotDataTickFn>(trampoline);
                    LOGF("[addon] targeted CarSwap Jack Spot async-data trace installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataTickTarget)),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                } else {
                    LOGF("[addon] targeted CarSwap Jack Spot async-data trace installation failed at %p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataTickTarget)));
                }
            } else {
                LOGF("[addon] targeted CarSwap Jack Spot async-data signature mismatch at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapJackspotDataTickTarget)));
            }

            // The previous log confirms Jack Spot lookups/data succeed, then
            // execution proceeds into ADDON resource loading. Trace only a
            // bounded window of the CarSwap HSM while an ADDON is selected,
            // including the state immediately before the native tick.
            const lm_address_t carSwapStateMachineTickTarget =
                static_cast<lm_address_t>(module.base + kCarSwapStateMachineTickRva);
            if (LM_SigScan(kCarSwapStateMachineTickSignature,
                           carSwapStateMachineTickTarget, 64) ==
                carSwapStateMachineTickTarget) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(
                        carSwapStateMachineTickTarget,
                        reinterpret_cast<lm_address_t>(&HookedCarSwapStateMachineTick),
                        &trampoline)) {
                    g_carSwapStateMachineTick =
                        reinterpret_cast<CarSwapStateMachineTickFn>(trampoline);
                    LOGF("[addon] targeted CarSwap HSM state-transition trace installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(
                             carSwapStateMachineTickTarget)),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                } else {
                    LOGF("[addon] targeted CarSwap HSM state-transition trace installation failed at %p",
                         reinterpret_cast<void*>(static_cast<uintptr_t>(
                             carSwapStateMachineTickTarget)));
                }
            } else {
                LOGF("[addon] targeted CarSwap HSM state-transition signature mismatch at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         carSwapStateMachineTickTarget)));
            }
        }

        // Functional Solo ADDON path. These hooks run only on candidate-table
        // construction, selection, transition start, cleanup and explicit
        // Set Destination. No per-tick CarSwap functions are hooked here.
        const lm_address_t carSwapTargetSetTarget =
            static_cast<lm_address_t>(module.base + kCarSwapTargetSetRva);
        if (LM_SigScan(kCarSwapTargetSetSignature,
                       carSwapTargetSetTarget, 64) == carSwapTargetSetTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapTargetSetTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapTargetSet),
                            &trampoline)) {
                g_carSwapTargetSet = reinterpret_cast<CarSwapTargetSetFn>(trampoline);
                LOGF("[addon] CarSwap ADDON selection hook installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapTargetSetTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap ADDON selection hook installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapTargetSetTarget)));
            }
        } else {
            LOGF("[addon] CarSwap ADDON selection signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapTargetSetTarget)));
        }

        const lm_address_t carSwapCandidateTableBuildTarget =
            static_cast<lm_address_t>(module.base + kCarSwapCandidateTableBuildRva);
        if (LM_SigScan(kCarSwapCandidateTableBuildSignature,
                       carSwapCandidateTableBuildTarget, 64) ==
            carSwapCandidateTableBuildTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapCandidateTableBuildTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapCandidateTableBuild),
                            &trampoline)) {
                g_carSwapCandidateTableBuild =
                    reinterpret_cast<CarSwapCandidateTableBuildFn>(trampoline);
                LOGF("[addon] CarSwap ADDON candidate-table hook installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateTableBuildTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap ADDON candidate-table hook installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateTableBuildTarget)));
            }
        } else {
            LOGF("[addon] CarSwap ADDON candidate-table signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateTableBuildTarget)));
        }

        const lm_address_t carSwapTransitionBeginTarget =
            static_cast<lm_address_t>(module.base + kCarSwapTransitionBeginRva);
        if (LM_SigScan(kCarSwapTransitionBeginSignature,
                       carSwapTransitionBeginTarget, 64) ==
            carSwapTransitionBeginTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapTransitionBeginTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapTransitionBegin),
                            &trampoline)) {
                g_carSwapTransitionBegin =
                    reinterpret_cast<CarSwapTransitionBeginFn>(trampoline);
                LOGF("[addon] CarSwap ADDON transition hook installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapTransitionBeginTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap ADDON transition hook installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapTransitionBeginTarget)));
            }
        } else {
            LOGF("[addon] CarSwap ADDON transition signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapTransitionBeginTarget)));
        }

        const lm_address_t carSwapCandidateCleanupTarget =
            static_cast<lm_address_t>(module.base + kCarSwapCandidateCleanupRva);
        if (LM_SigScan(kCarSwapCandidateCleanupSignature,
                       carSwapCandidateCleanupTarget, 64) ==
            carSwapCandidateCleanupTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapCandidateCleanupTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapCandidateCleanup),
                            &trampoline)) {
                g_carSwapCandidateCleanup =
                    reinterpret_cast<CarSwapCandidateCleanupFn>(trampoline);
                LOGF("[addon] CarSwap ADDON cleanup guard installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateCleanupTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap ADDON cleanup guard installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateCleanupTarget)));
            }
        } else {
            LOGF("[addon] CarSwap ADDON cleanup signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapCandidateCleanupTarget)));
        }

        const lm_address_t carSwapUsedSpotBeforeTarget =
            static_cast<lm_address_t>(module.base + kCarSwapUsedSpotBeforeRva);
        if (LM_SigScan(kCarSwapUsedSpotBeforeSignature,
                       carSwapUsedSpotBeforeTarget, 64) ==
            carSwapUsedSpotBeforeTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(carSwapUsedSpotBeforeTarget,
                            reinterpret_cast<lm_address_t>(&HookedCarSwapUsedSpotBefore),
                            &trampoline)) {
                g_carSwapUsedSpotBefore =
                    reinterpret_cast<CarSwapUsedSpotBeforeFn>(trampoline);
                LOGF("[addon] CarSwap ADDON no-spot null guard installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapUsedSpotBeforeTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] CarSwap ADDON no-spot null-guard installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapUsedSpotBeforeTarget)));
            }
        } else {
            LOGF("[addon] CarSwap ADDON no-spot null-guard signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(carSwapUsedSpotBeforeTarget)));
        }

        const lm_address_t easyDriveSetDestinationTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveSetDestinationRva);
        if (LM_SigScan(kEasyDriveSetDestinationSignature,
                       easyDriveSetDestinationTarget, 64) ==
            easyDriveSetDestinationTarget) {
            lm_address_t trampoline = 0;
            if (LM_HookCode(easyDriveSetDestinationTarget,
                            reinterpret_cast<lm_address_t>(&HookedEasyDriveSetDestination),
                            &trampoline)) {
                g_easyDriveSetDestination =
                    reinterpret_cast<EasyDriveSetDestinationFn>(trampoline);
                LOGF("[addon] EasyDrive ADDON Set Destination guard installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveSetDestinationTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else {
                LOGF("[addon] EasyDrive ADDON Set Destination guard installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveSetDestinationTarget)));
            }
        } else {
            LOGF("[addon] EasyDrive ADDON Set Destination guard signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveSetDestinationTarget)));
        }

        // CarSwap hot-path rates were captured in the diagnostic log. Do not install
        // wrappers on these per-candidate/per-tick functions in normal builds.

        const lm_address_t easyDriveModelStateInitTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveModelStateInitRva);
        if (LM_SigScan(kEasyDriveModelStateInitSignature,easyDriveModelStateInitTarget,64)==easyDriveModelStateInitTarget) {
            lm_address_t trampoline=0;
            if (LM_HookCode(easyDriveModelStateInitTarget,reinterpret_cast<lm_address_t>(&HookedEasyDriveModelStateInit),&trampoline)) {
                g_easyDriveModelStateInit=reinterpret_cast<EasyDriveModelStateInitFn>(trampoline);
                LOGF("[addon] EasyDrive model-state initialization trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelStateInitTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else LOGF("[addon] EasyDrive model-state initialization trace installation failed at %p",
                        reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelStateInitTarget)));
        } else LOGF("[addon] EasyDrive model-state initialization signature mismatch at %p",
                    reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelStateInitTarget)));

        const lm_address_t easyDriveModelStateResolveTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveModelStateResolveRva);
        if (LM_SigScan(kEasyDriveModelStateResolveSignature,easyDriveModelStateResolveTarget,64)==easyDriveModelStateResolveTarget) {
            lm_address_t trampoline=0;
            if (LM_HookCode(easyDriveModelStateResolveTarget,reinterpret_cast<lm_address_t>(&HookedEasyDriveModelStateResolve),&trampoline)) {
                g_easyDriveModelStateResolve=reinterpret_cast<EasyDriveModelStateResolveFn>(trampoline);
                LOGF("[addon] EasyDrive model-state resolver trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelStateResolveTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else LOGF("[addon] EasyDrive model-state resolver trace installation failed at %p",
                        reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelStateResolveTarget)));
        } else LOGF("[addon] EasyDrive model-state resolver signature mismatch at %p",
                    reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveModelStateResolveTarget)));

        const lm_address_t easyDriveResourceRecordFindTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveResourceRecordFindRva);
        if (LM_SigScan(kEasyDriveResourceRecordFindSignature,easyDriveResourceRecordFindTarget,64)==easyDriveResourceRecordFindTarget) {
            lm_address_t trampoline=0;
            if (LM_HookCode(easyDriveResourceRecordFindTarget,reinterpret_cast<lm_address_t>(&HookedEasyDriveResourceRecordFind),&trampoline)) {
                g_easyDriveResourceRecordFind=reinterpret_cast<EasyDriveResourceRecordFindFn>(trampoline);
                LOGF("[addon] EasyDrive resource-record lookup trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveResourceRecordFindTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
            } else LOGF("[addon] EasyDrive resource-record lookup trace installation failed at %p",
                        reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveResourceRecordFindTarget)));
        } else LOGF("[addon] EasyDrive resource-record lookup signature mismatch at %p",
                    reinterpret_cast<void*>(static_cast<uintptr_t>(easyDriveResourceRecordFindTarget)));

        const lm_address_t coreEasyDriveManufacturerListBuildTarget =
            static_cast<lm_address_t>(module.base + kEasyDriveManufacturerListBuildRva);
        if (LM_SigScan(kEasyDriveManufacturerListBuildSignature,
                       coreEasyDriveManufacturerListBuildTarget, 64) ==
            coreEasyDriveManufacturerListBuildTarget) {
            lm_address_t coreEasyDriveManufacturerListBuildTrampoline = 0;
            if (LM_HookCode(
                    coreEasyDriveManufacturerListBuildTarget,
                    reinterpret_cast<lm_address_t>(
                        &HookedEasyDriveManufacturerListBuild),
                    &coreEasyDriveManufacturerListBuildTrampoline)) {
                g_easyDriveManufacturerListBuild =
                    reinterpret_cast<EasyDriveManufacturerListBuildFn>(
                        coreEasyDriveManufacturerListBuildTrampoline);
                LOGF("[addon] EasyDrive Manufacturers collection passive trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreEasyDriveManufacturerListBuildTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreEasyDriveManufacturerListBuildTrampoline)));
            } else {
                LOGF("[addon] EasyDrive Manufacturers collection passive trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(
                         coreEasyDriveManufacturerListBuildTarget)));
            }
        } else {
            LOGF("[addon] EasyDrive Manufacturers collection signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     coreEasyDriveManufacturerListBuildTarget)));
        }

        const lm_address_t coreManufacturerCatalogBuildTarget =
            static_cast<lm_address_t>(module.base + kManufacturerCatalogBuildRva);
        if (LM_SigScan(kManufacturerCatalogBuildSignature,
                       coreManufacturerCatalogBuildTarget, 64) ==
            coreManufacturerCatalogBuildTarget) {
            lm_address_t coreManufacturerCatalogBuildTrampoline = 0;
            if (LM_HookCode(coreManufacturerCatalogBuildTarget,
                            reinterpret_cast<lm_address_t>(&HookedManufacturerCatalogBuild),
                            &coreManufacturerCatalogBuildTrampoline)) {
                g_manufacturerCatalogBuild =
                    reinterpret_cast<ManufacturerCatalogBuildFn>(
                        coreManufacturerCatalogBuildTrampoline);
                LOGF("[addon] Solo manufacturer-catalogue builder lightweight trace installed target=%p trampoline=%p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerCatalogBuildTarget)),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerCatalogBuildTrampoline)));
            } else {
                LOGF("[addon] Solo manufacturer-catalogue builder lightweight trace installation failed at %p",
                     reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerCatalogBuildTarget)));
            }
        } else {
            LOGF("[addon] Solo manufacturer-catalogue builder lightweight signature mismatch at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(coreManufacturerCatalogBuildTarget)));
        }

    // Trace the Solo menu's two resource-derived candidate checks and the exact    // Trace the secondary Scaleform vehicle-list builder. This is observational:
    // it preserves native output and records whether Test Car is present in its rows.
    const lm_address_t vehicleSelectionListBuildTarget =
        static_cast<lm_address_t>(module.base + kVehicleSelectionListBuildRva);
    if (LM_SigScan(kVehicleSelectionListBuildSignature,
                   vehicleSelectionListBuildTarget, 64) ==
        vehicleSelectionListBuildTarget) {
        lm_address_t vehicleSelectionListBuildTrampoline = 0;
        if (LM_HookCode(vehicleSelectionListBuildTarget,
                        reinterpret_cast<lm_address_t>(&HookedVehicleSelectionListBuild),
                        &vehicleSelectionListBuildTrampoline)) {
            g_vehicleSelectionListBuild =
                reinterpret_cast<VehicleSelectionListBuildFn>(
                    vehicleSelectionListBuildTrampoline);
            LOGF("[addon] Secondary vehicle-selection list trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleSelectionListBuildTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleSelectionListBuildTrampoline)));
        } else {
            LOGF("[addon] Secondary vehicle-selection list trace installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleSelectionListBuildTarget)));
        }
    } else {
        LOGF("[addon] Secondary vehicle-selection list trace signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(vehicleSelectionListBuildTarget)));
    }


    // Trace the Solo candidate marker-list builder without changing its output.
    const lm_address_t soloMarkerListBuildTarget =
        static_cast<lm_address_t>(module.base + kSoloManufacturerVehicleMarkerBuildRva);
    if (LM_SigScan(kSoloManufacturerVehicleMarkerBuildSignature,
                   soloMarkerListBuildTarget, 64) == soloMarkerListBuildTarget) {
        lm_address_t soloMarkerListBuildTrampoline = 0;
        if (LM_HookCode(soloMarkerListBuildTarget,
                        reinterpret_cast<lm_address_t>(&HookedSoloManufacturerVehicleMarkerBuild),
                        &soloMarkerListBuildTrampoline)) {
            g_soloManufacturerVehicleMarkerBuild =
                reinterpret_cast<SoloManufacturerVehicleMarkerBuildFn>(
                    soloMarkerListBuildTrampoline);
            LOGF("[addon] Solo candidate marker-list trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloMarkerListBuildTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloMarkerListBuildTrampoline)));
        } else {
            LOGF("[addon] Solo candidate marker-list trace installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloMarkerListBuildTarget)));
        }
    } else {
        LOGF("[addon] Solo candidate marker-list trace signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(soloMarkerListBuildTarget)));
    }

    // resource record passed between them. These wrappers preserve all native returns.
    const lm_address_t soloConfigLookupTarget =
        static_cast<lm_address_t>(module.base + kSoloManufacturerConfigLookupRva);
    if (LM_SigScan(kSoloManufacturerConfigLookupSignature, soloConfigLookupTarget, 64) ==
        soloConfigLookupTarget) {
        lm_address_t soloConfigLookupTrampoline = 0;
        if (LM_HookCode(soloConfigLookupTarget,
                        reinterpret_cast<lm_address_t>(&HookedSoloManufacturerConfigLookup),
                        &soloConfigLookupTrampoline)) {
            g_soloManufacturerConfigLookup =
                reinterpret_cast<SoloManufacturerConfigLookupFn>(soloConfigLookupTrampoline);
            LOGF("[addon] Solo menu config-query trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloConfigLookupTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloConfigLookupTrampoline)));
        } else {
            LOGF("[addon] Solo menu config-query trace installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloConfigLookupTarget)));
        }
    } else {
        LOGF("[addon] Solo menu config-query signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(soloConfigLookupTarget)));
    }

    const lm_address_t soloMembershipTarget =
        static_cast<lm_address_t>(module.base + kSoloManufacturerMembershipRva);
    if (LM_SigScan(kSoloManufacturerMembershipSignature, soloMembershipTarget, 64) ==
        soloMembershipTarget) {
        lm_address_t soloMembershipTrampoline = 0;
        if (LM_HookCode(soloMembershipTarget,
                        reinterpret_cast<lm_address_t>(&HookedSoloManufacturerMembership),
                        &soloMembershipTrampoline)) {
            g_soloManufacturerMembership =
                reinterpret_cast<SoloManufacturerMembershipFn>(soloMembershipTrampoline);
            LOGF("[addon] Solo menu resource-membership trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloMembershipTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloMembershipTrampoline)));
        } else {
            LOGF("[addon] Solo menu resource-membership trace installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloMembershipTarget)));
        }
    } else {
        LOGF("[addon] Solo menu resource-membership signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(soloMembershipTarget)));
    }

    const lm_address_t soloResourceItemTarget =
        static_cast<lm_address_t>(module.base + kSoloManufacturerResourceItemEligibilityRva);
    if (LM_SigScan(kSoloManufacturerResourceItemEligibilitySignature,
                   soloResourceItemTarget, 64) == soloResourceItemTarget) {
        lm_address_t soloResourceItemTrampoline = 0;
        if (LM_HookCode(soloResourceItemTarget,
                        reinterpret_cast<lm_address_t>(&HookedSoloManufacturerResourceItemEligibility),
                        &soloResourceItemTrampoline)) {
            g_soloManufacturerResourceItemEligibility =
                reinterpret_cast<SoloManufacturerResourceItemEligibilityFn>(
                    soloResourceItemTrampoline);
            LOGF("[addon] Solo menu resource-item trace installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloResourceItemTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloResourceItemTrampoline)));
        } else {
            LOGF("[addon] Solo menu resource-item trace installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(soloResourceItemTarget)));
        }
    } else {
        LOGF("[addon] Solo menu resource-item signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(soloResourceItemTarget)));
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
        if (enableDescriptorLookupTrace || enableLoadPerformanceTrace)
            InstallVehicleResourceDescriptorLookupTraceHooks(module);
        if (enableVehicleContextTrace)
            InstallVehicleContextTraceHooks(module);
        InstallVehicleContextBatchGuardHook(module);
        InstallVehicleResourcePairLifecycleTraceHooks(module);
        InstallVehicleResourceTargetTraceHooks(module);
        InstallVehicleResourcePairScanTraceHook(module);
        InstallVehicleResourcePairResetTraceHook(module);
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

    const lm_address_t vehicleMetadataPropertyQueryTarget =
        static_cast<lm_address_t>(module.base + kVehicleMetadataPropertyQueryRva);
    if (LM_SigScan(kVehicleMetadataPropertyQuerySignature,
                   vehicleMetadataPropertyQueryTarget, 64) ==
        vehicleMetadataPropertyQueryTarget) {
        lm_address_t vehicleMetadataPropertyQueryTrampoline = 0;
        if (LM_HookCode(
                vehicleMetadataPropertyQueryTarget,
                reinterpret_cast<lm_address_t>(&HookedVehicleMetadataPropertyQuery),
                &vehicleMetadataPropertyQueryTrampoline)) {
            g_vehicleMetadataPropertyQuery =
                reinterpret_cast<VehicleMetadataPropertyQueryFn>(
                    vehicleMetadataPropertyQueryTrampoline);
            LOGF("[addon] Vehicle metadata-property donor-alias hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleMetadataPropertyQueryTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleMetadataPropertyQueryTrampoline)));
        } else {
            LOGF("[addon] Vehicle metadata-property donor-alias hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleMetadataPropertyQueryTarget)));
        }
    } else {
        LOGF("[addon] Vehicle metadata-property signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(
                 vehicleMetadataPropertyQueryTarget)));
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

    const lm_address_t vehicleAvailabilityPredicateTarget =
        static_cast<lm_address_t>(module.base + kVehicleAvailabilityPredicateRva);
    if (LM_SigScan(kVehicleAvailabilityPredicateSignature,
                   vehicleAvailabilityPredicateTarget, 5) ==
        vehicleAvailabilityPredicateTarget) {
        lm_address_t vehicleAvailabilityPredicateTrampoline = 0;
        if (LM_HookCode(
                vehicleAvailabilityPredicateTarget,
                reinterpret_cast<lm_address_t>(&HookedVehicleAvailabilityPredicate),
                &vehicleAvailabilityPredicateTrampoline)) {
            g_vehicleAvailabilityPredicate =
                reinterpret_cast<VehicleAvailabilityPredicateFn>(
                    vehicleAvailabilityPredicateTrampoline);
            LOGF("[addon] EasyDrive/CarSwap ADDON availability predicate hook installed target=%p trampoline=%p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleAvailabilityPredicateTarget)),
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleAvailabilityPredicateTrampoline)));
        } else {
            LOGF("[addon] EasyDrive/CarSwap ADDON availability predicate hook installation failed at %p",
                 reinterpret_cast<void*>(static_cast<uintptr_t>(
                     vehicleAvailabilityPredicateTarget)));
        }
    } else {
        LOGF("[addon] EasyDrive/CarSwap ADDON availability predicate signature mismatch at %p",
             reinterpret_cast<void*>(static_cast<uintptr_t>(
                 vehicleAvailabilityPredicateTarget)));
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
          bool enableVehicleContextTrace, bool enableLoadPerformanceTrace,
          bool enableAddonNOnlineFallback)
{
    g_enableDiagnostics.store(enableDiagnostics, std::memory_order_relaxed);
    g_enableLoadPerformanceTrace.store(enableLoadPerformanceTrace, std::memory_order_relaxed);
    g_enableAddonNOnlineFallback.store(enableAddonNOnlineFallback, std::memory_order_relaxed);
    const uintptr_t options =
        (enableDiagnostics ? 0x1u : 0u) |
        (enableDescriptorLookupTrace ? 0x2u : 0u) |
        (enableVehicleContextTrace ? 0x4u : 0u) |
        (enableLoadPerformanceTrace ? 0x8u : 0u);
    LPVOID parameter = reinterpret_cast<LPVOID>(options);
    if (HANDLE thread = CreateThread(nullptr, 0, InstallVehicleListHook, parameter, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[addon] failed to create VehicleList hook installer thread (error=%lu)", GetLastError());
}

} // namespace vehiclelist_addon
