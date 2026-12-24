#include "vehicle_resource_insert_trace.h"
#include "gamemodule.h"
#include "log.h"

#include <windows.h>
#include <libmem/libmem.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace vehicle_resource_insert_trace {
namespace {

static_assert(sizeof(void*) == 4, "MW2012 resource insert trace must be built for x86.");

constexpr uintptr_t kInsertRva = 0x006D6BA0; // IDA VA 0x00AD6BA0
constexpr uintptr_t kTargetCallerRva = 0x006D7B82; // return after sub_AD7AA0's call

const char kInsertSignature[] =
    "55 8B EC 8B 46 18 8B 56 20 57";

volatile LONG g_original = 0;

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
            mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD))
            return false;

        const DWORD protection = mbi.Protect & 0xFF;
        if (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
            protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
            protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY)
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

struct Snapshot {
    uint32_t root = 0;
    uint32_t count = 0;
    uint32_t scratch = 0;
    uint32_t tableA = 0;
    uint32_t tableB = 0;
    uint32_t capacityA = 0;
    uint32_t capacityB = 0;
    uint32_t slotA = 0;
    uint32_t slotB = 0;
    uint32_t readMask = 0;
};

Snapshot Capture(uintptr_t descriptor, uint32_t index)
{
    Snapshot s{};
    if (ReadU32(descriptor, s.root)) s.readMask |= 1u << 0;
    if (ReadU32(descriptor + 0x18, s.count)) s.readMask |= 1u << 1;
    if (ReadU32(descriptor + 0x20, s.scratch)) s.readMask |= 1u << 2;

    if (s.root) {
        const uintptr_t root = static_cast<uintptr_t>(s.root);
        if (ReadU32(root + 0x0C, s.tableA)) s.readMask |= 1u << 3;
        if (ReadU32(root + 0x14, s.tableB)) s.readMask |= 1u << 4;
        if (ReadU32(root + 0x2C, s.capacityA)) s.readMask |= 1u << 5;
        if (ReadU32(root + 0x30, s.capacityB)) s.readMask |= 1u << 6;
    }

    if (s.tableA && index < 0x100000 &&
        ReadU32(static_cast<uintptr_t>(s.tableA) + index * 4, s.slotA))
        s.readMask |= 1u << 7;
    if (s.tableB && index < 0x100000 &&
        ReadU32(static_cast<uintptr_t>(s.tableB) + index * 4, s.slotB))
        s.readMask |= 1u << 8;
    return s;
}

void LogPhase(const char* phase, uintptr_t descriptor, uint32_t encoded,
              uint32_t payload, uintptr_t caller, uint32_t result)
{
    const uintptr_t imageBase =
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller != imageBase + kTargetCallerRva)
        return;

    uint32_t index = 0;
    const bool indexRead = phase[0] == 'a'
        ? (index = result, result != 0xFFFFFFFFu)
        : ReadU32(descriptor + 0x18, index);
    const Snapshot s = Capture(descriptor, indexRead ? index : 0);

    LOGF("[addon][vehicle-command-insert] phase=%s caller=%08X descriptor=%08X index=%u indexRead=%u encoded=%08X op=%u fieldA=%u fieldB=%u payload=%08X result=%u root=%08X count=%u scratch=%08X tableA=%08X tableB=%08X capacityA=%u capacityB=%u slotA=%08X slotB=%08X readMask=%03X",
         phase, static_cast<uint32_t>(caller), static_cast<uint32_t>(descriptor),
         index, static_cast<unsigned>(indexRead), encoded,
         encoded & 0x3FFFu, (encoded >> 14) & 0x1FFu, encoded >> 23,
         payload, result, s.root, s.count, s.scratch, s.tableA, s.tableB,
         s.capacityA, s.capacityB, s.slotA, s.slotB, s.readMask);
}

extern "C" void __cdecl TraceBefore(uintptr_t descriptor, uint32_t encoded,
                                     uint32_t payload, uintptr_t caller)
{
    LogPhase("before", descriptor, encoded, payload, caller, 0xFFFFFFFFu);
}

extern "C" void __cdecl TraceAfter(uintptr_t descriptor, uint32_t encoded,
                                    uint32_t payload, uintptr_t caller,
                                    uint32_t result)
{
    LogPhase("after", descriptor, encoded, payload, caller, result);
}

