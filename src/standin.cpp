// A vehicle id with no bundle never finishes loading: the local player is left frozen without a
// car, and in an online game everyone else keeps waiting on it. An id the vehicle list does not
// know (another player's add-on car) is read past the list and crashes. Such an id is swapped for a
// stand-in car where a racer's car changes, where its vehicle settings are stored, and where a race
// car is loaded, which is also where another player's car change arrives from the network. The
// player's own car loads its _HI bundle and every other racer's its _LO one, so that is the file
// required.
#include "gamemodule.h"
#include "standin.h"
#include "log.h"
#include "modloader.h"

#include <libmem/libmem.h>
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <atomic>
#include <string>
#include <unordered_map>

namespace standin {
namespace {
// SetRacerVehicle(racer index, vehicle settings, mode), thiscall: settings are 0xac bytes, id at +0x30
const char kSetSig[] = "8B 44 24 04 69 C0 D8 00 00 00 53 55 8B E9 56 8B 75 04 8D 9C 28 7C 82 00 00 57 8B BD A0 8F 00 00";
constexpr size_t kSettingsSize = 0xac, kIdOffset = 0x30;
// further in: mov ecx,[this+4] (world); ...; mov ecx,[ecx+manager]; call GetLocalRacer;
// mov edx,[esp+14]; cmp edx,[eax+index] - which racer is the player
const char kLocalSig[] = "8B 4D 04 89 85 ?? ?? ?? ?? 8B 89 ?? ?? ?? ?? E8 ?? ?? ?? ?? 8B 54 24 14 3B 90 ?? ?? ?? ??";
constexpr size_t kLocalAt = 0x9b;
// ChangeVehicle(vehicle id, livery, settings), thiscall on a racer: also hands the id to the
// vehicle manager before the setter, so a bad id has to be replaced here as well
const char kChangeSig[] = "55 8B EC 83 E4 F8 81 EC B4 00 00 00 53 8B D9 8B 83 A0 00 00 00 56 57 83 F8 FF";
// mov ecx,[racer+world]
const char kChangeWorldSig[] = "8B 8B ?? ?? ?? ?? 50 81 C1";
constexpr size_t kChangeWorldAt = 0x2a;
// RaceCarEntityModule::LoadRaceCar(slot, vehicle id, livery id, flag), thiscall
const char kLoadSig[] = "83 EC 10 53 55 56 8B 74 24 20 8B EE 69 ED 40 1C 00 00 8B D9 03 EB 80 BD 6A 30 00 00 00";
constexpr size_t kCarStride = 0x1c40;
// lea esi,[ebx+vehicle list]; push edx; mov ecx,esi; call FindVehicleIndexById
const char kLoadFindSig[] = "8D B3 ?? ?? ?? ?? 52 8B CE E8";
constexpr size_t kLoadFindAt = 0x48;
// mov [ebp+field],eax / mov [ebp+field],edx: the vehicle and livery ids a car was loaded with
const char kLoadIdSig[] = "89 85 ?? ?? 00 00";
const char kLoadLiverySig[] = "89 95 ?? ?? 00 00";
constexpr size_t kLoadIdAt = 0x93, kLoadLiveryAt = 0x152;
// push esi; mov esi,ecx; mov ecx,[game logic]; call GetLocalVehicleIndex; cmp eax,-1; je; mov ecx,eax; imul ecx,stride
const char kLocalSlotSig[] = "56 8B F1 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 83 F8 FF 0F 84 ?? ?? ?? ?? 8B C8 69 C9 40 1C 00 00";
// which reads mov eax,[ecx+world]; mov ecx,[eax+manager] with no null checks
const char kLocalSlotFnSig[] = "8B 41 ?? 8B 88 ?? ?? ?? ??";
using SetFn = void(__fastcall*)(void* self, void* edx, int racer, const uint8_t* settings, int mode);
using ChangeFn = void(__fastcall*)(void* racer, void* edx, uint32_t id, uint32_t livery, const uint8_t* settings);
using LocalFn = uint8_t*(__fastcall*)(void* manager, void* edx);
using LoadFn = void(__fastcall*)(uint8_t* self, void* edx, int slot, uint32_t id, uint32_t livery, int flag);
using FindFn = int(__fastcall*)(void* list, void* edx, uint32_t id);
using SlotFn = int(__fastcall*)(void* gameLogic, void* edx);
SetFn g_set = nullptr;
ChangeFn g_change = nullptr;
LocalFn g_localRacer = nullptr;
LoadFn g_load = nullptr;
FindFn g_findIndex = nullptr;
SlotFn g_localSlot = nullptr;
uintptr_t g_gameLogic = 0;
uint32_t g_offList = 0, g_offCarId = 0, g_offCarLivery = 0, g_offLogicWorld = 0, g_offLogicManager = 0;
uint32_t g_offManager = 0, g_offIndex = 0, g_offRacerWorld = 0;
uint32_t g_standIn = 0;
constexpr uint32_t kAddonTestVehicleId = 2000000001;
std::wstring g_dir; // game folder, with a trailing backslash
std::mutex g_mtx;
std::unordered_map<uint64_t, bool> g_known;
uint32_t U32(uintptr_t p) { return *reinterpret_cast<const uint32_t*>(p); }

bool Matches(uintptr_t at, const char* sig)
{
    return LM_SigScan(sig, at, 64) == at;
}

// Read-only diagnostics for the live VehicleList. The hook already has the exact
// VehicleList pointer used by FindVehicleIndexById, so no global manager scan is needed.
bool ReadableRange(uintptr_t address, size_t size)
{
    if (!address || !size)
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &mbi, sizeof(mbi)) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD))
        return false;

    const DWORD protection = mbi.Protect & 0xff;
    if (protection != PAGE_READONLY && protection != PAGE_READWRITE &&
        protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_READ &&
        protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY)
        return false;

    const uintptr_t regionBegin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t regionEnd = regionBegin + mbi.RegionSize;
    return address >= regionBegin && address <= regionEnd && size <= regionEnd - address;
}

