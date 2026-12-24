#include "vehiclelist_membership_trace.h"
#include "gamemodule.h"
#include "log.h"

#include <windows.h>
#include <libmem/libmem.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>

namespace vehiclelist_membership_trace {
namespace {

// IDA offset 0x28EA10 plus the executable .text RVA 0x1000.
constexpr uintptr_t kCandidateSelectorRva = 0x0028FA10;
const char kCandidateSelectorSignature[] =
    "83 EC 1C A1 C0 DA 0E 01 8B 48 28 8B 15 C4 DA 0E 01 "
    "53 8D 44 11 24 8B 08 8B 50 04 55 56 57 8B 3D 68 78 "
    "17 01 8B 87 FC F3 02 00 8B 40 04";

// MEMORY[0x1177868] points to the active context object.
// Runtime RVA = 0x01177868 - image base 0x00400000.
constexpr uintptr_t kContextRootPointerRva = 0x00D77868;
constexpr uintptr_t kSortedVehicleArrayOffset = 0x29204;
constexpr uintptr_t kSortedVehicleCountOffset = 0x2920C;
constexpr uint32_t kDonorVehicleId = 435169;
constexpr uint32_t kAddonTestVehicleId = 2000000001;
constexpr uint32_t kMaxSortedVehicleRecords = 4096;
constexpr uint32_t kMaxLoggedCalls = 128;

using CandidateSelectorFn = int (__cdecl*)();
std::atomic<CandidateSelectorFn> g_candidateSelector{nullptr};
std::atomic<uint32_t> g_hits{0};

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
    if (!address || !size ||
        address > std::numeric_limits<uintptr_t>::max() - size)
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

struct LookupResult {
    bool found = false;
    uint32_t index = UINT32_MAX;
    uint32_t metadata = 0;
};

// sub_299240 is a lower_bound over sorted 8-byte records. The first DWORD
// contains the vehicle ID; the second DWORD is retained as diagnostic metadata.
LookupResult FindVehicle(uintptr_t records, uint32_t count, uint32_t vehicleId)
{
    LookupResult result{};
    if (!records || !count || count > kMaxSortedVehicleRecords)
        return result;

    const uint64_t byteCount = static_cast<uint64_t>(count) * 8u;
    if (byteCount > std::numeric_limits<size_t>::max() ||
        !ReadableRange(records, static_cast<size_t>(byteCount)))
        return result;

    uint32_t low = 0;
    uint32_t high = count;
    while (low < high) {
        const uint32_t middle = low + ((high - low) / 2);
        uint32_t currentId = 0;
        if (!ReadU32(records + static_cast<uintptr_t>(middle) * 8u, currentId))
            return result;

        if (currentId < vehicleId)
            low = middle + 1;
        else
            high = middle;
    }

    if (low >= count)
        return result;

    uint32_t foundId = 0;
    uint32_t metadata = 0;
    const uintptr_t record = records + static_cast<uintptr_t>(low) * 8u;
    if (!ReadU32(record, foundId) || foundId != vehicleId)
        return result;

    ReadU32(record + 4, metadata);
    result.found = true;
    result.index = low;
    result.metadata = metadata;
    return result;
}

struct Snapshot {
    uint32_t context = 0;
    uint32_t records = 0;
    uint32_t count = 0;
    uint32_t firstId = 0;
    uint32_t lastId = 0;
    LookupResult donor{};
    LookupResult addon{};
    bool contextReadable = false;
    bool recordsReadable = false;
    bool countReadable = false;
};

Snapshot Capture()
{
    Snapshot s{};
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!imageBase ||
        !ReadU32(imageBase + kContextRootPointerRva, s.context) ||
        !s.context)
        return s;
    s.contextReadable = true;

    const uintptr_t context = static_cast<uintptr_t>(s.context);
    s.recordsReadable =
        ReadU32(context + kSortedVehicleArrayOffset, s.records) && s.records;
    s.countReadable =
        ReadU32(context + kSortedVehicleCountOffset, s.count);
    if (!s.recordsReadable || !s.countReadable ||
        !s.count || s.count > kMaxSortedVehicleRecords)
        return s;

    const uint64_t byteCount = static_cast<uint64_t>(s.count) * 8u;
    if (byteCount > std::numeric_limits<size_t>::max() ||
        !ReadableRange(s.records, static_cast<size_t>(byteCount)))
        return s;

    ReadU32(s.records, s.firstId);
    ReadU32(static_cast<uintptr_t>(s.records) +
            static_cast<uintptr_t>(s.count - 1) * 8u, s.lastId);
    s.donor = FindVehicle(s.records, s.count, kDonorVehicleId);
    s.addon = FindVehicle(s.records, s.count, kAddonTestVehicleId);
    return s;
}

void LogSnapshot(const char* phase, uint32_t hit,
                 const Snapshot& s, int result)
{
    LOGF("[addon][secondary-vehicle-list] phase=%s hit=%u result=%d context=%08X contextRead=%u records=%08X count=%u countRead=%u firstId=%u lastId=%u donorFound=%u donorIndex=%u donorMeta=%08X addonFound=%u addonIndex=%u addonMeta=%08X",
         phase, hit, result, s.context, s.contextReadable ? 1u : 0u,
         s.records, s.count, s.countReadable ? 1u : 0u,
         s.firstId, s.lastId,
         s.donor.found ? 1u : 0u, s.donor.index, s.donor.metadata,
         s.addon.found ? 1u : 0u, s.addon.index, s.addon.metadata);
}

CandidateSelectorFn WaitForOriginal()
{
    // Do not skip the game's function if the detour is reached just before
    // LM_HookCode returns its trampoline to the installer thread.
    for (;;) {
        if (const CandidateSelectorFn original =
                g_candidateSelector.load(std::memory_order_acquire))
            return original;
        SwitchToThread();
    }
}

int __cdecl HookCandidateSelector()
{
    const CandidateSelectorFn original = WaitForOriginal();
    const uint32_t hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit > kMaxLoggedCalls)
        return original();

    const Snapshot before = Capture();
    const int result = original();
    LogSnapshot("before", hit, before, result);
    const Snapshot after = Capture();
    LogSnapshot("after ", hit, after, result);
    return result;
}

DWORD WINAPI InstallThread(LPVOID)
{
    lm_module_t module{};
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        if (FindGameModule(&module)) {
            const uintptr_t target =
                static_cast<uintptr_t>(module.base) + kCandidateSelectorRva;
            if (LM_SigScan(kCandidateSelectorSignature,
                           static_cast<lm_address_t>(target), 96) == target) {
                lm_address_t trampoline = 0;
                if (LM_HookCode(static_cast<lm_address_t>(target),
                                reinterpret_cast<lm_address_t>(&HookCandidateSelector),
                                &trampoline) && trampoline) {
                    g_candidateSelector.store(
                        reinterpret_cast<CandidateSelectorFn>(
                            static_cast<uintptr_t>(trampoline)),
                        std::memory_order_release);
                    LOGF("[addon][secondary-vehicle-list] hook installed target=%p trampoline=%p",
                         reinterpret_cast<void*>(target),
                         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
                    return 0;
                }
                LOGF("[addon][secondary-vehicle-list] hook installation failed target=%p",
                     reinterpret_cast<void*>(target));
                return 0;
            }
        }
        Sleep(500);
    }

    LOGF("[addon][secondary-vehicle-list] signature not found; trace disabled");
    return 0;
}

} // namespace

void Init()
{
    if (HANDLE thread = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[addon][secondary-vehicle-list] failed to create installer thread (error=%lu)",
             GetLastError());
}

} // namespace vehiclelist_membership_trace