// sub_AD6BA0 uses a non-standard first argument in ESI and two stack arguments.
// This thunk preserves the game's register/flag state around the diagnostic
// helpers and calls the original trampoline with the original stack layout.
extern "C" __declspec(naked) void HookInsert()
{
    __asm {
        pushfd
        pushad

        mov eax, [esp + 4]       // saved ESI: descriptor
        mov ecx, [esp + 40]      // original arg_0: encoded command
        mov edx, [esp + 44]      // original arg_1: payload
        mov ebx, [esp + 36]      // original return address
        push ebx
        push edx
        push ecx
        push eax
        call TraceBefore
        add esp, 16

        popad
        popfd

    wait_for_trampoline:
        mov eax, dword ptr [g_original]
        test eax, eax
        jz wait_pause
        call eax
        jmp after_original

    wait_pause:
        pause
        jmp wait_for_trampoline

    after_original:
        pushfd
        pushad
        mov eax, [esp + 4]       // saved ESI: descriptor
        mov ecx, [esp + 40]      // original arg_0
        mov edx, [esp + 44]      // original arg_1
        mov ebx, [esp + 36]      // original return address
        mov esi, [esp + 28]      // original function result (saved EAX)
        push esi
        push ebx
        push edx
        push ecx
        push eax
        call TraceAfter
        add esp, 20
        popad
        popfd
        ret

    }
}

DWORD WINAPI InstallThread(LPVOID)
{
    lm_module_t module{};
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        if (FindGameModule(&module)) {
            const uintptr_t target =
                static_cast<uintptr_t>(module.base) + kInsertRva;
            const lm_address_t scanResult =
                LM_SigScan(kInsertSignature, static_cast<lm_address_t>(target), 64);

            uint8_t actual[16]{};
            char actualText[16 * 3]{};
            if (ReadableRange(target, sizeof(actual))) {
                std::memcpy(actual, reinterpret_cast<const void*>(target), sizeof(actual));
                std::snprintf(actualText, sizeof(actualText),
                    "%02X %02X %02X %02X %02X %02X %02X %02X "
                    "%02X %02X %02X %02X %02X %02X %02X %02X",
                    actual[0], actual[1], actual[2], actual[3],
                    actual[4], actual[5], actual[6], actual[7],
                    actual[8], actual[9], actual[10], actual[11],
                    actual[12], actual[13], actual[14], actual[15]);
            } else {
                std::strcpy(actualText, "<unreadable>");
            }

            if (scanResult != static_cast<lm_address_t>(target)) {
                MEMORY_BASIC_INFORMATION mbi{};
                const bool queried =
                    VirtualQuery(reinterpret_cast<const void*>(target), &mbi, sizeof(mbi)) != 0;
                LOGF("[addon][vehicle-command-insert] signature mismatch moduleBase=%p target=%p scanResult=%p expected=\"%s\" actual=\"%s\" memoryState=%08X protect=%08X allocationBase=%p",
                     reinterpret_cast<void*>(module.base),
                     reinterpret_cast<void*>(target),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(scanResult)),
                     kInsertSignature, actualText,
                     queried ? mbi.State : 0,
                     queried ? mbi.Protect : 0,
                     queried ? mbi.AllocationBase : nullptr);
                return 0;
            }

            lm_address_t trampoline = 0;
            if (LM_HookCode(static_cast<lm_address_t>(target),
                            reinterpret_cast<lm_address_t>(&HookInsert),
                            &trampoline) && trampoline) {
                InterlockedExchange(&g_original, static_cast<LONG>(trampoline));
                LOGF("[addon] vehicle-command-insert trace installed target=%p trampoline=%p caller=%p",
                     reinterpret_cast<void*>(target),
                     reinterpret_cast<void*>(static_cast<uintptr_t>(g_original)),
                     reinterpret_cast<void*>(module.base + kTargetCallerRva));
                return 0;
            }

            LOGF("[addon][vehicle-command-insert] hook installation failed at %p",
                 reinterpret_cast<void*>(target));
            return 0;
        }
        Sleep(500);
    }

    LOGF("[addon][vehicle-command-insert] timed out waiting for game module");
    return 0;
}

} // namespace

void Init()
{
    if (HANDLE thread = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[addon][vehicle-command-insert] failed to create installer thread (error=%lu)",
             GetLastError());
}

} // namespace vehicle_resource_insert_trace