bool ReadU32(uintptr_t address, uint32_t& value)
{
    if (!ReadableRange(address, sizeof(value)))
        return false;
    memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return true;
}

bool AddAddress(uintptr_t base, uint64_t offset, uintptr_t& result)
{
    const uint64_t sum = static_cast<uint64_t>(base) + offset;
    if (!base || sum > static_cast<uint64_t>(UINTPTR_MAX))
        return false;
    result = static_cast<uintptr_t>(sum);
    return true;
}

void LogVehicleListSnapshot(uintptr_t list, uint32_t requestedId, int foundIndex)
{
    static std::atomic<uint32_t> probes{0};
    static std::atomic<bool> logged{false};
    if (logged.load(std::memory_order_relaxed))
        return;

    const uint32_t probe = probes.fetch_add(1, std::memory_order_relaxed);
    uint32_t mappingCount = 0, descriptorCount = 0;
    const bool mappingReadable = ReadU32(list + 0x2108, mappingCount);
    const bool descriptorReadable = ReadU32(list + 0x210C, descriptorCount);

    if (probe < 32 || !mappingReadable || !descriptorReadable ||
        (mappingReadable && descriptorReadable &&
         (mappingCount > 1024 || descriptorCount > 32))) {
        LOGF("[vehiclelist] probe=%u self=%p list=%p listOffset=%08X requestedId=%u foundIndex=%d mapReadable=%d mapCount=%u descReadable=%d descCount=%u",
             probe, reinterpret_cast<void*>(list - g_offList), reinterpret_cast<void*>(list),
             g_offList, requestedId, foundIndex, mappingReadable ? 1 : 0, mappingCount,
             descriptorReadable ? 1 : 0, descriptorCount);
    }

    if (!mappingReadable || !descriptorReadable || !mappingCount || !descriptorCount)
        return;
    if (mappingCount > 1024 || descriptorCount > 32) {
        LOGF("[vehiclelist] counts outside known capacities: mappings=%u/1024 descriptors=%u/32",
             mappingCount, descriptorCount);
        return;
    }
    if (logged.exchange(true, std::memory_order_relaxed))
        return;

    LOGF("[vehiclelist] snapshot list=%p requestedId=%u foundIndex=%d descriptors=%u mappings=%u",
         reinterpret_cast<void*>(list), requestedId, foundIndex, descriptorCount, mappingCount);

    struct DescriptorInfo {
        bool valid = false;
        uintptr_t selected = 0;
        uintptr_t field0C = 0;
        uintptr_t field10 = 0;
        uint32_t descriptorCount = 0;
        uint32_t rangeCount = 0;
    } descriptors[32];

    for (uint32_t i = 0; i < descriptorCount; ++i) {
        uint32_t sourceObject = 0, sourceOffset = 0, arrayBase = 0;
        uint32_t count = 0, field08 = 0, field0C = 0, field10 = 0;
        const uintptr_t pair = list + static_cast<uintptr_t>(i) * 8;
        if (!ReadU32(pair, sourceObject) || !ReadU32(pair + 4, sourceOffset) || !sourceObject ||
            !ReadU32(static_cast<uintptr_t>(sourceObject) + 0x28, arrayBase) || !arrayBase) {
            LOGF("[vehiclelist] descriptor[%u] unreadable pair/source", i);
            continue;
        }

        uintptr_t selected = 0;
        if (!AddAddress(static_cast<uintptr_t>(arrayBase), sourceOffset, selected) ||
            !ReadU32(selected + 4, count)) {
            LOGF("[vehiclelist] descriptor[%u] invalid selected block source=%08X offset=%08X array=%08X",
                 i, sourceObject, sourceOffset, arrayBase);
            continue;
        }
        ReadU32(selected + 8, field08);
        ReadU32(selected + 0x0C, field0C);
        ReadU32(selected + 0x10, field10);

        descriptors[i].valid = true;
        descriptors[i].selected = selected;
        descriptors[i].field0C = static_cast<uintptr_t>(field0C);
        descriptors[i].field10 = static_cast<uintptr_t>(field10);
        descriptors[i].descriptorCount = count;
        descriptors[i].rangeCount = field08;

        LOGF("[vehiclelist] descriptor[%u] source=%08X offset=%08X array=%08X selected=%p count+04=%u count+08=%u ptr+0C=%08X ptr+10=%08X",
             i, sourceObject, sourceOffset, arrayBase, reinterpret_cast<void*>(selected), count,
             field08, field0C, field10);
    }

    // The descriptor has two pointer-sized fields at +0x0C and +0x10. Previous
    // diagnostics treated +0x10 as the only VehicleListEntry array. That is not
    // established: compare both candidates against the ID returned by the game's
    // FindVehicleIndexById routine and report which one actually contains it.
    auto dumpCandidate = [requestedId, foundIndex](uint32_t descriptorIndex,
                                                   const char* label,
                                                   uintptr_t base,
                                                   uint32_t count) {
        if (!base || !count || count > 1024) {
            LOGF("[vehiclelist] candidate %s descriptor=%u invalid base=%p count=%u",
                 label, descriptorIndex, reinterpret_cast<void*>(base), count);
            return;
        }

        uint32_t readable = 0;
        uint32_t previousId = 0;
        bool havePrevious = false;
        bool sorted = true;
        int requestedMatches = 0;
        uint32_t firstIds[8]{};

        for (uint32_t i = 0; i < count; ++i) {
            uintptr_t entry = 0;
            const uint64_t offset = static_cast<uint64_t>(i) * 0x70;
            uint32_t id = 0, livery = 0, gamePack = 0;
            if (!AddAddress(base, offset, entry) ||
                !ReadU32(entry, id) || !ReadU32(entry + 4, livery)) {
                LOGF("[vehiclelist] candidate %s[%u] unreadable at=%p",
                     label, i, reinterpret_cast<void*>(entry));
                continue;
            }
            ReadU32(entry + 0x2C, gamePack);
            ++readable;
            if (i < 8)
                firstIds[i] = id;
            if (havePrevious && id < previousId)
                sorted = false;
            previousId = id;
            havePrevious = true;
            if (id == requestedId) {
                ++requestedMatches;
                LOGF("[vehiclelist] candidate %s MATCH descriptor=%u item=%u entry=%p id=%u livery=%u gamePack=%u gameFoundIndex=%d",
                     label, descriptorIndex, i, reinterpret_cast<void*>(entry), id,
                     livery, gamePack, foundIndex);
            }
            if (i < 12 || i + 1 == count) {
                LOGF("[vehiclelist] candidate %s[%u] entry=%p id=%u livery=%u gamePack=%u%s",
                     label, i, reinterpret_cast<void*>(entry), id, livery, gamePack,
                     static_cast<int>(i) == foundIndex ? " <== game foundIndex" : "");
            }
        }

        LOGF("[vehiclelist] candidate %s summary descriptor=%u base=%p count=%u readable=%u sortedById=%s requestedId=%u matches=%d first8={%u,%u,%u,%u,%u,%u,%u,%u}",
             label, descriptorIndex, reinterpret_cast<void*>(base), count, readable,
             sorted ? "yes" : "NO", requestedId, requestedMatches,
             firstIds[0], firstIds[1], firstIds[2], firstIds[3],
             firstIds[4], firstIds[5], firstIds[6], firstIds[7]);
    };

    for (uint32_t i = 0; i < descriptorCount; ++i) {
        if (!descriptors[i].valid)
            continue;
        dumpCandidate(i, "ptr+0C", descriptors[i].field0C,
                      descriptors[i].descriptorCount);
        dumpCandidate(i, "ptr+10", descriptors[i].field10,
                      descriptors[i].rangeCount);
    }

    // Also report the currently selected range fields without assuming that this
    // range is the same table used by the binary search.
    uint32_t activeBase = 0, activeCount = 0;
    const bool activeBaseReadable = ReadU32(list + 0x2100, activeBase);
    const bool activeCountReadable = ReadU32(list + 0x2104, activeCount);
    LOGF("[vehiclelist] current-range baseReadable=%d countReadable=%d base=%08X count=%u",
         activeBaseReadable ? 1 : 0, activeCountReadable ? 1 : 0, activeBase, activeCount);
    LOGF("[vehiclelist] snapshot complete");
}

