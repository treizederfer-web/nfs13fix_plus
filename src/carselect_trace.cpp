#include "carselect_trace.h"
#include "gamemodule.h"
#include "log.h"

#include <windows.h>
#include <libmem/libmem.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>

namespace carselect_trace {
namespace {

static_assert(sizeof(void*) == 4, "MW2012 Car Select trace must be built for x86.");

constexpr uintptr_t kCarSelectBuildRva = 0x00264650; // IDA VA 0x00664650, bit 0x10 path
constexpr uintptr_t kCarSelectStandardBuildRva = 0x002645C0; // IDA VA 0x006645C0, bit 0x02 path
constexpr uintptr_t kGetVehicleListRva = 0x0043C220;  // IDA VA 0x0083C220
constexpr uintptr_t kFindVehicleEntryRva = 0x0002E1B0; // IDA VA 0x0042E1B0

const char kCarSelectBuildSignature[] =
    "83 EC D4 53 55 56 57 8B E9 E8 ?? ?? ?? ?? 8B 8D 98 52 00 00";
const char kCarSelectStandardBuildSignature[] =
    "55 8B EC 83 E4 F8 81 EC B4 00 00 00 53 56 57 8B D9 E8 ?? ?? ?? ?? 8B 45 0C";

constexpr uint32_t kDonorVehicleId = 435169;
constexpr uint32_t kAddonTestVehicleId = 2000000001;
constexpr uintptr_t kVehicleListMappingCountOffset = 0x2108;
constexpr uintptr_t kCarSelectRowCountOffset = 0x4FB0;
constexpr uintptr_t kCarSelectRowsOffset = 0x00C4;
constexpr uintptr_t kCarSelectRowStride = 0x00CC;
constexpr uintptr_t kCarSelectRowFlagsOffset = 0x00C4;
constexpr uint32_t kMaxRows = 4096;
// These builders can be called repeatedly while the menu is active. One
// snapshot per path is enough to compare the donor and ADDON without stalling
// the game's main thread with repeated memory inspection and log writes.
constexpr uint32_t kMaxLoggedCalls = 1;

using CarSelectBuildFn = int(__thiscall*)(void*, int, int);
using GetVehicleListFn = uintptr_t(__cdecl*)();
using FindVehicleEntryFn = uintptr_t(__thiscall*)(void*, uint32_t);

std::atomic<CarSelectBuildFn> g_original{nullptr};
std::atomic<CarSelectBuildFn> g_originalStandard{nullptr};
std::atomic<uint32_t> g_hits{0};
std::atomic<uint32_t> g_hitsStandard{0};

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

struct VehicleEntrySnapshot {
    uintptr_t address = 0;
    uint32_t flags = 0;
    uint32_t liveryId = 0;
    uint32_t manufacturerId = 0;
    bool readable = false;
};

VehicleEntrySnapshot CaptureVehicleEntry(uintptr_t imageBase, uintptr_t list,
                                         uint32_t vehicleId)
{
    VehicleEntrySnapshot result{};
    if (!list)
        return result;

    const auto findEntry = reinterpret_cast<FindVehicleEntryFn>(
        imageBase + kFindVehicleEntryRva);
    const uintptr_t entry = findEntry(reinterpret_cast<void*>(list), vehicleId);
    if (!entry || !ReadableRange(entry, 0x70))
        return result;

    result.address = entry;
    result.readable =
        ReadU32(entry + 0x00, result.flags) && result.flags == vehicleId;
    if (!result.readable)
        return result;

    // Keep the ID separate from the flag field in the log.
    result.flags = 0;
    ReadU32(entry + 0x64, result.flags);
    ReadU32(entry + 0x04, result.liveryId);
    ReadU32(entry + 0x14, result.manufacturerId);
    return result;
}

struct RowSnapshot {
    uint32_t count = 0;
    uint32_t donorIndex = UINT32_MAX;
    uint32_t addonIndex = UINT32_MAX;
    uint32_t donorFlags = 0;
    uint32_t addonFlags = 0;
    bool countReadable = false;
    bool donorFlagsReadable = false;
    bool addonFlagsReadable = false;
};

RowSnapshot CaptureRows(void* self)
{
    RowSnapshot result{};
    const uintptr_t object = reinterpret_cast<uintptr_t>(self);
    result.countReadable = ReadU32(object + kCarSelectRowCountOffset, result.count);
    if (!result.countReadable || result.count > kMaxRows)
        return result;

    for (uint32_t i = 0; i < result.count; ++i) {
        const uintptr_t row = object + kCarSelectRowsOffset +
                              static_cast<uintptr_t>(i) * kCarSelectRowStride;
        uint32_t id = 0;
        if (!ReadU32(row, id))
            continue;

        if (id == kDonorVehicleId) {
            result.donorIndex = i;
            result.donorFlagsReadable =
                ReadU32(row + kCarSelectRowFlagsOffset, result.donorFlags);
        } else if (id == kAddonTestVehicleId) {
            result.addonIndex = i;
            result.addonFlagsReadable =
                ReadU32(row + kCarSelectRowFlagsOffset, result.addonFlags);
        }
    }
    return result;
}

void LogSnapshot(const char* mode, uint32_t hit, void* self, int a2, int a3, int result)
{
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto getVehicleList = reinterpret_cast<GetVehicleListFn>(
        imageBase + kGetVehicleListRva);
    const uintptr_t list = getVehicleList();

    uint32_t mappingCount = 0;
    const bool mappingCountReadable =
        list && ReadU32(list + kVehicleListMappingCountOffset, mappingCount);

    const VehicleEntrySnapshot donor =
        CaptureVehicleEntry(imageBase, list, kDonorVehicleId);
    const VehicleEntrySnapshot addon =
        CaptureVehicleEntry(imageBase, list, kAddonTestVehicleId);
    const RowSnapshot rows = CaptureRows(self);

    LOGF("[addon][carselect] mode=%s hit=%u self=%p a2=%08X a3=%08X result=%d rows=%s%u donorRow=%s%u donorRowFlags=%s%08X addonRow=%s%u addonRowFlags=%s%08X list=%p mapCount=%s%u donorEntry=%p donorEntryReadable=%u donorEntryFlags=%08X donorLivery=%u donorMaker=%08X addonEntry=%p addonEntryReadable=%u addonEntryFlags=%08X addonLivery=%u addonMaker=%08X",
         mode, hit, self, static_cast<uint32_t>(a2), static_cast<uint32_t>(a3), result,
         rows.countReadable ? "" : "?", rows.count,
         rows.donorIndex == UINT32_MAX ? "no:" : "yes:", rows.donorIndex,
         rows.donorFlagsReadable ? "" : "?", rows.donorFlags,
         rows.addonIndex == UINT32_MAX ? "no:" : "yes:", rows.addonIndex,
         rows.addonFlagsReadable ? "" : "?", rows.addonFlags,
         reinterpret_cast<void*>(list), mappingCountReadable ? "" : "?", mappingCount,
         reinterpret_cast<void*>(donor.address), donor.readable ? 1u : 0u,
         donor.flags, donor.liveryId, donor.manufacturerId,
         reinterpret_cast<void*>(addon.address), addon.readable ? 1u : 0u,
         addon.flags, addon.liveryId, addon.manufacturerId);
}

CarSelectBuildFn WaitForOriginal(std::atomic<CarSelectBuildFn>& slot)
{
    // Do not skip the game's function if the detour is reached just before
    // LM_HookCode returns its trampoline to the installer thread.
    for (;;) {
        if (const CarSelectBuildFn original =
                slot.load(std::memory_order_acquire))
            return original;
        SwitchToThread();
    }
}

int __fastcall HookCarSelectBuild(void* self, void*, int a2, int a3)
{
    const CarSelectBuildFn original = WaitForOriginal(g_original);
    const int result = original(self, a2, a3);
    const uint32_t hit = g_hits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= kMaxLoggedCalls)
        LogSnapshot("bit10-easydrive", hit, self, a2, a3, result);
    return result;
}

int __fastcall HookCarSelectStandardBuild(void* self, void*, int a2, int a3)
{
    const CarSelectBuildFn original = WaitForOriginal(g_originalStandard);
    const int result = original(self, a2, a3);
    const uint32_t hit =
        g_hitsStandard.fetch_add(1, std::memory_order_relaxed) + 1;
    if (hit <= kMaxLoggedCalls)
        LogSnapshot("bit02-standard", hit, self, a2, a3, result);
    return result;
}

bool InstallOne(const lm_module_t& module, uintptr_t rva, const char* signature,
                lm_address_t hook, std::atomic<CarSelectBuildFn>& original,
                const char* label)
{
    if (original.load(std::memory_order_acquire))
        return true;

    const uintptr_t target = static_cast<uintptr_t>(module.base) + rva;
    if (LM_SigScan(signature, static_cast<lm_address_t>(target), 96) != target)
        return false;

    lm_address_t trampoline = 0;
    if (!LM_HookCode(static_cast<lm_address_t>(target), hook, &trampoline) ||
        !trampoline) {
        LOGF("[addon][carselect] hook installation failed mode=%s target=%p",
             label, reinterpret_cast<void*>(target));
        return false;
    }

    original.store(
        reinterpret_cast<CarSelectBuildFn>(static_cast<uintptr_t>(trampoline)),
        std::memory_order_release);
    LOGF("[addon][carselect] hook installed mode=%s target=%p trampoline=%p",
         label, reinterpret_cast<void*>(target),
         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
    return true;
}

DWORD WINAPI InstallThread(LPVOID)
{
    lm_module_t module{};
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        if (FindGameModule(&module)) {
            const bool bit10 = InstallOne(
                module, kCarSelectBuildRva, kCarSelectBuildSignature,
                reinterpret_cast<lm_address_t>(&HookCarSelectBuild),
                g_original, "bit10-easydrive");
            const bool bit02 = InstallOne(
                module, kCarSelectStandardBuildRva,
                kCarSelectStandardBuildSignature,
                reinterpret_cast<lm_address_t>(&HookCarSelectStandardBuild),
                g_originalStandard, "bit02-standard");
            if (bit10 && bit02)
                return 0;
        }
        Sleep(500);
    }

    LOGF("[addon][carselect] timed out waiting for both builders; bit10Hook=%u bit02Hook=%u",
         g_original.load(std::memory_order_acquire) ? 1u : 0u,
         g_originalStandard.load(std::memory_order_acquire) ? 1u : 0u);
    return 0;
}

} // namespace

void Init()
{
    if (HANDLE thread = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[addon][carselect] failed to create installer thread (error=%lu)",
             GetLastError());
}

} // namespace carselect_trace
