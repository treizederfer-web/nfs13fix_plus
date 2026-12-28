# VehicleList / ManufacturerList donor-inheritance audit — MW2012 PC

**Date:** 2026-12-28  
**Scope:** NFS13Fix Plus current `main` runtime source, PC MW2012 VehicleList integration.  
**Status:** static source audit. This document maps fields that the patch writes/reads; it does not claim that every unknown field's native semantics are established.

## 1. VehicleList row size and current construction

The current runtime uses `kEntrySize = 0x70` (112 bytes) for every native `VehicleListEntry`.

For each ADDON, the implementation:
1. finds a native playable row matching `donorVehicleId` (checked using the DWORD at `+0x64` and bit `0x10`);
2. copies all `0x70` bytes from that row;
3. overwrites a handful of known fields and only the custom stats whose manifest mask bits are present.

Therefore an ADDON is not yet a donorless VehicleList record. Unwritten fields and omitted optional stats remain donor-inherited.

## 2. Field map established by the current source

| Offset | Current observed use | Confidence / donorless action |
|---|---|---|
| `+0x00` | VehicleId (uint32); overwritten with ADDON ID. | Confirmed by lookup hooks and row construction. |
| `+0x04` | Livery reference (uint32); ADDON constructor sets it to zero. | Field label in current diagnostics; zero is current behavior, but native livery semantics need validation before generalizing. |
| `+0x08` | Vehicle name/localized string ID; overwritten with ADDON name string. | Confirmed by current localized lookup integration. |
| `+0x0C` | Description string ID; overwritten with ADDON description ID. | Confirmed by current row constructor. |
| `+0x10` | Short-name string ID; current ADDON row sets it equal to the model/name string ID. | Observed in the row dump and constructor; UI behavior should be checked. |
| `+0x14` | ManufacturerId; overwritten with ADDON manufacturer ID. | Confirmed by maker lookup and ManufacturerList matching. |
| `+0x18` | DWORD logged as `categoryValue` in the current diagnostic. | Semantics not proven; still inherited from donor. |
| `+0x1C..+0x37` | Not mapped by current source audit. | Still inherited; must be traced or assigned a proven neutral/default value. |
| `+0x38` | TopSpeed mph (float). | Registered by native VehicleList stat setup (`sub_42ADE0` comment); custom override available. |
| `+0x3C` | Adjacent DWORD not registered in the current named stat schema. | Unknown; still inherited. |
| `+0x40` | Acceleration 0–60 seconds (float). | Named native stat; custom override available. |
| `+0x44` | Power hp (uint32). | Named native stat; custom override available. |
| `+0x48` | RolloutAcceleration (float). | Named native stat; custom override available. |
| `+0x4C` | RolloutTopSpeed (float). | Named native stat; custom override available. |
| `+0x50` | RolloutControl (float). | Named native stat; custom override available. |
| `+0x54` | RolloutStrength (float). | Named native stat; custom override available. |
| `+0x58` | RolloutOffroad (float). | Named native stat; custom override available. |
| `+0x5C` | RolloutDrift (float). | Named native stat; custom override available. |
| `+0x60` | RolloutNitrous (float). | Named native stat; custom override available. |
| `+0x64` | DWORD read by runtime as a predicate/flags field; current preflight tests bit `0x10` to decide if a native donor is playable. | Exact flag semantics and ADDON eligibility requirements are not yet proven. Do not copy or zero it blindly. |
| `+0x68` | Tier (uint16). | Named native stat; custom override available. |
| `+0x6A` | PowerRPM (uint16). | Named native stat; custom override available. |
| `+0x6C` | Year (uint16). | Named native stat; custom override available. |
| `+0x6E` | Adjacent uint16 not registered in the current named stat schema. | Unknown; still inherited. |

The named stats are registered in the native executable's VehicleList metadata setup identified in the source comments as `sub_42ADE0`. The current writer only changes a named stat when its corresponding `vehicleListStatsMask` bit is set. Thus the user-validated custom-stat path can work while omitted stat fields still inherit from the donor.

## 3. ManufacturerList row

The runtime uses `kManufacturerSize = 0x14` (five DWORDs). The read-only metadata dump observed a coherent 0x14 stride, and the first DWORD of a native record matches the VehicleList row's ManufacturerId at `+0x14`.

When creating a new manufacturer entry, the current writer appends:

| Record offset | Value currently written |
|---|---|
| `+0x00` | ADDON ManufacturerId |
| `+0x04` | ADDON manufacturer-name string ID |
| `+0x08` | Region value copied from the donor vehicle's native manufacturer record |
| `+0x0C` | zero |
| `+0x10` | zero |

The first three fields are the current code's interpretation. The semantic meaning / safe defaults of the final two fields still need callsite evidence. The region value is a functional donor dependency and must ultimately come from explicit package metadata or a verified neutral/default policy.

## 4. Other VehicleList-side donor dependencies

