#include "rollout_trace.h"
#include "gamemodule.h"
#include "log.h"

#include <windows.h>
#include <libmem/libmem.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>

namespace rollout_trace {
namespace {

static_assert(sizeof(void*) == 4, "MW2012 rollout trace must be built for x86.");

constexpr uintptr_t kUpdaterARva = 0x00283170;
constexpr uintptr_t kUpdaterBRva = 0x002835C0;

const char kUpdaterASig[] =
    "51 55 57 8B F9 8B 87 A0 8F 00 00 8B 80 08 21 00 00 33 ED 89 44 24 08 85 C0 0F 8E B7 00 00 00";
const char kUpdaterBSig[] =
    "51 55 57 8B F9 8B 47 04 8B 88 FC F3 02 00 E8 ?? ?? ?? ?? 8B 8F A0 8F 00 00 8B 81 08 21 00 00 33 ED 89 44 24 08 85 C0 0F 8E B7 00 00 00";

using UpdateFn = void(__thiscall*)(void* self);
std::atomic<UpdateFn> g_updateA{nullptr};
std::atomic<UpdateFn> g_updateB{nullptr};
std::atomic<uint32_t> g_callsA{0};
std::atomic<uint32_t> g_callsB{0};

bool ReadableRange(uintptr_t address, size_t size)
{
    if (!address || !size || address > std::numeric_limits<uintptr_t>::max() - size)
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &mbi, sizeof(mbi)) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD))
        return false;

    const DWORD protection = mbi.Protect & 0xFF;
    if (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
        protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
        protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY)
        return false;

    const uintptr_t begin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t end = begin + mbi.RegionSize;
    return address >= begin && address <= end && size <= end - address;
}

bool ReadU32(uintptr_t address, uint32_t& value)
{
    if (!ReadableRange(address, sizeof(value)))
        return false;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return true;
}

struct Snapshot {
    uintptr_t self = 0;
    uintptr_t vehicleList = 0;
    uint32_t mapCount = 0;
    uint32_t selectedCount = 0;
    uint32_t selectedCategory = 0;
    uint32_t donorWord = 0;
    uint32_t addonWord = 0;
    bool listReadable = false;
    bool mapCountReadable = false;
    bool selectedCountReadable = false;
    bool categoryReadable = false;
    bool donorWordReadable = false;
    bool addonWordReadable = false;
};

Snapshot Capture(void* object)
{
    Snapshot s{};
    s.self = reinterpret_cast<uintptr_t>(object);
    uint32_t list32 = 0;

    s.listReadable = ReadU32(s.self + 0x8FA0, list32);
    s.vehicleList = static_cast<uintptr_t>(list32);
    s.selectedCountReadable = ReadU32(s.self + 0x8254, s.selectedCount);
    s.categoryReadable = ReadU32(s.self + 0x01BC, s.selectedCategory);

    // Mapping 35 (donor GT-R): DWORD 1, bit 3.
    s.donorWordReadable = ReadU32(s.self + 0x825C, s.donorWord);
    // Mapping 110 (test ADDON): DWORD 3, bit 14.
    s.addonWordReadable = ReadU32(s.self + 0x8264, s.addonWord);

    if (s.listReadable && s.vehicleList)
        s.mapCountReadable = ReadU32(s.vehicleList + 0x2108, s.mapCount);
    return s;
}

void LogSnapshot(const char* routine, const char* phase, uint32_t call, const Snapshot& s)
{
    LOGF("[rollout] %s %s call=%u self=%p list=%p mapCount=%s%u selectedCount=%s%u category=%s%08X donor35=%s word1=%s%08X addon110=%s word3=%s%08X",
         routine, phase, call,
         reinterpret_cast<void*>(s.self), reinterpret_cast<void*>(s.vehicleList),
         s.mapCountReadable ? "" : "?", s.mapCount,
         s.selectedCountReadable ? "" : "?", s.selectedCount,
         s.categoryReadable ? "" : "?", s.selectedCategory,
         s.donorWordReadable ? ((s.donorWord & (1u << 3)) ? "1" : "0") : "?",
         s.donorWordReadable ? "" : "?", s.donorWord,
         s.addonWordReadable ? ((s.addonWord & (1u << 14)) ? "1" : "0") : "?",
         s.addonWordReadable ? "" : "?", s.addonWord);
}

