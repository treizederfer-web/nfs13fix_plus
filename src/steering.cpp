// Optional game-side QuickSteer response hook, ported from the Realistic Plugin
// for MW2012. This is NOT a Windows Raw Input API hook: it intercepts the game's
// player-car steering state after controller/keyboard input has been acquired.
#include "steering.h"
#include "steering_response.h"
#include "log.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace steering {

extern "C" void QuickSteerHook();
extern "C" void __cdecl ApplySteeringFilter();

extern "C" {
volatile uint32_t g_quickSteerStructOffset = 0;
volatile uint32_t g_quickSteerContinue = 0;
volatile float g_rawSteering = 0.0f;
volatile float g_filteredSteering = 0.0f;
volatile float g_steeringMultiplier = -0.61f;
volatile int g_steeringLinearity = 52;
volatile int g_steeringSmoothingMs = 160;
}

namespace {

response::Filter g_responseFilter;
LARGE_INTEGER g_qpcFrequency{};
LARGE_INTEGER g_lastSteeringSample{};

float SteeringDeltaSeconds()
{
    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now) || g_qpcFrequency.QuadPart <= 0)
        return 1.0f / 60.0f;

    if (g_lastSteeringSample.QuadPart == 0) {
        g_lastSteeringSample = now;
        return 1.0f / 60.0f;
    }

    const LONGLONG elapsed = now.QuadPart - g_lastSteeringSample.QuadPart;
    g_lastSteeringSample = now;
    if (elapsed <= 0)
        return 0.0f;

    return static_cast<float>(
        static_cast<double>(elapsed) / static_cast<double>(g_qpcFrequency.QuadPart));
}

constexpr uint8_t kQuickSteerPattern[] = {
    0x0F, 0x28, 0x40, 0x30, 0x0F, 0x29, 0x47, 0x10,
    0xD9, 0x86, 0xE4, 0x01, 0x00, 0x00, 0xD9, 0x9C,
    0x99, 0x70, 0x18, 0x00, 0x00,
};

// The plugin reads a structure-relative offset three bytes after this signature.
constexpr uint8_t kQuickSteerStructPattern[] = {
    0x0F, 0xC6, 0xD0, 0x24, 0x89, 0x44, 0x24, 0x08,
    0xF3, 0x0F, 0x10, 0x44, 0x94, 0x08, 0x89, 0x4C,
    0x24, 0x0C, 0x33, 0xC9, 0x38, 0x44, 0x24, 0x30,
};

constexpr uint8_t kOriginalSteerStore[] = {
    0xD9, 0x9C, 0x99, 0x70, 0x18, 0x00, 0x00, // fstp [ecx+ebx*4+0x1870]
};


std::vector<std::pair<uint8_t*, uint8_t*>> CodeRanges()
{
    std::vector<std::pair<uint8_t*, uint8_t*>> ranges;
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base)
        return ranges;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return ranges;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return ranges;
    uint8_t* const end = base + nt->OptionalHeader.SizeOfImage;

    MEMORY_BASIC_INFORMATION mbi{};
    for (uint8_t* p = base; p < end && VirtualQuery(p, &mbi, sizeof(mbi));
         p = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize) {
        const DWORD protection = mbi.Protect & 0xFF;
        const bool executable = protection == PAGE_EXECUTE ||
                                protection == PAGE_EXECUTE_READ ||
                                protection == PAGE_EXECUTE_READWRITE ||
                                protection == PAGE_EXECUTE_WRITECOPY;
        if (mbi.State == MEM_COMMIT && executable && !(mbi.Protect & PAGE_GUARD)) {
            auto* lo = static_cast<uint8_t*>(mbi.BaseAddress);
            auto* hi = std::min(end, lo + mbi.RegionSize);
            if (lo < hi)
                ranges.emplace_back(lo, hi);
        }
    }
    return ranges;
}

