#include "modloader.h"
#include "iat.h"
#include "log.h"
#include "pathkey.h"

#include <windows.h>
#include <atomic>
#include <string>
#include <unordered_map>

namespace modloader {
namespace {

using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                      HANDLE);
using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD,
                                      HANDLE);

CreateFileWFn g_realW = nullptr;
CreateFileAFn g_realA = nullptr;

struct Override {
    std::wstring fullPath;
    std::wstring sourceRel;
    size_t strippedComponents = 0;
};

// A virtual game-relative path can be supplied from any directory below mods.
// Example: "Nissan Skyline 2027\\VEHICLES\\foo.BNDL" also registers
// "VEHICLES\\foo.BNDL" as a lookup key.
using OverrideMap = std::unordered_map<std::wstring, Override>;

// Exact/suffix paths are preferred. Basename aliases are a fallback for drop-in
// packages whose internal directory layout does not mirror the game layout.
OverrideMap g_overrides;
OverrideMap g_filenameOverrides;
std::wstring g_gameDir;
std::atomic<bool> g_ready{false};
size_t g_conflicts = 0;

void AddToIndex(OverrideMap& index, const std::wstring& key, const std::wstring& fullPath,
                const std::wstring& sourceRel, size_t strippedComponents)
{
    const Override candidate{fullPath, sourceRel, strippedComponents};
    const auto [it, inserted] = index.emplace(key, candidate);
    if (inserted)
        return;

    ++g_conflicts;
    // Prefer the file closest to mods\ (preserves the existing flat mods layout).
    // If two candidates have the same depth, choose the lexicographically first
    // normalized relative path so the result does not depend on directory order.
    if (strippedComponents < it->second.strippedComponents ||
        (strippedComponents == it->second.strippedComponents && sourceRel < it->second.sourceRel))
        it->second = candidate;
}

void AddOverride(const std::wstring& key, const std::wstring& fullPath,
                 const std::wstring& sourceRel, size_t strippedComponents)
{
    AddToIndex(g_overrides, key, fullPath, sourceRel, strippedComponents);
}

void AddFilenameOverride(const std::wstring& filename, const std::wstring& fullPath,
                         const std::wstring& sourceRel, size_t directoryDepth)
{
    AddToIndex(g_filenameOverrides, filename, fullPath, sourceRel, directoryDepth);
}

const std::wstring* FindOverride(const std::wstring& key, bool* usedFilenameFallback = nullptr)
{
    if (usedFilenameFallback)
        *usedFilenameFallback = false;

    const auto exact = g_overrides.find(key);
    if (exact != g_overrides.end())
        return &exact->second.fullPath;

    // Last-resort drop-in matching: allow a file at any depth under mods\ to
    // satisfy the game's request when the filename itself is identical.
    const size_t separator = key.find_last_of(L'\\');
    const std::wstring filename = separator == std::wstring::npos ? key : key.substr(separator + 1);
    const auto byFilename = g_filenameOverrides.find(filename);
    if (byFilename == g_filenameOverrides.end())
        return nullptr;

    if (usedFilenameFallback)
        *usedFilenameFallback = true;
    return &byFilename->second.fullPath;
}

const std::wstring* Lookup(const wchar_t* path, DWORD access, DWORD disposition)
{
    // reads of existing files only, or the game would write saves and settings into mods
    if (!g_ready.load(std::memory_order_acquire) || disposition != OPEN_EXISTING ||
        (access & GENERIC_WRITE))
        return nullptr;

    const std::wstring key = pathkey::Make(path, g_gameDir);
    if (key.empty())
        return nullptr;

    return FindOverride(key);
}

void LogAddonTestOverride(const wchar_t* requestedPath, const std::wstring* replacement)
{
    if (!requestedPath)
        return;

    const std::wstring key = pathkey::Make(requestedPath, g_gameDir);
    const bool addonTestPath =
        key.find(L"ui\\language\\") != std::wstring::npos ||
        key.find(L"veh_2000000001_") != std::wstring::npos ||
        key.find(L"veh_2000000002_") != std::wstring::npos ||
        // TEST CAR 2 inherits the GT-R donor ID in VehicleList metadata.
        // Log donor bundle opens too, to distinguish ADDON LO routing from a
        // donor LO request that supplies the still-unretargeted runtime data.
        key.find(L"veh_435169_hi.bndl") != std::wstring::npos ||
        key.find(L"veh_435169_lo.bndl") != std::wstring::npos;
    if (addonTestPath) {
        LOGF("[mods][addon-test] %ls -> %ls", requestedPath,
             replacement ? replacement->c_str() : L"<no mod override>");
    }
}

HANDLE WINAPI HookedCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                DWORD disposition, DWORD flags, HANDLE tmpl)
{
    const std::wstring* to = Lookup(name, access, disposition);
    LogAddonTestOverride(name, to);
    return g_realW(to ? to->c_str() : name, access, share, sa, disposition, flags, tmpl);
}

HANDLE WINAPI HookedCreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                DWORD disposition, DWORD flags, HANDLE tmpl)
{
    wchar_t wide[MAX_PATH * 2];
    if (name && MultiByteToWideChar(CP_ACP, 0, name, -1, wide, ARRAYSIZE(wide)) > 0) {
        // an override path may not survive a round trip through the ansi code page
        const std::wstring* to = Lookup(wide, access, disposition);
        // Log target ADDON requests even when the game uses CreateFileA and no
        // matching override exists; this closes the ANSI-path diagnostic gap.
        LogAddonTestOverride(wide, to);
        if (to)
            return g_realW(to->c_str(), access, share, sa, disposition, flags, tmpl);
    }
    return g_realA(name, access, share, sa, disposition, flags, tmpl);
}