void TraceCall(const char* routine, UpdateFn original, void* self,
               std::atomic<uint32_t>& counter)
{
    const uint32_t call = counter.fetch_add(1, std::memory_order_relaxed) + 1;
    const Snapshot before = Capture(self);
    original(self);
    const Snapshot after = Capture(self);

    const bool changed =
        before.addonWordReadable != after.addonWordReadable ||
        before.donorWordReadable != after.donorWordReadable ||
        (before.addonWordReadable && after.addonWordReadable &&
         before.addonWord != after.addonWord) ||
        (before.donorWordReadable && after.donorWordReadable &&
         before.donorWord != after.donorWord) ||
        before.mapCountReadable != after.mapCountReadable ||
        (before.mapCountReadable && after.mapCountReadable &&
         before.mapCount != after.mapCount) ||
        before.vehicleList != after.vehicleList ||
        before.selectedCount != after.selectedCount ||
        before.selectedCategory != after.selectedCategory;

    if (call <= 12 || changed) {
        LogSnapshot(routine, "before", call, before);
        LogSnapshot(routine, "after ", call, after);
    }
}

UpdateFn WaitForOriginal(std::atomic<UpdateFn>& slot)
{
    // A hook can be reached in the few instructions between the detour being
    // installed and LM_HookCode returning its trampoline to the installer thread.
    // Yield until that thread publishes the original; never skip the game routine.
    for (;;) {
        if (const UpdateFn original = slot.load(std::memory_order_acquire))
            return original;
        SwitchToThread();
    }
}

void __fastcall HookUpdaterA(void* self, void*)
{
    if (const UpdateFn original = WaitForOriginal(g_updateA))
        TraceCall("sub_683170", original, self, g_callsA);
}

void __fastcall HookUpdaterB(void* self, void*)
{
    if (const UpdateFn original = WaitForOriginal(g_updateB))
        TraceCall("sub_6835C0", original, self, g_callsB);
}

bool Matches(uintptr_t address, const char* signature)
{
    return LM_SigScan(signature, static_cast<lm_address_t>(address), 96) ==
           static_cast<lm_address_t>(address);
}

bool InstallOne(const lm_module_t& module, uintptr_t rva, const char* signature,
                lm_address_t hook, std::atomic<UpdateFn>& original, const char* name)
{
    if (original.load(std::memory_order_acquire))
        return true;

    const uintptr_t target = static_cast<uintptr_t>(module.base) + rva;
    if (!Matches(target, signature))
        return false;

    lm_address_t trampoline = 0;
    if (!LM_HookCode(static_cast<lm_address_t>(target), hook, &trampoline)) {
        LOGF("[rollout] LM_HookCode failed for %s at %p", name,
             reinterpret_cast<void*>(target));
        return false;
    }
    if (!trampoline) {
        LOGF("[rollout] LM_HookCode returned a null trampoline for %s", name);
        return false;
    }

    original.store(reinterpret_cast<UpdateFn>(static_cast<uintptr_t>(trampoline)),
                   std::memory_order_release);
    LOGF("[rollout] trace hook installed %s target=%p trampoline=%p",
         name, reinterpret_cast<void*>(target),
         reinterpret_cast<void*>(static_cast<uintptr_t>(trampoline)));
    return true;
}

DWORD WINAPI InstallThread(LPVOID)
{
    lm_module_t module{};
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        if (FindGameModule(&module)) {
            const bool a = InstallOne(module, kUpdaterARva, kUpdaterASig,
                                      reinterpret_cast<lm_address_t>(&HookUpdaterA),
                                      g_updateA, "sub_683170");
            const bool b = InstallOne(module, kUpdaterBRva, kUpdaterBSig,
                                      reinterpret_cast<lm_address_t>(&HookUpdaterB),
                                      g_updateB, "sub_6835C0");
            if (a && b)
                return 0;
        }
        Sleep(500);
    }

    LOGF("[rollout] timed out waiting for both mask routines; hookA=%d hookB=%d callsA=%u callsB=%u",
         g_updateA.load(std::memory_order_acquire) ? 1 : 0,
         g_updateB.load(std::memory_order_acquire) ? 1 : 0,
         g_callsA.load(std::memory_order_relaxed),
         g_callsB.load(std::memory_order_relaxed));
    return 0;
}

} // namespace

void Init()
{
    if (HANDLE thread = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[rollout] failed to create trace installer thread (error=%lu)", GetLastError());
}

} // namespace rollout_trace