std::vector<uint8_t*> FindAll(
    const std::vector<std::pair<uint8_t*, uint8_t*>>& ranges,
    const uint8_t* pattern,
    size_t patternSize)
{
    std::vector<uint8_t*> matches;
    if (!pattern || !patternSize)
        return matches;

    for (const auto& [lo, hi] : ranges) {
        if (static_cast<size_t>(hi - lo) < patternSize)
            continue;
        for (uint8_t* p = lo; p + patternSize <= hi; ++p) {
            if (p[0] == pattern[0] && std::memcmp(p, pattern, patternSize) == 0) {
                matches.push_back(p);
                // These signatures are expected to be unique. Keep scanning so
                // ambiguity is detected rather than silently accepting first match.
            }
        }
    }
    return matches;
}

bool ContainsAddress(
    const std::vector<std::pair<uint8_t*, uint8_t*>>& ranges,
    const void* address,
    size_t size)
{
    auto* p = static_cast<const uint8_t*>(address);
    for (const auto& [lo, hi] : ranges)
        if (p >= lo && p <= hi && size <= static_cast<size_t>(hi - p))
            return true;
    return false;
}

bool WriteCode(void* destination, const void* source, size_t size)
{
    DWORD oldProtection = 0;
    if (!VirtualProtect(destination, size, PAGE_EXECUTE_READWRITE, &oldProtection))
        return false;
    std::memcpy(destination, source, size);
    DWORD ignored = 0;
    if (!VirtualProtect(destination, size, oldProtection, &ignored))
        LOGF("[steer] warning: could not restore original page protection after hook write");
    FlushInstructionCache(GetCurrentProcess(), destination, size);
    return std::memcmp(destination, source, size) == 0;
}

bool InstallJump(uint8_t* site, size_t overwritten, const void* target)
{
    if (!site || !target || overwritten < 5 || overwritten > 16)
        return false;
    const intptr_t displacement = reinterpret_cast<const uint8_t*>(target) - (site + 5);
    if (displacement < INT32_MIN || displacement > INT32_MAX)
        return false;

    uint8_t patch[16];
    std::memset(patch, 0x90, overwritten);
    patch[0] = 0xE9;
    const int32_t rel32 = static_cast<int32_t>(displacement);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    return WriteCode(site, patch, overwritten);
}



enum class PatchResult {
    WaitingForDecryptedCode,
    Installed,
    Refused,
};

PatchResult TryInstall()
{
    const auto ranges = CodeRanges();
    const auto quickSteer = FindAll(ranges, kQuickSteerPattern, sizeof(kQuickSteerPattern));
    const auto quickSteerStruct = FindAll(
        ranges, kQuickSteerStructPattern, sizeof(kQuickSteerStructPattern));

    if (quickSteer.empty() || quickSteerStruct.empty())
        return PatchResult::WaitingForDecryptedCode;
    if (quickSteer.size() != 1 || quickSteerStruct.size() != 1) {
        LOGF("[steer] refusing QuickSteer hook: signature matches are ambiguous (%zu/%zu)",
             quickSteer.size(), quickSteerStruct.size());
        return PatchResult::Refused;
    }

    // The target instruction is the final seven bytes of the first signature.
    uint8_t* const site = quickSteer[0] + sizeof(kQuickSteerPattern) -
                         sizeof(kOriginalSteerStore);
    if (std::memcmp(site, kOriginalSteerStore, sizeof(kOriginalSteerStore)) != 0) {
        LOGF("[steer] refusing QuickSteer hook: target instruction bytes differ");
        return PatchResult::Refused;
    }

    uint8_t* const offsetAddress = quickSteerStruct[0] +
                                   sizeof(kQuickSteerStructPattern) + 3;
    if (!ContainsAddress(ranges, offsetAddress, sizeof(uint32_t))) {
        LOGF("[steer] refusing QuickSteer hook: structure offset operand is outside executable code");
        return PatchResult::Refused;
    }
    uint32_t structOffset = 0;
    std::memcpy(&structOffset, offsetAddress, sizeof(structOffset));
    // The original plugin treats this immediate as an offset from ESI. Reject
    // implausible values instead of risking a write through an unrelated pointer.
    if (structOffset > 0x100000 || (structOffset & 0x3) != 0) {
        LOGF("[steer] refusing QuickSteer hook: invalid steering structure offset 0x%08X",
             structOffset);
        return PatchResult::Refused;
    }

    g_quickSteerStructOffset = structOffset;
    g_quickSteerContinue = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(site + sizeof(kOriginalSteerStore)));

    // Initialise filter state before the patch becomes reachable by the game thread.
    g_responseFilter.Reset();
    g_lastSteeringSample.QuadPart = 0;

    if (!InstallJump(site, sizeof(kOriginalSteerStore),
                     reinterpret_cast<const void*>(&QuickSteerHook))) {
        LOGF("[steer] QuickSteer hook patch could not be written");
        return PatchResult::Refused;
    }
    LOGF("[steer] QuickSteer hook installed (structure offset=0x%X, linearity=%d, smoothing=%dms)",
         structOffset, g_steeringLinearity, g_steeringSmoothingMs);
    return PatchResult::Installed;
}