void IndexFile(const std::wstring& relativePath, const std::wstring& fullPath)
{
    const std::wstring normalized = pathkey::Lower(relativePath);

    // Every file also gets a basename alias. Exact/suffix path matches remain
    // higher priority; this fallback is what makes arbitrary drop-in folders work.
    const size_t lastSeparator = normalized.find_last_of(L'\\');
    const std::wstring filename = lastSeparator == std::wstring::npos
                                      ? normalized
                                      : normalized.substr(lastSeparator + 1);
    // addon.json is consumed directly by the NFS13Fix ADDON registry. It is
    // metadata, not a virtual game asset, and must not enter filename fallback.
    if (filename == L"addon.json")
        return;

    size_t directoryDepth = 0;
    for (wchar_t c : normalized)
        if (c == L'\\')
            ++directoryDepth;
    AddFilenameOverride(filename, fullPath, normalized, directoryDepth);

    size_t start = 0;
    size_t strippedComponents = 0;

    for (;;) {
        const size_t separator = normalized.find(L'\\', start);
        if (separator == std::wstring::npos) {
            // A root-level file is already a complete game-relative path.
            if (start == 0)
                AddOverride(normalized, fullPath, normalized, strippedComponents);
            break;
        }

        // Register this path and each suffix after a parent directory. This makes
        // every directory under mods act as a virtual mount point while retaining
        // the game's original relative path below that mount point.
        AddOverride(normalized.substr(start), fullPath, normalized, strippedComponents);
        start = separator + 1;
        ++strippedComponents;
    }
}

void IndexDir(const std::wstring& dir, const std::wstring& prefix)
{
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;

    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..")
            continue;

        const std::wstring full = dir + L"\\" + name;
        const std::wstring rel = prefix.empty() ? name : prefix + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // Do not recurse into directory junctions/symlinks; they can create
            // cycles or unexpectedly pull files from outside the mods tree.
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                IndexDir(full, rel);
        } else {
            IndexFile(rel, full);
        }
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

DWORD WINAPI Startup(LPVOID)
{
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir.erase(dir.find_last_of(L'\\'));
    const std::wstring mods = dir + L"\\mods";
    g_gameDir = pathkey::Lower(dir);
    if (GetFileAttributesW(mods.c_str()) == INVALID_FILE_ATTRIBUTES)
        CreateDirectoryW(mods.c_str(), nullptr);

    // Build the complete immutable index before publishing readiness or hooking.
    IndexDir(mods, L"");
    g_ready.store(true, std::memory_order_release);

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    g_realW = reinterpret_cast<CreateFileWFn>(GetProcAddress(k32, "CreateFileW"));
    g_realA = reinterpret_cast<CreateFileAFn>(GetProcAddress(k32, "CreateFileA"));
    const auto hookW = reinterpret_cast<uintptr_t>(&HookedCreateFileW);
    const auto hookA = reinterpret_cast<uintptr_t>(&HookedCreateFileA);
    // the ea wrapper may resolve a slot to kernelbase's export rather than kernel32's
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    const auto baseW = kb ? reinterpret_cast<uintptr_t>(GetProcAddress(kb, "CreateFileW")) : 0;
    const auto baseA = kb ? reinterpret_cast<uintptr_t>(GetProcAddress(kb, "CreateFileA")) : 0;
    const auto sweep = [&](size_t& w, size_t& a) {
        if (!w)
            w = iat::Replace(reinterpret_cast<uintptr_t>(g_realW), hookW) + (baseW ? iat::Replace(baseW, hookW) : 0);
        if (!a)
            a = iat::Replace(reinterpret_cast<uintptr_t>(g_realA), hookA) + (baseA ? iat::Replace(baseA, hookA) : 0);
    };
    // every slot holding the export, including ones the ea wrapper fills in after we load
    size_t w = 0, a = 0;
    sweep(w, a);
    if (!w || !a) {
        iat::Pending p[2] = {{"CreateFileW", reinterpret_cast<uintptr_t>(g_realW), hookW},
                             {"CreateFileA", reinterpret_cast<uintptr_t>(g_realA), hookA}};
        iat::ReplaceWhenResolved(w ? p + 1 : p, (w || a) ? 1 : 2, 60000);
        w += p[0].patched;
        a += p[1].patched;
        // a slot resolved outside the watch list (to the other module's export) is caught here
        for (const ULONGLONG end = GetTickCount64() + 30000; (!w || !a) && GetTickCount64() < end; SwitchToThread())
            sweep(w, a);
    }

    LOGF("[mods] %zu virtual path(s), %zu filename alias(es) indexed under mods, %zu index collision(s), CreateFileW x%zu, CreateFileA x%zu",
         g_overrides.size(), g_filenameOverrides.size(), g_conflicts, w, a);
    return 0;
}
} // namespace

bool HasOverride(const wchar_t* relativePath)
{
    if (!g_ready.load(std::memory_order_acquire))
        return false;

    const std::wstring key = pathkey::Make(relativePath, g_gameDir);
    if (key.empty())
        return false;

    bool usedFilenameFallback = false;
    const std::wstring* match = FindOverride(key, &usedFilenameFallback);
    if (match && usedFilenameFallback)
        LOGF("[mods] filename fallback: %ls -> %ls", key.c_str(), match->c_str());
    return match != nullptr;
}

void Init()
{
    if (HANDLE t = CreateThread(nullptr, 0, Startup, nullptr, 0, nullptr))
        CloseHandle(t);
}

} // namespace modloader