- `HookedVehicleMetadataPropertyQuery` targets RVA `0x0032E740` (IDA name in source comments: `sub_32D740`). For ADDON requests it simply forwards the same `propertyIndex` query using `donorVehicleId`. The stock metadata table is referenced by the function signature as `0x00FCF3DC`; the per-index property semantics are not enumerated by the current source. Map all callers and property indices before replacing this.
- `HookedSoloManufacturerConfigLookup` can optionally retry donor config index 0 when the ADDON's config lookup misses. Its enable flag is disabled by default in the audited source.
- The VehicleList manager preflight rejects the entire ADDON registration if any required native playable donor row is absent.

## 5. Do not confuse VehicleList +0x70 with CarSwap candidate +0x70

The VehicleList row ends at `+0x6F`; it has **no** `+0x70` field.

CarSwap HSM candidate rows are a different structure with a 160-byte stride. In that structure:
- `+0x64` is read as VehicleId when searching native candidates;
- `+0x70` is passed as `spawnParameter` to the native candidate builder `sub_73B440` when constructing the ADDON candidate.

This is a distinct, still-unresolved donor dependency. Do not conflate it with VehicleList metadata, and do not replace it with zero or a guessed constant. Trace the field's native producer and all consumers first.

## 6. Required next reverse-engineering work

1. Recover the complete 0x70-byte VehicleList row construction/population path and identify the semantics of `+0x18`, `+0x1C..+0x37`, `+0x3C`, `+0x64` and `+0x6E`.
2. Trace the native registration/use of the `+0x64` eligibility flags and determine what an ADDON row needs to be selectable without borrowing flags.
3. Map every caller and property index passed to `sub_32D740`; replace donor forwarding with package-owned metadata or proven defaults.
4. Confirm the full five-DWORD ManufacturerList record layout and the meaning/default policy for `+0x0C` / `+0x10`; replace donor-derived `+0x08` region with package data.
5. Separately trace CarSwap HSM `+0x70` (the `spawnParameter`) from native producer through `sub_73B440` consumers.
6. Only after these fields have a complete package contract should the runtime stop copying the donor row.

**Safety rule:** no donorless VehicleList constructor should be committed by filling unknown bytes with zero, copying one universal native template, or assuming that optional stats omitted from JSON are harmless. Every field must be populated from package data or an evidenced native default.


## 7. CarSwap HSM +0x70 — new log evidence: not a vehicle-unique donor value

The user's passive runtime log `dumps-and-other-files/NFS13Fix.log` (blob SHA `f975577f62e4abfb668a8c233d43706d923935e9`, 285 lines) contains three native HSM rows for the **same** donor VehicleId `435169`:

| HSM candidate index | VehicleId at +0x64 | DWORD at +0x70 |
|---:|---:|---:|
| 22 | 435169 | `0x00124627` |
| 54 | 435169 | `0x00124660` |
| 92 | 435169 | `0x0012465F` |

The rows are logged at lines 194, 204 and 205 of that capture. The current `AppendAddonCarSwapCandidate` loop scans native candidate rows in order and breaks on the first row whose `+0x64` VehicleId equals `definition.donorVehicleId`; it therefore selects index 22 and forwards `0x00124627` as `spawnParameter`.

The same log proves the exact current call/result:
- line 206: ADDON `2000000100` receives `initialVehicleId=0`, `spawnParameter=0x00124627`, `selectionKey=2000000100`, `noSpotKey=0`, `reservedKey=0`;
- line 207: `sub_73B440` returns 0 and the output row is readable with spawnParameter still `0x00124627`, transform mode `0xFFFFFFFF`, state 0;
- line 208: ADDON candidate is added at index 184 (`184 -> 185`);
- line 216: the ADDON candidate is armed with player transform.

### Interpretation

This is direct evidence that the current `+0x70` HSM value is **not a unique property of VehicleId 435169**. Three native candidate rows carrying the same VehicleId have three different values. It may be a per-candidate Jack Spot / spawn context / action parameter, but its exact semantics are not yet established.

Do not:
- describe `0x00124627` as the GT-R's canonical spawn parameter;
- keep the current "first matching VehicleId" rule as a generic donorless implementation;
- substitute zero, a fixed literal, or a value from a different native vehicle;
- assume that one of these values is valid for a direct no-spot CarSwap action.

### Required next trace

Trace the native producer of the HSM row's `+0x70` and every consumer that reads it before or inside `sub_73B440` and the subsequent CarSwap transition. Determine whether the field is:
- a Jack Spot / world spawn identifier;
- a per-candidate action/config key;
- a transform or spawn profile selector;
- or another context-dependent value.

Then establish what a donorless ADDON with no physical Jack Spot should pass, using native call-path evidence and a controlled runtime test. Keep this distinct from the 0x70-byte VehicleList row documented in sections 1–3: the HSM candidate is a separate 160-byte structure.