DWORD WINAPI WaitForGameCode(LPVOID)
{
    // MW2012 decrypts portions of its code after startup. Do not scan on every
    // frame: retry at 100 ms intervals for up to 60 seconds, then fail closed.
    for (int attempt = 0; attempt < 600; ++attempt) {
        const PatchResult result = TryInstall();
        if (result != PatchResult::WaitingForDecryptedCode)
            return 0;
        Sleep(100);
    }
    LOGF("[steer] QuickSteer signatures did not appear; feature left disabled");
    return 0;
}

} // namespace

extern "C" void __cdecl ApplySteeringFilter()
{
    g_filteredSteering = g_responseFilter.Update(
        g_rawSteering, g_steeringLinearity, g_steeringSmoothingMs,
        SteeringDeltaSeconds());
}

extern "C" __declspec(naked) void QuickSteerHook()
{
    __asm {
        cmp ebx, 30h
        je player_car

        // Original seven-byte instruction for every non-player car.
        fstp dword ptr [ecx+ebx*4+1870h]
        jmp dword ptr [g_quickSteerContinue]

    player_car:
        // Preserve the game's original write before applying the player-only curve.
        fstp dword ptr [ecx+ebx*4+1870h]
        push eax
        mov eax, dword ptr [g_quickSteerStructOffset]
        add esi, eax
        fld dword ptr [esi]
        fstp dword ptr [g_rawSteering]

        pushad
        call ApplySteeringFilter
        popad

        fld dword ptr [g_filteredSteering]
        fstp dword ptr [esi+90h]
        fld dword ptr [g_filteredSteering]
        fmul dword ptr [g_steeringMultiplier]
        fstp dword ptr [esi+9Ch]
        sub esi, eax
        pop eax
        jmp dword ptr [g_quickSteerContinue]
    }
}

void Init(bool enabled, int linearity, int smoothingMs)
{
    if (!enabled) {
        LOGF("[steer] QuickSteer disabled");
        return;
    }

    g_steeringLinearity = std::clamp(linearity, 1, 99);
    g_steeringSmoothingMs = std::clamp(smoothingMs, 10, 300);
    QueryPerformanceFrequency(&g_qpcFrequency);
    LOGF("[steer] QuickSteer requested (linearity=%d, smoothing=%dms)",
         g_steeringLinearity, g_steeringSmoothingMs);

    if (HANDLE thread = CreateThread(nullptr, 0, WaitForGameCode, nullptr, 0, nullptr))
        CloseHandle(thread);
    else
        LOGF("[steer] could not create QuickSteer signature-scan thread");
}

} // namespace steering