// A game file or a file exposed by the recursive mod-loader index. This also sees
// bundles located below arbitrary parent folders inside mods\\.
bool Exists(const wchar_t* name)
{
    return GetFileAttributesW((g_dir + name).c_str()) != INVALID_FILE_ATTRIBUTES ||
           modloader::HasOverride(name);
}
bool HasBundle(uint32_t id, bool local)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    const uint64_t key = static_cast<uint64_t>(id) << 1 | (local ? 1u : 0u);
    auto it = g_known.find(key);
    if (it != g_known.end())
        return it->second;
    wchar_t name[64];
    swprintf_s(name, L"VEHICLES\\VEH_%u_%s.BNDL", id, local ? L"HI" : L"LO");
    const bool found = Exists(name);
    // Cache positive results only. The mod-loader builds its index on another startup
    // thread, so a negative result obtained before the index is ready must be retried.
    if (found)
        g_known.emplace(key, true);
    return found;
}
// the player's racer; null before the world has one
uint8_t* LocalRacer(uintptr_t world)
{
    const uintptr_t manager = world ? U32(world + g_offManager) : 0;
    return manager ? g_localRacer(reinterpret_cast<void*>(manager), nullptr) : nullptr;
}

bool Missing(uint32_t id, bool local)
{
    return id && id != g_standIn && !HasBundle(id, local);
}
void __fastcall SetRacerVehicle(void* self, void*, int racer, const uint8_t* settings, int mode)
{
    uint32_t id = 0;
    if (settings)
        memcpy(&id, settings + kIdOffset, sizeof(id));
    // unknown counts as the player: their own cars only need _HI
    const uint8_t* player = LocalRacer(U32(reinterpret_cast<uintptr_t>(self) + 4));
    const bool local = !player || static_cast<int>(U32(reinterpret_cast<uintptr_t>(player) + g_offIndex)) == racer;
    if (Missing(id, local)) {
        uint8_t copy[kSettingsSize];
        memcpy(copy, settings, sizeof(copy));
        memcpy(copy + kIdOffset, &g_standIn, sizeof(g_standIn));
        LOGF("[standin] racer %d: vehicle %u has no %s bundle, using %u", racer, id, local ? "_HI" : "_LO", g_standIn);
        return g_set(self, nullptr, racer, copy, mode);
    }
    g_set(self, nullptr, racer, settings, mode);
}
void __fastcall ChangeVehicle(void* racer, void*, uint32_t id, uint32_t livery, const uint8_t* settings)
{
    const bool testVehicle = id == kAddonTestVehicleId;
    const uint8_t* player = LocalRacer(U32(reinterpret_cast<uintptr_t>(racer) + g_offRacerWorld));
    const bool local = !player || player == racer;
    const bool missing = Missing(id, local);
    if (testVehicle) {
        LOGF("[standin][change-car] phase=decision racer=%p requestedId=%u livery=%u local=%u bundlePresent=%u missing=%u standIn=%u",
             racer, id, livery, local ? 1u : 0u,
             (!missing && id != g_standIn) ? 1u : 0u, missing ? 1u : 0u, g_standIn);
    }
    if (missing) {
        LOGF("[standin] change to vehicle %u, which has no %s bundle: using %u", id, local ? "_HI" : "_LO", g_standIn);
        id = g_standIn;
    }
    if (testVehicle)
        LOGF("[standin][change-car] phase=before-original racer=%p requestedId=%u loadId=%u livery=%u local=%u",
             racer, kAddonTestVehicleId, id, livery, local ? 1u : 0u);
    g_change(racer, nullptr, id, livery, settings);
    if (testVehicle)
        LOGF("[standin][change-car] phase=after-original racer=%p requestedId=%u loadId=%u",
             racer, kAddonTestVehicleId, id);
}
void __fastcall LoadRaceCar(uint8_t* self, void*, int slot, uint32_t id, uint32_t livery, int flag)
{
    const bool testVehicle = id == kAddonTestVehicleId;
    const uintptr_t list = reinterpret_cast<uintptr_t>(self) + g_offList;
    if (testVehicle) {
        LOGF("[standin][race-load] phase=before-find self=%p slot=%d requestedId=%u livery=%u list=%p listOffset=%08X",
             self, slot, id, livery, reinterpret_cast<void*>(list), g_offList);
    }
    const int vehicleIndex = g_findIndex(reinterpret_cast<void*>(list), nullptr, id);
    const bool listed = vehicleIndex >= 0;
    if (testVehicle) {
        LOGF("[standin][race-load] phase=after-find self=%p slot=%d requestedId=%u vehicleIndex=%d listed=%u",
             self, slot, id, vehicleIndex, listed ? 1u : 0u);
    }
    LogVehicleListSnapshot(list, id, vehicleIndex);
    // unknown counts as the player, as above
    const uint32_t gameLogic = U32(g_gameLogic);
    const uint32_t world = gameLogic ? U32(gameLogic + g_offLogicWorld) : 0;
    const bool local = !world || !U32(world + g_offLogicManager) ||
                       g_localSlot(reinterpret_cast<void*>(gameLogic), nullptr) == slot;
    bool bundlePresent = true;
    if (id && id != g_standIn && listed)
        bundlePresent = HasBundle(id, local);
    const bool needsStandIn = id && id != g_standIn && (!listed || !bundlePresent);
    if (testVehicle) {
        LOGF("[standin][race-load] phase=decision self=%p slot=%d requestedId=%u livery=%u local=%u listed=%u vehicleIndex=%d bundlePresent=%u needsStandIn=%u standIn=%u",
             self, slot, id, livery, local ? 1u : 0u, listed ? 1u : 0u,
             vehicleIndex, bundlePresent ? 1u : 0u, needsStandIn ? 1u : 0u, g_standIn);
    }
    if (needsStandIn) {
        LOGF("[standin] race car %d: vehicle %u is %s, using %u", slot, id,
             listed ? (local ? "missing its _HI bundle" : "missing its _LO bundle") : "not in the vehicle list", g_standIn);
        if (testVehicle)
            LOGF("[standin][race-load] phase=before-standin-load self=%p slot=%d requestedId=%u standIn=%u",
                 self, slot, id, g_standIn);
        g_load(self, nullptr, slot, g_standIn, 0, flag);
        if (testVehicle)
            LOGF("[standin][race-load] phase=after-standin-load self=%p slot=%d requestedId=%u standIn=%u",
                 self, slot, id, g_standIn);
        // keep the ids that were asked for, or every network update for this car reloads it
        uint8_t* car = self + slot * kCarStride;
        memcpy(car + g_offCarId, &id, sizeof(id));
        memcpy(car + g_offCarLivery, &livery, sizeof(livery));
        return;
    }
    if (testVehicle)
        LOGF("[standin][race-load] phase=before-original-load self=%p slot=%d requestedId=%u livery=%u local=%u",
             self, slot, id, livery, local ? 1u : 0u);
    g_load(self, nullptr, slot, id, livery, flag);
    if (testVehicle)
        LOGF("[standin][race-load] phase=after-original-load self=%p slot=%d requestedId=%u",
             self, slot, id);
}
// the race car loader hook; false leaves it off
bool InstallLoad(const lm_module_t& mod)
{
    const lm_address_t load = LM_SigScan(kLoadSig, mod.base, mod.size);
    const lm_address_t local = LM_SigScan(kLocalSlotSig, mod.base, mod.size);
    if (load == LM_ADDRESS_BAD || local == LM_ADDRESS_BAD || !Matches(load + kLoadFindAt, kLoadFindSig) ||
        !Matches(load + kLoadIdAt, kLoadIdSig) || !Matches(load + kLoadLiveryAt, kLoadLiverySig))
        return false;
    g_offList = U32(load + kLoadFindAt + 2);
    g_findIndex = reinterpret_cast<FindFn>(load + kLoadFindAt + 14 + static_cast<int32_t>(U32(load + kLoadFindAt + 10)));
    g_offCarId = U32(load + kLoadIdAt + 2);
    g_offCarLivery = U32(load + kLoadLiveryAt + 2);
    g_gameLogic = U32(local + 5);
    const lm_address_t slotFn = local + 14 + static_cast<int32_t>(U32(local + 10));
    if (!Matches(slotFn, kLocalSlotFnSig))
        return false;
    g_localSlot = reinterpret_cast<SlotFn>(slotFn);
    g_offLogicWorld = *reinterpret_cast<const uint8_t*>(slotFn + 2);
    g_offLogicManager = U32(slotFn + 5);
    lm_address_t tramp = 0;
    if (!LM_HookCode(load, reinterpret_cast<lm_address_t>(&LoadRaceCar), &tramp))
        return false;
    g_load = reinterpret_cast<LoadFn>(tramp);
    LOGF("[vehiclelist] LoadRaceCar hook installed entry=%p trampoline=%p listOffset=%08X FindVehicleIndexById=%p",
         reinterpret_cast<void*>(load), reinterpret_cast<void*>(tramp), g_offList,
         reinterpret_cast<void*>(g_findIndex));
    return true;
}
bool TryInstall()
{
    lm_module_t mod;
    if (!FindGameModule(&mod))
        return false;
    const lm_address_t set = LM_SigScan(kSetSig, mod.base, mod.size);
    const lm_address_t change = LM_SigScan(kChangeSig, mod.base, mod.size);
    if (set == LM_ADDRESS_BAD || change == LM_ADDRESS_BAD)
        return false;
    if (!Matches(set + kLocalAt, kLocalSig) || !Matches(change + kChangeWorldAt, kChangeWorldSig)) {
        LOGF("[standin] unexpected code in the racer vehicle functions - stand-in cars off");
        return true;
    }
    g_offManager = U32(set + kLocalAt + 11);
    g_localRacer = reinterpret_cast<LocalFn>(set + kLocalAt + 20 + static_cast<int32_t>(U32(set + kLocalAt + 16)));
    g_offIndex = U32(set + kLocalAt + 26);
    g_offRacerWorld = U32(change + kChangeWorldAt + 2);
    lm_address_t a = 0, b = 0;
    if (!LM_HookCode(set, reinterpret_cast<lm_address_t>(&SetRacerVehicle), &a) ||
        !LM_HookCode(change, reinterpret_cast<lm_address_t>(&ChangeVehicle), &b)) {
        LOGF("[standin] could not hook the racer vehicle functions");
        return true;
    }
    g_set = reinterpret_cast<SetFn>(a);
    g_change = reinterpret_cast<ChangeFn>(b);
    if (!InstallLoad(mod))
        LOGF("[standin] race car loader not found - other players' unknown cars are not replaced");
    LOGF("[standin] cars without a bundle are replaced by %u (setter %p, change %p)", g_standIn,
         reinterpret_cast<void*>(set), reinterpret_cast<void*>(change));
    return true;
}
DWORD WINAPI Waiter(LPVOID)
{
    // the game's code is decrypted after we load
    for (int i = 0; i < 120; ++i) {
        if (TryInstall())
            return 0;
        Sleep(500);
    }
    LOGF("[standin] racer vehicle setter not found - stand-in cars off");
    return 0;
}

} // namespace
void Init(uint32_t standInId)
{
    g_standIn = standInId;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = exe;
    g_dir.resize(g_dir.find_last_of(L'\\') + 1);
    if (HANDLE t = CreateThread(nullptr, 0, Waiter, nullptr, 0, nullptr))
        CloseHandle(t);
}

} // namespace standin
