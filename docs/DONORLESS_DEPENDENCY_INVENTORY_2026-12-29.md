# Donorless dependency inventory — MW2012 PC

**Date:** 2026-12-30 (consolidated static status)  
**Branch:** `main`  
**Scope:** current NFS13Fix Plus runtime source, NFS13 Addon Maker production retargeter, and the archived GT-R 435169 HI/LO BNDL graph.  
**Method:** source review and static disassembly of the existing PC runtime dump. No diagnostic hooks/builds, runtime experiments or in-game tests were added or run for this report.

## 1. Executive conclusion

The ADDON runtime is still donor-backed. The dependency is not a single field that can be removed from JSON: it spans native catalogue construction, metadata, full-ResourceID lookup retries, CarSwap candidate paint selection, and package graph retargeting/ownership.

The **next blocking subsystem** remains the package-aware resource resolver and resource ownership contract. The native resource manager keys records by full 64-bit ResourceID split into low/high DWORDs; the C++ hook parameter named `resourceType` is ResourceID.high32, not BNDL `type_id`. The BNDL `type_id` is looked up in the dynamic descriptor index built at `manager+0x27D00` by `BNDL_BuildTypeHandlerRegistry_AD11D0` and queried by `BNDL_FindTypeHandlerByID_ACFDE0`; its descriptor is stored in resource-record `+0x38`, while `import_offset` is stored at `+0x3C`. The special key `0x20` supplies a descriptor value used for record allocation at `+0x18`; stream is the separate BNDL row byte `+0x43`. The type registry, factories and target handlers/vtables are now documented. The remaining major BNDL blocker is exact ownership classification for the 94 distinct ResourceIDs in the GT-R's 235 unresolved-import references per HI/LO variant. Child lookup scope is manager-wide, without parent-context restriction.

The static reverse has started at:
- `sub_ADB7A0` — Queue2 worker consumer;
- `sub_AD0FD0` / `sub_AD0F60` — full ResourceID low/high lookup;
- `sub_AD4810` — key-pair table lookup;
- `sub_AD27F0` — 72-byte record insertion;
- `sub_AD29C0` — resource-record resolution;
- `sub_ACFDE0` — descriptor key/value table lookup;
- `sub_ADEB10` — bundle parsing.

The full-ResourceID-pair-to-record mechanics, BNDL `import_offset`/`type_id` retention and type_id→descriptor lookup are established. The concrete factories and handler/vtable mappings are documented later in this report. Still unresolved are the outer HI/LO stream-context selection policy, exact package/shared ownership for external imports, the full semantics of special key `0x20`, and some upstream per-type virtual dispatch callsites. Do not change runtime routing until the resource ownership and context contract is settled.

## 2. Functional donor dependencies in NFS13Fix Plus

Source: `src/vehiclelist_addon.cpp` (current main blob `88d8dbaa34b80e60c16f010401205a95d0f055a0`) and `src/addon_config.cpp`.

| Path | Current donor use | Classification | Donorless replacement |
|---|---|---|---|
| `addon_config.cpp::ParseDefinition` | Only schemaVersion 1 is accepted; `vehicleId`, `donorVehicleId`, `manufacturerId` and `model` are mandatory (ParseDefinition, approx. lines 395–420). | Manifest blocker. | Introduce package schema v2 only with the package registry/resolver contract. Preserve v1 as a legacy migration path. |
| `ValidateExistingLayout` | Requires a native VehicleList row matching `donorVehicleId` and playable flag bit `0x10` in row `+0x64`; registration aborts without it (approx. lines 832–940). | Functional hard dependency. | Validate package-owned roots and populate native row semantics without requiring a donor row. |
| VehicleList ADDON row | Allocates a new array, copies the donor's full `0x70` bytes, then overwrites selected IDs/text and only the stats named in `vehicleListStatsMask` (approx. lines 1458–1490). | Functional inheritance. | Decode every field, including currently unknown/unwritten fields, and source all values from manifest/package or proven native defaults. |
| ManufacturerList ADDON row | Reads the donor VehicleList row's ManufacturerId, then reads that native manufacturer record's region at `+0x08` and copies it into the new 5-DWORD record (approx. lines 1495–1530). | Functional inheritance. | Package metadata for region/country, or an evidenced neutral/native default. The semantics of record `+0x0C/+0x10` still need proof. |
| `HookedVehicleMetadataPropertyQuery` | For every ADDON property request, calls the native query again with `definition->donorVehicleId` (approx. lines 4037–4050). | Functional direct alias. | Enumerate caller/propertyIndex semantics; serve each from package-owned metadata or a proven neutral property. |
| `HookedSoloManufacturerConfigLookup` | On ADDON config index 0 miss, may retry with donor ID when `g_enableAddonNOnlineFallback` is enabled (approx. lines 4185–4210). | Functional but optional/gated; flag is false by default in audited source. | Map index 0 and callers; remove donor retry before declaring v2 standalone. |
| `HookedVehicleResourceQueue2KeyLookup` | Calls the requested full ResourceID pair (low/high DWORDs) first. On miss, a ResourceID.low32 equal to the ADDON VehicleId is retried using the donor VehicleId. For ResourceID.high32 == 0 (still named `resourceType` in the current C++ hook), ADDON vehicle-sound or competitor-sound keys are converted to donor-derived low-DWORD IDs and retried (approx. lines 10341–10600). | Core functional fallback. | Package-context-aware Resource Resolver. Missing mandatory package keys must fail closed, not query a donor. |
| Audio key helpers | `VehicleSoundKey(id)` and `CompetitorSoundKey(id)` compute reflected CRC-32 over `<id>_vehiclesound` / `<id>_competitorsound`; on miss, the hook reapplies the suffix to `donorVehicleId`. For GT-R 435169 the exact CRCs are the low32 of full ResourceIDs `0x00000000642D499F` / `0x00000000C5F44DA8`, both BNDL `type_id=0x207`. | Functional donor-derived roots in the current sample. | Package-owned audio roots/children or explicitly shared keys, with donor retry removed. This 435169 crosswalk is profile evidence, not a universal mapping for every vehicle. |
| `AppendAddonCarSwapCandidate` | Scans 160-byte HSM rows for `row+0x64 == donorVehicleId`, reads `row+0x70`, and passes it into native candidate construction (approx. lines 6520–6690). | Functional CarSwap dependency. | Use the package's own `defaultVehiclePaintSelectionId`, which is the 32-bit GameChangerID from `VehiclePaint+0x74`. The current runtime does not yet read this manifest/package value. |
| Handling recognition | `FindAddonHandlingResourceDefinition` recognizes `key == vehicleId + 23` (lines 98–105). The Maker's current retarget profile also has a +23 HandlingBehaviour fallback. | Profile-specific identity heuristic, not a generic key contract. | Resolve the HandlingBehaviour edge from the VehicleComponent/resource graph, then register its true runtime key. |
| Physical root | Current diagnostics identify the ADDON physical record when ResourceID.low32 equals VehicleId and ResourceID.high32 is `0x01000002` (around lines 10050–10090). Queue2's generic VehicleId-miss fallback can still redirect this root to the donor. | Package root is observed; fallback remains functional. | Make the root and all child keys package-owned; propagate package context through nested asynchronous requests. |

### 2.1 Donor reads that are not current functional dependencies

These must not be mixed with the hard dependencies above:

- `PrimaryAddonDonorVehicleId` reads used for the donor-side EasyDrive resource-pair comparison and manufacturer/model snapshots are diagnostic-only. In `HookedEasyDriveSoloPopulate`, the functional ADDON loop finds the ADDON's own VehicleList entry, reads its own `+0x2C` resource key, resolves its pair and appends the ADDON model and no-spot child. The donor pair is only logged after the functional work and is not passed into the ADDON builder.
- `IsConfiguredAddonDonor` checks in EasyDrive model-state/resource observers are behind `g_enableDiagnostics`; the normal path returns directly to the native function.
- `IsAddonSoloLookupId` includes configured donor IDs, but its calls in `HookedSoloManufacturerMembership` and `HookedSoloManufacturerResourceItemEligibility` only drive diagnostic snapshots/logging. They do not change the native membership result.
- `HookedVehicleBundleLoadRequest` calls the native loader using the requested ID; the donor predicate only decides whether a trace line is emitted.
- The CarSwap HSM +0x70 read is not diagnostic: it is passed to the native candidate builder and remains functional donor coupling.

## 3. Native list fields that still inherit donor data

The separate field audit remains authoritative for exact offsets: `VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md`.

- VehicleList row size: `0x70` bytes. Known overwritten fields include VehicleId `+0x00`, livery/default `+0x04`, name/description strings `+0x08/+0x0C`, short name `+0x10`, ManufacturerId `+0x14`, and optional named stats from `+0x38) onward.
- Still inherited unless replaced by an explicit stat mask: category/unknown area `+0x18`, opaque `+0x1C..+0x37`, adjacent field `+0x3C`, eligibility/flags `+0x64`, and `+0x6E`. Omitted optional stat fields are inherited too.
- ManufacturerList record size: `0x14`. Fields `+0x00` and `+0x04` are interpreted as ManufacturerId and name StringId; `+0x08) is donor-derived region; `+0x0C/+0x10) are currently zero but not semantically decoded.

Do not zero-initialize the row or use one native row as a universal template.

## 4. Donorless status by requested vehicle subsystem

This table distinguishes **explicit donor aliases in NFS13Fix code** from **mandatory BNDL ownership that has not yet been resolved end-to-end**.

| Subsystem | BNDL evidence in GT-R 435169 | Explicit runtime donor alias currently found | Remaining static work |
|---|---|---|---|
| Catalogue / HSM | VehicleList/ManufacturerList roots and 160-byte HSM CarSwap rows. | Yes: full VehicleList row clone, manufacturer region, donor HSM paint-selection key; property metadata forwarding. | Complete VehicleList row semantics and property indices; package-owned manufacturer metadata and CarSwap key. |
| Engine audio / competitor audio | GT-R Queue2 roots `VehicleSound` 0x207 are mapped for both CRC keys; the motor root imports 5 `GenesysObject` 0x015 + 3 `Wave` 0x081, competitor root imports 3 `GenesysObject` 0x015. `Ginsu` 0x080 is registered but absent from these two roots. `Vehicle_Sound+0x10` separately resolves to a GenesysObject in `SOUND/METALCAR.BNDL`. | Yes: Queue2 fallback recalculates both keys from donor ID after initial miss. | Package-owned/shared ownership for roots and all children; remove donor fallback; investigate manager-wide duplicate ResourceID selection. Do not generalize the GT-R graph. |
| Wheels / tyres / rims | `SuspensionWheel` ×4, `WheelDamage` ×4, `WheelSizes` ×2, two `WheelSuspensionConstraint`, two `WheelSuspensionSpringConstraint`, `TyreVfxBehaviour`; HandlingBehaviour contains Tyres. | No separate wheel-specific donor fallback name was found in the audited runtime source. Generic root/child Queue2 misses may still reach donor aliases. | Trace model/rim visual resources through GraphicsSpec/Model; distinguish tyre physics, wheel constraints, damage, VFX and rendered rim geometry. |
| Physics / handling | `RaceCarPhysicalDefinition` and `HandlingBehaviour`, whose object graph links aero, engine, braking, steering, suspension, tyres and related behaviours. | Yes at the root on miss via generic VehicleId→donor Queue2 fallback; Handling key identity still uses +23 heuristic. | Prove root and child key producers, actual object/array links and type/stream mapping across a second structurally different car. |
| Camera | `VehicleCameraContainer` and `CameraGameplayShakeEffect`. | No dedicated camera donor alias found in the current runtime source inventory. | Trace camera key producers, container dependencies, runtime ResourceID pair, BNDL type_id and package ownership. |
| Collision | `RaceCarPhysicalDefinition` imports physical child data; graph includes ConvexHull type 0x303. | No explicit ConvexHull donor alias identified. Generic parent/child key resolution may still be donor-backed. | Resolve the physical import closure, ConvexHull ownership and HI/LO variants; map each child key to its typed BNDL target. |
| Model / materials / textures / LOD | HI/LO VehicleGraphicsSpec roots; graph type registry includes Model 0x051, Material 0x002, Texture 0x001, Renderable 0x005 and related rendering resources. | No separate per-LOD donor alias found. Generic root-key miss fallback and incomplete package graphs remain risks. | Follow GraphicsSpec through all models/LODs, material/texture/renderable/shader dependencies and identify shared game resources. |

The absence of a named wheel/camera/collision/LOD fallback in the current source is **not proof** those systems are donor-independent. Their BNDL dependencies and runtime key routes are not yet fully traced.


## 4.1 Cross-package ResourceID isolation — mandatory allocator contract

The static resolver audit establishes that nested BNDL imports call `sub_AD0FD0` with the full child ResourceID and search the primary map followed by every attached context; the parent package/context is not an input restriction. Therefore two concurrently attached ADDON graphs cannot safely own the same full 64-bit ResourceID.

Addon Maker must assign every package-owned resource a deterministic full 64-bit ResourceID from an immutable package identity and stable logical resource key, retaining the valid namespace required by that resource family. The allocator must validate exact full-64-bit uniqueness against the installed game's resource catalogue and all concurrently loadable package-owned graphs before publication. A deterministic, versioned, domain-separated hash may generate candidates, but hash output is not proof of uniqueness: collisions must fail closed or be resolved by a deterministic, recorded procedure.

The same logical resource paired across HI/LO must keep the same identity; variant-specific resources remain distinct and HI/LO graphs remain separate. `game_shared` ResourceIDs are preserved unchanged and explicitly catalogued. GCID/UniqueId fields remain separate schema-defined domains and are rewritten only when ownership semantics are proven. This is a normative design requirement derived from the resolver's manager-wide lookup, not a claim that a real collision has already been observed or that an allocator is implemented.

## 5. BNDL graph facts and Maker limitations

Evidence files:
- `dumps-and-other-files/contexte/GTR_435169_RESOURCE_GRAPH_V3_2026-12-28.md`.
- `dumps-and-other-files/gtr-egoist-435169-nested-identity-report-v3.json`, blob `f4c0c3608227fa632bda231f1d14e3b1547f62d3`.
- Addon Maker `src/nfs13_addon_maker/retarget.py`, blob `a16c54718811626518997df5d04761f6b3ef78d0`.
- Addon Maker `src/nfs13_addon_maker/genesys.py`, blob `a4caa7156b43aa5705f7b5786fa3d300dbd2693c`.

Verified GT-R graph:
- HI: 167 nodes, 550 data edges, 235 imports unresolved inside this vehicle BNDL.
- LO: 174 nodes, 584 data edges, 235 imports unresolved inside this vehicle BNDL.
- 100 ResourceIDs in common and 241 in their union before GraphicsSpec root normalization.
- After root normalization: 66 HI-only, 73 LO-only IDs and 146 stream-placement differences.
- The unresolved imports may be game-global or in other vehicle bundles; they are not automatically missing resources.
- The nested object report lists 42 GenesysObjects per variant, with the same object ResourceID set and same nested UniqueId layout/values across HI/LO in that report. It also reports 539 nested UniqueId instances per variant; this does not authorize rewriting every one.

Maker limitations:
1. `reachable_objects()` in `genesys.py` follows import edges only when the target resource type is GenesysObject `0x015`. Non-Object types are treated as leaves.
2. The broader read-only ResourceGraph v3 inspector can traverse additional recognized data types, but this broader walker is not yet a production ownership-aware retargeter/serializer.
3. `retarget.py` discovers roots using schema/GCID evidence, but its validated profile still contains the HandlingBehaviour +23 fallback and five physical child assumptions source+4..+8.
4. The current identity update window is sourceVehicleId through sourceVehicleId+0x100. This is a profile limit, not a universal vehicle identity range.
5. The retarget report explicitly preserves mesh/model/material/texture ResourceIDs. This is not sufficient to guarantee collision-free independent packages or complete LOD/model autonomy.
6. HI and LO must remain separate catalogues. Root normalization is only a comparison aid, not permission to merge variants or streams.

Important distinction: `sourceVehicleId` in REPLACE→ADDON identifies the input asset being converted; it is not the runtime `donorVehicleId`. A package is standalone only after it has its own graph and the runtime no longer consults that source vehicle.

## 6. Static reverse of the native resource lookup — first pass

Local source dump:
- `MW2012-runtime-text_IDA_00401000_B80E81.bin`
- SHA-256 `7736093c9cbc517139f78deef4edb35a08dbc9b408f1a7a6c4e33ac161ffdde4`
- IDA image base `0x00400000`; raw segment begins at `0x00401000`.

### 6.1 PC BND2 resource-table row

The Maker reader `src/nfs13_addon_maker/bndl.py` and native parser agree on an entry stride of `0x48`:

| Entry offset | Field | Type |
|---:|---|---|
| `+0x00` | Full ResourceID | u64 |
| `+0x38` | `import_offset` | u32 |
| `+0x3C` | BNDL `type_id` | u32 |
| `+0x40` | `import_count` | u16 |
| `+0x42` | Resource flags | u8 |
| `+0x43` | Stream | u8 |

Queue2's key pair is the ResourceID QWORD split into low/high DWORDs. BNDL `type_id` and `stream` are separate fields; neither is ResourceID.high32. The type_id is a lookup key into the parser's descriptor table.

### 6.2 Native functions and established fields

| Function | IDA VA | PE RVA | Static finding |
|---|---:|---:|---|
| Queue2 worker `sub_ADB7A0` | `0x00ADB7A0` | `0x006DB7A0` | Consumes resource work items and passes the ResourceID low/high pair to Queue2 lookup. |
| Queue2 manager lookup `sub_AD0FD0` | `0x00AD0FD0` | `0x006D0FD0` | Searches ResourceID-pair maps and returns a 0x48-byte resource record. |
| Primary map lookup `sub_AD0F60` | `0x00AD0F60` | `0x006D0F60` | Calls `sub_AD4810` against the primary ResourceID map at `manager+0x198`. |
| ResourceID-pair helper `sub_AD4810` | `0x00AD4810` | `0x006D4810` | Searches a sorted table for an exact match of both ResourceID DWORDs. |
| Record insertion `sub_AD27F0` | `0x00AD27F0` | `0x006D27F0` | Writes ResourceID low/high to runtime record `+0x00/+0x04`; copies the descriptor value resolved from BNDL `type_id` to record `+0x38`, and the BNDL `import_offset` to record `+0x3C`; inserts the ResourceID pair into the selected context map. |
| Import resolver `sub_AD29C0` | `0x00AD29C0` | `0x006D29C0` | Resolves an import from ResourceID low/high and uses import-entry `raw_offset +0x08` to relocate the referring chunk. High bit selects an 8-byte handle slot; the ordinary branch writes the resolved pointer form. |
| Bundle context selector `sub_ACFDD0` | `0x00ACFDD0` | `0x006CFDD0` | Selects a context entry by index from a table with 0x210-byte stride. |
| Context-local key/value lookup `sub_ACFDE0` | `0x00ACFDE0` | `0x006CFDE0` | Searches 8-byte key/value entries (count at `+0x04`, pointer at `+0x08`), returns the second DWORD for a matching first-DWORD key. Exact semantic names remain unresolved. |
| Bundle parser `sub_ADEB10` | `0x00ADEB10` | `0x006DEB10` | Walks 0x48-byte BNDL rows, reads the stream byte at `+0x43` and selects a stream-specific context when it differs from the active stream. |

### 6.3 Resource-manager context layout

- `sub_AD0FD0` first searches the primary ResourceID-pair map at `manager+0x198`, then iterates attached bundle contexts.
- Attached-context count is at `manager+0x16C`; the context-pointer array begins at `manager+0x170` with 4-byte pointer entries.
- Each context has its own ResourceID-pair map at `context+0x198` and its own 0x48-byte resource records at `context+0x140 + recordIndex*0x48`.
- `sub_ACFDD0` selects a context using an index into a 0x210-byte-stride table.
- `sub_ADEB10` reads each BNDL row's stream at `+0x43`. If it differs from the active stream selection, it follows a stream-indexed context path using `sub_ACFDD0`.
- The current Queue2 C++ hook calls its second DWORD parameter `resourceType`. Static code shows that it is ResourceID.high32. The sound fallback predicate `resourceType==0` is therefore `ResourceID.high32==0`. The observed Physical root uses low32=VehicleId / high32=`0x01000002`.

### 6.4 Descriptor lookup evidence

`sub_ACFDE0` has only two direct callsites in the scanned PC `.text`:
- `0x00ADECDE` inside `sub_ADEB10`: the caller loads the BNDL row DWORD at `row+0x3C` (the BNDL `type_id`) into the argument register and calls `sub_ACFDE0`. The helper searches its local 8-byte key/value table and returns the second DWORD for that `type_id`. The return is saved into the parser's local resource-description structure and participates in the subsequent record-preparation path. This is strong evidence that the first table is a **BNDL type_id → parser descriptor value** map.
- `0x00ADEDC6` in the same parser: the caller passes constant `0x20` to the same helper. The returned pointer-like value is dereferenced at `+0x28` and copied into the subsequent resource preparation structure. The semantic label of this special `0x20` entry and its `+0x28` field are not established yet; do not call it a parser callback/function pointer without more proof.

The descriptor lookup is no longer an arbitrary unknown key/value map: BNDL `type_id` selects a handler descriptor stored in record `+0x38`; special key `0x20` supplies the allocation alignment value stored in record `+0x18`. The descriptor's full class/vtable mapping remains unresolved, but the dispatch (`+0x1C`) and cleanup (`+0x18`) vtable roles are observed. The record `+0x18` value is consumed as a rounding/alignment parameter by the four chunk-buffer allocation paths.

`sub_ACFDE0` has only those two direct callsites in the scanned `.text`; `sub_ACFDD0` has multiple callers, including the bundle parser and Queue2 worker, so stream-context flow must be followed separately.

### 6.5 Descriptor dispatch, chunk allocation and child materialization

**The two descriptor values now have distinct native roles:**

- **`record+0x38` — type-specific resource handler interface.** `sub_ACFE80` (`0x00ACFE80`) iterates attached bundle contexts, selects records with status byte `2`, obtains the descriptor pointer at `record+0x38`, and requires `descriptor+0x24 == 1`. It then invokes the descriptor vtable entry at `+0x1C` with the chunk buffer `record+0x28` and the caller's extra argument. The only direct callsite to this dispatcher in the scanned `.text` is `0x0086CFB9` (caller begins `0x0086CF80`).
- **Cleanup method.** `sub_AD2710` (`0x00AD2710`) invokes the same descriptor vtable entry at `+0x18` with `record+0x28`, then releases the four chunk buffers / allocator IDs. `sub_AD0E50` and other context teardown paths repeat that virtual cleanup call. So the vtable protocol is at least: `+0x1C` = processing/dispatch path (gated by descriptor flag `+0x24`), `+0x18` = cleanup path. Do not invent public names for these methods or descriptor classes yet.
- **`record+0x18` — chunk allocation alignment/quantum.** The special `sub_ACFDE0(0x20)` result's member `+0x28` is copied into parser input `+0x18` and then resource record `+0x18`. `sub_AD2650` (`0x00AD2650`), called during `sub_AD27F0` registration, processes four chunk buffers using record size fields `+0x08/+0x0C/+0x10/+0x14`. For each chunk it calls `sub_AD1AC0` (`0x00AD1AC0`) and passes record `+0x18` as its third allocation parameter. `sub_AD1AC0` performs the arithmetic `(requestedSize + alignment - 1) & ~(alignment - 1)` before selecting the allocation path. This strongly establishes the value as a **buffer alignment / allocation granularity parameter**, although its Genesys field name and constraints are not yet proven. The allocator also has special branches around values `<= 0x10`; don't assume arbitrary values are supported.

**Imported-child materialization:**

- `sub_AD2AC0` (`0x00AD2AC0`) iterates attached contexts and records whose state flag has bit `2`. Per-context import counts come from `context+0x160[index]`; the import table start is `record+0x28 + record+0x3C` (chunk buffer plus `import_offset`).
- Each 16-byte import entry provides the full ResourceID low/high pair at `+0x00/+0x04` and `raw_offset` at `+0x08`. The function resolves the child by calling `sub_AD0FD0` with that ResourceID pair. If `raw_offset` has the high bit set, it patches an 8-byte handle slot in the parent's chunk buffer; otherwise it writes the child's chunk-data pointer (`child record+0x28`) into the 4-byte pointer slot.
- This is direct static evidence that the native BNDL import graph is materialized recursively/through child ResourceID lookups, rather than only loading root objects. The exact context scope of the child lookup is clarified in §6.6 below: it is manager-wide, not parent-scoped.

### 6.6 Manager-wide child lookup, package isolation and registry source

**The native child resolver is not parent-context constrained:**

- `sub_AD2AC0` calls `sub_AD0FD0` with the resource-manager pointer (`manager`), the child ResourceID low/high pair and output/lookup parameters. It does not pass the parent resource context as an input restriction.
- `sub_AD0FD0` first searches the manager's primary ResourceID map (`manager+0x198`). On miss, it loops the entire attached-context list: count at `manager+0x16C`, context pointers at `manager+0x170 + index*4`; each context has its own ResourceID map at `context+0x198` and resource records at `context+0x140 + index*0x48`.
- On a match, `sub_AD0FD0` returns the record pointer and writes the matched context pointer through an output parameter. That output reports which context won; it does not constrain the lookup to the parent context.
- **Implication:** if two attached ADDON package contexts contain the same full 64-bit ResourceID, the lookup can return whichever matching context is found first (after the primary map). This is a credible cross-package alias/cross-contamination risk; no actual collision was demonstrated in this static pass. A donorless package system must guarantee full ResourceID uniqueness across all simultaneously installed package-owned graphs, or add explicit owner/context-aware resolution. Intentionally shared global game resources must be represented separately as approved shared dependencies.

**Where the BNDL type descriptor registry comes from (corrected static provenance):**

- `BNDL_BuildTypeHandlerRegistry_AD11D0` (`0x00AD11D0`) creates the dynamic descriptor index at `manager+0x27D00`. The object stores its entry count at `+0x04` and its 8-byte key/value pair array pointer at `+0x08`.
- `BNDL_FindTypeHandlerByID_ACFDE0` (`0x00ACFDE0`) performs the lookup by BNDL `type_id`. Factories create descriptor instances; their numeric type key is at descriptor `+0x24`, and the descriptor pointer is stored in each index entry.
- `BNDL_InitializeHandlerRegistry_AD16A0` (`0x00AD16A0`) is part of the startup chain; `sub_486D00` registers descriptor factories, `sub_487700` supplies the factory table, and `sub_AD11D0` populates the manager index.
- `BNDL_InitializeLoaderWorker_AD7BE0` (`0x00AD7BE0`) passes the manager's actual index pointer to each worker's `worker+0x4C`. `BNDL_ParseBundleResourceTable_ADEB10` (`0x00ADEB10`) reads BNDL `type_id` from row `+0x3C`, passes it to `BNDL_FindTypeHandlerByID_ACFDE0`, and passes the returned descriptor to `BNDL_ConstructResourceRecord_AD27F0`, which stores it in resource-record `+0x38`.
- `0x00F90D60` is **not** the BNDL registry: it is a UTF-16 `.rdata` string (`spike strip deploy`) referenced by `InputDeviceManager_Initialize_410820` for the separate Input Device Manager object. The write to an object field `+0x4C` in that function is not the worker's `+0x4C` dataflow used by the BNDL parser. Same offset does not establish same object or registry.
- The earlier hypothesis that the `sub_410820` object's `+0x4C` value was the BNDL registry is withdrawn. The dynamic index and exact handler mappings are established by the manager/worker/parser dataflow above and are detailed in section 23 and the IDA symbol register.

### 6.7 Remaining uncertainty

The full 64-bit ResourceID lookup, type descriptor resolution, handler factory/vtable mapping, record cleanup slots, import-offset retention, child ResourceID materialization and generic `raw_offset` fixups are now statically documented. Remaining questions are narrower:

- The precise stream-context selection policy at the outer bundle-load boundary and its mapping to HI versus LO.
- The meaning and permitted values of the special `type_id=0x20` allocation/alignment descriptor beyond the observed power-of-two rounding behavior.
- The upstream dispatcher(s) for handler vtable slots `+0x00/+0x04/+0x08` and the invocation path for slot `+0x0C`; per-type slot bodies are documented, but the BND2 lifecycle caller is not fully proven.
- Exact ownership of the 94 distinct full ResourceIDs referenced by the 235 `unresolved_imports` entries in each GT-R HI/LO variant. This is the current blocking scan; it is not evidence that these targets are missing.
- The manager-wide child lookup can see duplicate full ResourceIDs across attached contexts. The actual winning copy (vanilla donor versus ADDON copy) has not been proven for the two GT-R audio roots.

The remaining donorless resource blocker is ownership classification and context-safe identity policy, not discovery of the BNDL type registry.
## 7. Priority and next static action

**Current blocker:** exact game-wide ownership classification of the 94 ResourceID targets in the GT-R HI/LO `unresolved_imports` sets. The type registry is already resolved; `0x00F90D60` is a UTF-16 `.rdata` string (`spike strip deploy`), not a type registry.

**One next action:** on the machine with the complete installed PC BNDL root, run `inspect_bndl_import_graph.py --resource-graph-report <GTR graph JSON> --bndl-root <full game BNDL root> --output <catalogue JSON>`, then `classify_resource_graph_unresolved_imports.py --resource-graph-report <GTR graph JSON> --global-import-report <catalogue JSON> --output <classification JSON>`. The exact filter reads both `nodes[].resource_id` and `unresolved_imports[].resource_id`, and direct ResourceTable target coverage is mandatory.

Require 94/94 exact ResourceID coverage, all bundle files scanned, zero scan/read errors, direct ResourceTable matches, HI/LO owner provenance, and inspection of all duplicate locations. A target found only in another vehicle's bundle is not automatically `game_shared`; absence means only absent from the fully scanned BNDL root. The current environment does not contain the full game root, and the previous ResourceGraph v3 Actions artifact is expired/404, so this scan is not yet executed.

Only after publication and review of the ownership report should manifest v2 be reopened. Do not generalize the GT-R counts/topology to all vehicles. The audio CRC-to-0x207 crosswalk is established for this GT-R profile; vanilla-vs-ADDON duplicate resolution remains statically ambiguous.

## 8. Historical assumptions explicitly superseded

- The HSM CarSwap candidate row `+0x70` is a VehiclePaint selection key validated against `VehiclePaint+0x74`; it is not a generic spawnParameter and not a 64-bit BNDL ResourceID.
- A VehicleList row has size `0x70` and ends at `+0x6F`; it has no VehicleList `+0x70` field.
- ResourceID (64-bit), GameChangerID/selection keys (32-bit), runtime ResourceID low/high pair, BNDL `type_id`, stream, import `raw_offset`, VehicleList/HSM offsets and VehiclePaint GameChangerID are separate domains.
- GT-R's +23/+4..+8 identity profile is not a universal contract.


## 7. Static correction — 0x00F90D60 is not the registry; dynamic index located (2026-12-29)



Le PE complet confirme que `0x00F90D60` appartient à `.rdata` et contient la chaîne UTF-16 `spike strip deploy`. La valeur est écrite dans l'objet Input Device Manager par `sub_410820` ; elle n'est pas la registry BNDL. Cette fausse piste est close.



La vraie table de descripteurs est construite au démarrage par `BNDL_BuildTypeHandlerRegistry_AD11D0` dans l'index à `manager+0x27D00` (count `+0x04`, tableau de paires clé/valeur à `+0x08`). `BNDL_FindTypeHandlerByID_ACFDE0` effectue la recherche par BNDL `type_id`. Les workers reçoivent le pointeur d'index via `worker+0x4C`; `BNDL_ParseBundleResourceTable_ADEB10` lit `row+0x3C` et passe le type à ce resolver.



Le mapping type_id→factory/handler/vtable est documenté ci-dessous, notamment pour `VehicleSound 0x207`, `Ginsu 0x080`, `Wave 0x081` et `WaveContainerTable 0x082`. Les anciennes notes de cette section qui classaient les handlers comme inconnus sont supersédées par ce mapping et par le registre IDA central. Aucun code runtime, hook ou test en jeu n'est impliqué.

## 2026-12-29 — Follow-up static crosswalk: `sub_ADF170` state-method table (not the BNDL registry)

Static inspection found a function/state-method pointer table at `0x00F98F64`, with `sub_ADF170` at `0x00F98F70`. `sub_424B20` installs pointers to this table at fields `object+0x68` and `object+0x188`. This evidence describes a method/state table associated with those objects; it does **not** identify the BNDL type descriptor registry.

The earlier attempt to connect this table and an object `+0x4C` field to the type registry is superseded. The true BNDL registry is the dynamic index at `manager+0x27D00`, constructed by `BNDL_BuildTypeHandlerRegistry_AD11D0` and queried by `BNDL_FindTypeHandlerByID_ACFDE0`, as documented in section 23. Do not infer handler mappings from the `0x00F98F64` state-method table or from the unrelated Input Device Manager string at `0x00F90D60`.

## 23. 2026-12-29 — IDA complet : registry BNDL type_id → descripteur → vtable

L'IDB actif est `D:\EA\Need for Speed(TM) Most Wanted\NFS13_dump.exe.i64` (PE32/i386, imagebase `0x00400000`, SHA-256 IDB `a66cf8ed4c8e9af3ffffb23cd6dbfbda3282a9915f0e614e727b0f6f7aa87f2d`). Le dump complet contient `.text`, `.rdata` et `.data` ; cette conclusion ne dépend d'aucun hook ou comportement runtime.

### Provenance de la registry

- `0x00F90D60` n'est pas la registry. `sub_40F310` crée l'objet nommé `Input Device Manager`, puis appelle `sub_410820`; ce dernier assigne `&off_F90D60` à `object+0x4C`. Les octets de `0x00F90D60` commencent par la chaîne UTF-16 `spike strip deploy`. L'adresse est dans `.rdata` et la seule xref utile est l'initialisation Input Device Manager.
- La registry réelle est un index dynamique construit par `sub_AD11D0`, appelé depuis `sub_AD16A0` dans le setup effectué par `sub_487700`. `sub_486D00` crée d'abord une liste de factories de descripteurs ; `sub_487700` passe sa base et son nombre à `sub_AD16A0`.
- `sub_AD11D0` initialise l'objet à `manager+0x27D00`. Ses champs : `+0x04` = count des entrées, `+0x08` = pointeur vers tableau de paires 8 bytes. Pour chaque descripteur `d` créé par les factories, l'entrée contient clé `DWORD d+0x24` et valeur `d`.
- `sub_ACFDE0` fait une recherche linéaire sur cette table (clé/valeur). Les workers reçoivent le pointeur `manager+0x27D00` dans `worker+0x4C` via `sub_AD7BE0`. `sub_ADEB10` lit le BNDL `type_id` à `row+0x3C`, appelle `sub_ACFDE0` à `0x00ADECDE`, et transmet le descripteur retourné à `sub_AD27F0`, qui le place en `record+0x38`. La liaison entre le BNDL `type_id`, la clé du descripteur et le pointeur de handler est donc démontrée.

### Correspondances demandées

| BNDL type_id | Type | Factory / initializer | Vtable handler | vtable +0x18 cleanup | vtable +0x1C callback |
|---:|---|---|---|---|---|
| `0x001` | `Texture` | `sub_491E20 → sub_409500` | `off_FA1610` | `sub_4095C0` | `sub_409630` |
| `0x002` | `Material` | `sub_491E90 → sub_9E3BC0` | `off_FA1630` | `sub_9E3BF0` (nullsub) | `sub_ACF480` (nullsub) |
| `0x015` | `GenesysObject` | `sub_4927C0 → sub_AC52F0` | `off_FA18D0` | `sub_ACF430` (nullsub) | `sub_ACF480` (nullsub) |
| `0x051` | `Model` | `sub_492830 → sub_9E3C00` | `off_FA18F0` | `sub_ACF430` (nullsub) | `sub_ACF480` (nullsub) |
| `0x207` | `VehicleSound` | `sub_493400 → sub_42B860` | `off_FA1C50` | `sub_ACF430` (nullsub) | `sub_ACF480` (nullsub) |
| `0x303` | `ConvexHull` | `sub_493860 → sub_42B530` | `off_FA1D90` | `sub_42B550` (nullsub) | `sub_ACF480` (nullsub) |

Le pointeur de handler enregistré dans `record+0x38` est une instance construite à l'initialisation ; `off_FA...` désigne la vtable statique de cette instance. Les valeurs de type viennent des wrappers `sub_ACFF30` / équivalents, qui affectent le champ `+0x24` et le nom de type.

### Comportement des dispatchers

- `sub_ACFE80` teste `handler+0x24 == 1` avant d'appeler `vtable+0x1C` avec `record+0x28`. Comme le champ `+0x24` est le type numérique, ce chemin est déclenché spécifiquement pour `Texture` (`type_id=1`) ; il n'est pas le dispatcher universel de tous les handlers.
- Le callback Texture `sub_409630` vérifie l'état via `dword_10EAC98/sub_414A50`, puis appelle `sub_D8E5B0`. Son cleanup `sub_4095C0` appelle `sub_D8E7D0`, `sub_407170`, `sub_D8E790`.
- Correction vtable : `sub_43AD00` / `sub_43AD30` appartiennent à SurfaceSounds (`0x20B`, `off_FA1C70`), pas à VehicleSound. VehicleSound (`0x207`, `off_FA1C50`) utilise `sub_42E040` / `sub_42E0B0` pour ses relocations de payload aux offsets `+0x18/+0x20/+0x28/+0x30/+0x38/+0x60`.
- Les slots `+0x1C` des vtables GenesysObject, Model, Material et ConvexHull pointent vers des nullsubs. Ce fait ne démontre pas que ces familles n'ont pas d'autres traitements : les autres slots virtuels et dispatchers ne sont pas encore recensés.
- Le lookup spécial `type_id=0x20` est conservé : factory `sub_491DB0`, vtable `off_FA15F0`; son champ `+0x28` fournit `record+0x18`, transmis aux allocateurs. `sub_AD1AC0` arrondit les tailles selon cette valeur ; rôle d'alignement/granularité étayé, valeurs/contrat exacts à établir.

Ce résultat prouve le mapping type_id→descripteur/vtable pour les types de la table, mais pas la fermeture des imports, ni la suffisance de leurs payloads pour un package standalone. HI/LO restent deux graphes séparés.

### Prochain pas statique

Tracer les autres slots virtuels et les dispatchers des vtables concernées pour expliquer les traitements/fixups de Model, ConvexHull et VehicleSound, puis leurs contraintes d'imports/payloads. Pas d'instrumentation runtime tant que ce reverse statique est ouvert.


---

## Reverse statique — vtables complètes, relocations et dépendances HI/LO (29 décembre 2026)

### Convention et provenance des classes

Chaque vtable ci-dessous fait 8 slots (0x20 octets). Les blocs successifs dans .rdata sont des vtables indépendantes de classes indépendantes, et non des sous-vtables d'une même instance. En particulier, SurfaceSounds (0x20B, off_FA1C70) est distinct de VehicleSound (0x207, off_FA1C50).

### Inventaire complet des slots

| BNDL type_id | Classe PC | Vtable | +00 | +04 | +08 | +0C | +10 | +14 | +18 | +1C |
|---:|---|---|---|---|---|---|---|---|---|---|
| 0x051 | Model | off_FA18F0 | sub_9E85F0 | sub_9E85A0 | sub_9E3C10 | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x303 | ConvexHull | off_FA1D90 | sub_42FA70 (null) | sub_42B560 (null) | sub_42B540 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_42B550 (null) | sub_ACF480 (noop) |
| 0x207 | VehicleSound | off_FA1C50 | sub_42E040 | sub_42E0B0 | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x080 | Ginsu | off_FA1790 | sub_AB06C0 (null) | sub_AB06B0 (null) | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x081 | Wave | off_FA17B0 | sub_AB2180 | sub_AB2140 | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x082 | WaveContainerTable | off_FA17F0 | sub_AB2040 | sub_AB2070 | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x084 | WaveDictionary | off_FA1810 | sub_AB20C0 | sub_AB2100 | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x085 | MicroMonoStream | off_FA17D0 | sub_AADBE0 (null) | sub_AADBD0 (null) | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |
| 0x086 | Reverb | off_FA1830 | sub_AB2180 | sub_AB2140 | sub_ACF420 (true) | sub_AD1650 | sub_ACF410 (noop) | sub_ACF440 (true) | sub_ACF430 (noop) | sub_ACF480 (noop) |

Factories and registry labels in sub_486D00:
- Ginsu 0x080: sub_492360 → sub_AADAE0 → off_FA1790. The PC factory label is precisely "Ginsu"; do not assume "GinsuEngineSound" is the registered string.
- Wave 0x081: sub_4923D0 → sub_AADC00 → off_FA17B0.
- WaveContainerTable 0x082: sub_4924B0 → sub_AADB70 → off_FA17F0.
- WaveDictionary 0x084: sub_492520 → sub_AADBB0 → off_FA1810.
- MicroMonoStream 0x085: sub_492440 → sub_AADBC0 → off_FA17D0.
- Reverb 0x086: sub_492590 → sub_AADBF0 → off_FA1830.

Adjacent but separate families: SurfaceSounds 0x20B (off_FA1C70), ReverbRoadData 0x20C (off_FA1C90), ZoneAmbienceList 0x219 (off_FA1CB0). The functions sub_43AD00 / sub_43AD30 belong to SurfaceSounds, not VehicleSound.

### Type-specific payload relocation / validation

- **Model 0x051:** sub_9E85F0 adds relocation base to nonzero DWORD pointer fields payload+0x00, +0x04, +0x08, +0x10. When +0x10 is nonzero it also calls sub_A61010 on the nested structure. The nested structure uses count bytes +0x01 and +0x02; its pointer fields are +0x04/+0x08/+0x0C and +0x10/+0x14/+0x18/+0x1C. For each count, sub_A61010 relocates the pointers and every nonzero DWORD entry in the corresponding arrays. Inverse sub_9E85A0 calls sub_A61090 then subtracts base from the same fields. sub_9E3C10 validates a float list (count at payload+0x18, pointer at +0x08) by enforcing nondecreasing adjacent values; it scans a second pointer list (count +0x14, base pointer +0x00) and may set bit 0 of payload byte +0x15 based on a flag in the referenced objects. If payload+0x10 is nonzero, it calls sub_A61140, which interns strings from the two nested pointer arrays into global string tables and stores indices in associated byte arrays. Exact semantic names for these fields/lists remain unknown.
- **ConvexHull 0x303:** slots +0x00/+0x04 are nullsubs, +0x08 returns true. No type-specific pointer fixup was found in the class's active slots. In the GT-R v3 graphs all five ConvexHull resources have import_count=0.
- **VehicleSound 0x207:** sub_42E040 adds the supplied base to nonzero DWORD pointer fields at payload offsets +0x18, +0x20, +0x28, +0x30, +0x38 and +0x60. Inverse sub_42E0B0 subtracts the same base at exactly those offsets.
- **Ginsu 0x080:** slots +0x00/+0x04 are nullsubs; no payload-pointer relocation in these methods.
- **Wave 0x081:** sub_AB2180 / sub_AB2140 add/subtract the relocation base from nonzero DWORD fields payload+0x00, +0x04, +0x08, +0x0C.
- **WaveContainerTable 0x082:** sub_AB2040 / sub_AB2070 add/subtract base from the nonzero DWORD fields payload+0x08 and +0x10.
- **WaveDictionary 0x084:** sub_AB20C0 / sub_AB2100 add/subtract base at payload+0x08 and +0x0C. The add-side routine also constructs a MicroMonoStream descriptor (type 0x085) via sub_ACFF30; preserve this side effect in future analysis.
- **MicroMonoStream 0x085:** its first two slots are nullsubs.
- **Reverb 0x086:** uses the Wave-style pair sub_AB2180 / sub_AB2140, relocating payload+0x00/+0x04/+0x08/+0x0C.
- **SurfaceSounds 0x20B:** sub_43AD00 / sub_43AD30 add/subtract base at payload+0x08 and +0x20, conditionally +0x28, and +0x30. These methods are not in VehicleSound's vtable.

### Dispatcher proof versus remaining unknowns

- **Cleanup slot +0x18:** sub_AD2710 calls handler->vtable[6] with record+0x28; sub_AD0E50 does the same while purging records marked status 2. This is the proven BND2 record cleanup path.
- **Callback slot +0x1C:** sub_ACFE80 calls handler->vtable[7] only when handler+0x24 == 1, i.e. BNDL Texture type_id 0x001. It is not a universal callback dispatcher for Model/ConvexHull/VehicleSound/audio.
- **Slot +0x0C:** all descriptors examined point to sub_AD1650. It builds a zeroed 4-DWORD delta vector, sets exactly one component to *(a3+4*i)-*(a2+4*i), and calls the handler's slot +0x00. The upstream BND2 dispatcher that invokes this slot is not yet identified. Do not confuse it with sub_F18AF1, which calls slot +0x0C of unrelated generic/iostream classes and has no demonstrated BNDL connection.
- **Slots +0x00/+0x04/+0x08:** per-type implementations and relocation/validation semantics above are identified, but the upstream dispatcher in the BND2 resource lifecycle has not yet been tied to a specific callsite. sub_AD2AC0's generic import fixups via raw_offset are a separate operation.
- Common slots +0x10/+0x14 are respectively no-op (sub_ACF410) and true-return (sub_ACF440), not demonstrated payload relocations.

### GT-R Egoist 435169 ResourceGraph v3 — HI and LO remain separate

Read-only artifact from workflow 52309829600, artifact ID 18057165001:
- JSON SHA-256: 357525fad1784b4687cb670b54001da0bd88bbdcaade07e929b2b9b6ff74ad8f.
- ZIP SHA-256: 6f2fc5ac2b797fc7df0a5fd203dffadd7a88104c56adc64dc6cf9ef942be9b9b.

Observed dependencies:
- **Model:** eight nodes per variant, all stream 0. HI Model nodes have 19 imports to Renderable resources, all target stream 0; offsets +0x38/+0x3C for all eight and +0x40 on three. LO has 34 Model→Renderable imports, targets all stream0, source offsets vary +0x30…+0x4C. Renderable nodes (19 HI / 26 LO) import Material (61 HI / 80 LO), all stream0. The 26 Material nodes per variant each import 32 Texture and 93 SamplerState resources, all stream0. 87 Material imports per variant remain unresolved within the supplied HI/LO pair.
- **ConvexHull:** five shared HI/LO ResourceIDs, all stream3, sizes 1392, 1392, 1136, 912, 2464 bytes, import_count=0. IDs: 0x010000000006A3E6, 0x010000000006A3E7, 0x010000000006A3E8, 0x010000000006A3E9, 0x01000000001C4D60. RaceCarPhysicalDefinition 0x010000020006A3E1 (stream3) references them with imports at offsets 0x540, 0x5A0, 0x600, 0x660, 0x6C0. Supra 122682 global incoming-import scan classified all five as source-pair-imports-only in the scanned root; this does not prove no runtime or non-BNDL external references.
- **Audio :** aucun nœud BNDL `VehicleSound/Ginsu/Wave/WaveContainerTable` n'appartient au sous-graphe ResourceGraph v3 HI/LO fourni ; cela ne signifie pas que les assets audio n'existent pas dans les bundles séparés. Le champ Genesys `Vehicle_Sound` (`ResourceID 0x010000000006A40C`, stream3) a `+0x10=0x226BE`, qui est maintenant relié à `0x01000000000226BE`, type `GenesysObject 0x015`, stream0 dans `SOUND/METALCAR.BNDL`. Son tableau `+0x20` contient les trois IDs `0x01000000001D1C65/67/68`, BNDL type `Wave 0x081`, stream1 HI. Indépendamment, les clés runtime Queue2 du GT-R `0x642D499F/0xC5F44DA8` sont reliées à deux roots `VehicleSound 0x207` et à leurs imports `GenesysObject/Wave` (section 12). Le champ `+0x14=0x6A40C` correspond au low32 du ResourceID du GenesysObject propriétaire ; `+0x18=0x22FFC` reste non classé.
- The 235 imports unresolved in each supplied variant comprise 72 owned by VehicleGraphicsSpec type0x106, 76 by GenesysObject type0x015 and 87 by Material type0x002. “Unresolved in this pair” does not mean absent from the game. A complete installed-game BNDL catalog scan is required before classifying them as game_shared or package_owned.
- The Supra 122682 incoming-import report scanned 2,067 BNDLs, with 3,853 filtered import edges and zero scan errors. Its external-reference set has one EngineSound schema label, but that report does not associate it to GT-R GCIDs 140990/143356 or to the BNDL handler types 0x080/0x207. Do not infer this crosswalk.

### Donorless autonomy consequence and next unique static blocker

The local GT-R Model→Renderable→Material→Texture/SamplerState subgraph and the ConvexHull leaf payloads have structural/stream evidence, but the package cannot be certified fully autonomous while 87 Material imports per variant and the other 148 pair-local unresolved imports per variant lack ownership classification. HI and LO graphs must remain distinct.

The runtime-to-BNDL audio crosswalk is now established for GT-R 435169: Queue2 CRC keys resolve to `VehicleSound 0x207` roots with `GenesysObject 0x015` and `Wave 0x081` imports; no `Ginsu 0x080` import appears in those two roots. The separate Genesys scalar `Vehicle_Sound+0x10=0x226BE` maps to `SOUND/METALCAR.BNDL`; `+0x18=0x22FFC` remains opaque. The duplicate vanilla/ADDON root ResourceIDs make the exact manager-wide winning context unresolved. The sole remaining GT-R graph ownership blocker is the exact global catalogue scan of the 94 unresolved target ResourceIDs. No hooks, runtime changes or in-game tests while that scan is pending.

---

## Mise à jour 2026-12-29 — Vehicle_Sound et lookup audio runtime

Le verrou audio est partiellement fermé par la combinaison des rapports cross-BNDL et de l'IDB PC :

- `Vehicle_Sound+0x10 = 0x226BE` correspond au champ scalaire Genesys `0x771E695D` ; l'index global le résout de façon unique vers un ResourceID type `0x15` dans `SOUND/METALCAR.BNDL`.
- `sub_5776A6` (`0x005776A6`) et `sub_6077C0` (`0x006077C0`) utilisent tous deux la clé `0x226BE` via `sub_ADCDA0` avec `Sound/MetalCar.bndl`. Ils établissent le lien runtime entre ce scalaire et le bundle MetalCar.
- Le tableau `Vehicle_Sound` `0x5B91DF69` à `+0x20` (count `+0x24`) contient les trois IDs GT-R `0x1D1C65/67/68`, chacun résolu en ResourceID `0x01000000001D1C65/67/68`, BNDL type `0x81 Wave`, stream 1 HI.
- L'archive décompilée contient aussi des ressources `VehicleSound` BNDL type `0x207` (deux ResourceIDs HI connus) avec leurs propres imports Wave/GenesysObject. Le tableau UniqueId Genesys et ces imports BND2 sont deux niveaux distincts.
- `sub_6077C0` génère les noms `%d_COMPETITORSOUND` à partir de TrafficData et les hash avec `sub_ACEEA0`. C'est le chemin competitor-sound TrafficData ; son équivalence avec les clés synthétiques ADDON NFS13Fix reste à prouver.
- `Vehicle_Sound+0x14=0x6A40C` correspond au low32 du ResourceID propriétaire `0x010000000006A40C`. `+0x18=0x22FFC` reste non classé.

Le scan global cross-BNDL antérieur résout les valeurs imbriquées et les imports type `0x207`, mais il ne filtre pas les 235 ResourceIDs pair-local non résolus du ResourceGraph v3 GT-R. Il faut exécuter le scanner `--resource-graph-report` contre le root BNDL complet comme documenté dans `GTR_435169_RESOURCE_GRAPH_V3_2026-12-28.md` ; aucun rapport GTR global n'est actuellement disponible. Les 235 imports restent donc non classés, pas « manquants ».

Statut : preuve statique et documentation seulement. Aucun changement de code runtime, hook, build ou test en jeu.

---

## IDA Chameleon : noms de symboles normalisés (29 décembre 2026)

L'IDB actif `NFS13_dump.exe.i64` utilise désormais les noms documentés dans le registre central [IDA symbol rename register](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/IDA_SYMBOL_RENAME_REGISTER_2026-12-29.md). Les alias principaux de cet inventaire sont :

- `sub_AD0FD0` à `0x00AD0FD0` → `BNDL_ResolveResourceID_Thunk_AD0FD0` (thunk, cible externe ; voir la note du registre).
- `sub_AD2AC0` à `0x00AD2AC0` → `BNDL_MaterializeChildImports_AD2AC0`.
- `sub_AD11D0` à `0x00AD11D0` → `BNDL_BuildTypeHandlerRegistry_AD11D0`; `sub_ACFDE0` à `0x00ACFDE0` → `BNDL_FindTypeHandlerByID_ACFDE0`.
- `sub_AD27F0` à `0x00AD27F0` → `BNDL_ConstructResourceRecord_AD27F0`; `sub_ADEB10` à `0x00ADEB10` → `BNDL_ParseBundleResourceTable_ADEB10`.
- `sub_AD1AC0` à `0x00AD1AC0` → `BNDL_AllocateAlignedChunk_AD1AC0`; `sub_AD2650` à `0x00AD2650` → `BNDL_AllocateRecordChunks_AD2650`.
- `off_FA18F0` à `0x00FA18F0` → `Handler_Model_vtbl_FA18F0`; `off_FA1D90` à `0x00FA1D90` → `Handler_ConvexHull_vtbl_FA1D90`; `off_FA1C50` à `0x00FA1C50` → `Handler_VehicleSound_vtbl_FA1C50`.

Le registre donne les 153 mappings (125 fonctions + 28 données/vtables), l'ancien nom IDB, l'adresse exacte et les références statiques. Les routines Model/VehicleSound/Wave/WaveContainerTable/SurfaceSounds qui n'ont pas de frontière fonction dans l'IDB restent annotées mais non renommées.

---

## 12. Queue2 audio resource identity and VehicleSound package dependency (29 December 2026)

Pour GT-R 435169, les clés CRC générées par `VehicleSoundKey` / `CompetitorSoundKey` sont respectivement `0x642D499F` et `0xC5F44DA8`. Elles correspondent aux ResourceID BND2 complets `0x00000000642D499F` et `0x00000000C5F44DA8`, BNDL `type_id=0x207 VehicleSound`. Ces records existent dans `VEHICLES/VEH_435169_HI.BNDL` (et pour competitor sound LO aussi), et leurs copies existent dans les BNDL HI/LO du package `ADDON_Skyline_V38_2000000100`.

Le record `0x642D499F` importe 5 `GenesysObject` (`0x15`) et 3 `Wave` (`0x81`), notamment les Waves `0x01000000001D1C65/67/68` qui correspondent au tableau Genesys `Vehicle_Sound`. Le record `0xC5F44DA8` importe 3 `GenesysObject` (`0x15`). Aucun `Ginsu` (`0x80`) observé pour ces deux roots GT-R.

Le hook Queue2 tente d'abord le key CRC du VehicleId ADDON avec `resourceType=0` (ResourceID high32) puis, si l'entrée n'existe pas, retrouve la définition ADDON par exact CRC et recommence avec le key calculé à partir du donneur. Les clés propres à `2000000100` (`0x5E16FEAF`, `0xFB107959`) sont différentes ; elles n'ont pas de record type `0x207` dans le catalogue précédent. Le package d'exemple conserve donc des racines `VehicleSound` dérivées du donneur et utilise le fallback.

Les deux clés CRC ne désignent pas le scalar `Vehicle_Sound+0x10=0x226BE`, qui est séparément un ResourceID type `0x15` dans `SOUND/METALCAR.BNDL` et consommé par l'initialisation audio MetalCar/TrafficData. Voir `CROSS_BNDL_REFERENCE_ANALYSIS_2026-12-28.md` §13.

Le full ResourceID `0x642D499F` et `0xC5F44DA8` est dupliqué dans le bundle vanilla donneur et dans le package ADDON. Le resolver manager-wide ne porte pas de contrainte de bundle parent ; le contexte/copie effectivement choisi n'est pas prouvé par les seules tables statiques. Ceci demeure un point d'attention majeur pour un contrat package-owned/donorless.
---

## 2026-12-30 — Consolidated current status

- The BNDL type registry is no longer an open reverse blocker. `0x00F90D60` is the unrelated UTF-16 string `spike strip deploy`; the actual dynamic descriptor map is built at `manager+0x27D00` by `BNDL_BuildTypeHandlerRegistry_AD11D0` and queried by `BNDL_FindTypeHandlerByID_ACFDE0`.
- The exact Queue2 consumer is `HookedVehicleResourceQueue2KeyLookup`. It tries the ADDON CRC key with high32=0 first and returns on success; after a miss it can repeat the suffix-derived key against the donor ID. For GT-R 435169, both CRC keys equal the low32 of the full ResourceIDs in BNDL type `0x207 VehicleSound`. The audio type registry label for `0x080` is `Ginsu`, not `GinsuEngineSound`.
- For these GT-R roots, `0x642D499F` has five GenesysObject `0x015` and three Wave `0x081` imports; `0xC5F44DA8` has three GenesysObject imports. No Ginsu import is present. `Vehicle_Sound+0x10=0x226BE` is a separate `0x015` resource in `SOUND/METALCAR.BNDL`; the Wave table at `+0x20` supplies the three Wave IDs. `+0x18=0x22FFC` remains unknown. TrafficData `%d_COMPETITORSOUND` is a distinct native path; do not assume its external name hash is equivalent to the NFS13Fix helper without separate proof.
- Duplicate roots exist in donor vanilla and ADDON contexts, and their manager-wide precedence is not statically settled. This does not invalidate the CRC→ResourceID→BNDL type crosswalk for the GT-R sample.
- The GT-R graph's 235 unresolved references per HI/LO variant correspond to 94 distinct exact ResourceIDs, with owner-reference counts 72 VehicleGraphicsSpec `0x106`, 76 GenesysObject `0x015`, and 87 Material `0x002`. The fixed filter reads exact `unresolved_imports` targets and direct ResourceTable matches. The source-pair classifier now uses the scanner's complete `discovered_bundle_paths` inventory and rejects duplicate basenames; CI run `52687007606` passed 139 tests. The complete installed-game BNDL scan is still not executed, so all 94 ownership labels remain unassigned.
- These counts and relationships are GT-R-specific evidence. They are not a universal dependency schema for other vehicles. Manifest v2 remains gated on the actual global scan and duplicate/ownership review. No runtime change, diagnostic hook, build or game test was performed.


## 2026-12-30 — Correctif de continuité : ResourceGraph v3 récupéré, 94 IDs exacts publiés

L'artefact du graphe v3 n'était **pas expiré** : workflow run 52445456471, artifact 18112023989, téléchargeable jusqu'au 28 janvier 2027. JSON source SHA-256 357525fad1784b4687cb670b54001da0bd88bbdcaade07e929b2b9b6ff74ad8f.

Les 235 références unresolved_imports de chaque variante HI/LO correspondent au même ensemble de 94 ResourceID complets. Les comptes d'importeurs par variante restent VehicleGraphicsSpec 0x106:72, GenesysObject 0x015:76, Material 0x002:87. Nombre de cibles distinctes regroupées par le type BNDL de leur importeur dans ce graphe : 8 / 38 / 48, respectivement. **Il s'agit des types des importeurs, pas des types des ressources cibles.** High32 des cibles : 75 × 0x01000000, 19 × 0x01000053 ; cela ne constitue pas un classement d'ownership.

L'inventaire exact est publié dans dumps-and-other-files :
- GTR_435169_UNRESOLVED_IMPORT_TARGETS_2026-12-30.md, blob 9ce8ccc2b0beedbb7c88fec3db71030355b722f4.
- gtr-435169-unresolved-import-target-seed-v1.json, blob d6cf3fab82c6dfd39824285044acd8fff3486b43.

Le catalogue existant vehicle-import-reference-catalog-v1.json (2067 BNDL, 373882 ResourceTable rows, 2237 filtered edges, zero errors) ne filtre que 226 low32 UniqueId et les sources type 0x207. Le recontrôle trouve 0/94 dans les arêtes/correspondances filtrées. Le catalogue ne stocke pas toutes les lignes ResourceTable ; ce 0/94 signifie donc manque de couverture du rapport filtré, **pas** que les IDs sont absents du jeu.

Le root complet D:\EA\Need for Speed(TM) Most Wanted n'est pas monté ici : aucun scan ResourceTable exact 94/94 n'a été exécuté, aucun ID n'est classé game_shared/package_owned/missing. Il faut exécuter le scanner corrigé --resource-graph-report puis le classificateur sur le root complet, vérifier zéro erreur, 94/94 exacts et examiner tous les doublons. Une ressource présente uniquement dans le BNDL d'un autre véhicule ne devient pas automatiquement game_shared. Manifest v2 reste bloqué. Ces résultats et comptes sont GT-R-spécifiques ; ne pas en faire une règle universelle.

Aucun hook, changement runtime, build ni test en jeu n'a été exécuté.


## 2026-12-30 — Partial exact ResourceTable presence in archived packages

A read-only BND2 ResourceTable scan was performed on the archived Skyline 2027 HI/LO pair and the ADDON_TEST_2000000001 HI/LO pair. The two Skyline bundle copies each contain the same 25/94 exact unresolved target IDs, all type_id 0x001 Texture, stream 0. In the GT-R ResourceGraph these 25 targets are referenced only by Material owners (type_id 0x002), with 57 references in each HI/LO variant. The test Addon pair contains 0/94 exact target IDs; the 2000000002 bundle blobs are byte-identical to the 2000000001 pair.

Full evidence:
- GTR_435169_ARCHIVED_MOD_BNDL_TARGET_PRESENCE_2026-12-30.md, blob 7e68853970e8cc41b74f6697c0203f9bc8bd8baa.
- gtr-435169-archived-mod-bndl-target-presence-v1.json, blob a7907077023a507c5a5d464ca55d7c2e6c373c46.

This establishes presence in those archived package copies only. It does not prove package-exclusive ownership or absence/presence in the base game. No ownership label is assigned. The Skyline paths share basenames with GTR_EGOIST; the current classifier refuses ambiguous basename matching and requires exact HI/LO paths from `discovered_bundle_paths`. Use the real installed game root and its mod layout for ownership classification.

The full installed-game ResourceTable scan of all bundles remains the blocker. No hooks/runtime changes/builds/game tests.


## Mise à jour consolidée — 30 décembre 2026 : scan archive BNDL v2

Le contrôle des BNDL archivés a été étendu de quatre fichiers à tous les chemins BNDL du dépôt : **36 chemins, 32 contenus binaires uniques, 2 927 entrées ResourceTable uniques, zéro erreur de lecture/parse**.

- Les 28 BNDL UI/LANGUAGE (un ResourceTable record chacun) : 0/94 cible.
- Les BNDL véhicule ADDON_TEST_2000000001 HI/LO et les aliases byte-identical ADDON_TEST_2000000002 + GTR_EGOIST HI/LO : 0/94.
- Les deux BNDL Skyline 2027 HI/LO : mêmes 25/94 ResourceID exacts présents, tous Texture type 0x001, stream 0. Dans le ResourceGraph GT-R, ces 25 targets sont référencées par Material type 0x002, totalisant 57 références importeur dans chaque variante.
- Les 69 autres targets n'apparaissent dans aucun des 32 contenus BNDL archivés du dépôt. Cela signifie uniquement qu'ils ne sont pas dans cet échantillon d'archives ; ce n'est pas une absence du jeu.
- Rapport détaillé : GTR_435169_ARCHIVED_MOD_BNDL_TARGET_PRESENCE_2026-12-30.md, blob 7e68853970e8cc41b74f6697c0203f9bc8bd8baa. JSON complet v2 : gtr-435169-archive-bndl-resource-table-scan-v2.json, blob a7907077023a507c5a5d464ca55d7c2e6c373c46. L'ancien JSON partiel v1 est conservé avec ses file_bytes corrigés, blob daa8e9848cc1e4b0f6f48f320ccd31cb34cb95f6.
- Les basenames Skyline VEH_435169_HI/LO.BNDL correspondent à ceux de la paire source GTR_EGOIST mais les fichiers archivés se trouvent sous Nissan Skyline 2027/Vehicle files, hors mods. Le classificateur détecte mods avant basename source : ne jamais lui donner le dépôt d'archives comme root, sinon risque de faux source_pair. Le vrai root d'installation avec ses chemins mods/<Nom> reste obligatoire.

Ce scan archive-only n'attribue aucune classe game_shared/package_owned/missing et ne remplace pas le scan du root installé. Aucun hook, build ni test en jeu.


## Mise à jour de continuité — 30 décembre 2026 : payloads réels VehicleColourPalette / VehiclePaint

Un second artifact du workflow ResourceGraph v3 a été téléchargé et contrôlé : gtr-435169-palette-payloads, ID 18112474766, run 52445456471, expiration 28 janvier 2027. ZIP SHA-256 67de10e49f7951572c3ea3a6009d78fa7e0edfec39075c0850baf2837d067fbf ; manifest JSON SHA-256 afe688721bad229933c0108b91f82c3d451a79f9a8194ce356ed4a1c13bd0024.

Le manifest décrit 11 ressources en HI et 11 en LO, toutes stream 3 : trois GenesysType (VehicleColourPalette 0x2AA0, VehicleComponent 0x2AA1, VehiclePaint 0x2AA7) et huit GenesysObject. Chaque variante contient 85 références d'import vers 30 ResourceID distincts. Les 11 chunk0 extraits sont identiques octet pour octet entre HI et LO.

Chaîne d'import observée : le GenesysObject 0x010000000006A3E1 (type 0x015) importe le Palette 0x010000000006A408 au handle +0x1C ; le Palette importe le schéma 0x2AA0 et six VehiclePaint : 0x0100000000124627, 0x0100000000124660, 0x010000000012465F, 0x0100000000163210, 0x010000000012462A et 0x0100000000124661. ResourceGraph v3 associe 0x6A3E1 au schema resource 0x2AA1 / Genesys.Gen.VehicleComponent et confirme les arêtes entrantes Palette→Paint.

Le Palette réel 0x010000000006A408 : type BNDL 0x015, stream 3, chunk0 0xC0, import_offset 0x50, import_count 7. GameChangerID +0x0C = 0x0006A408 dans cet échantillon ; primary array +0x10=0x1C ; secondary ColourGroup array +0x14=0x4C ; count groups +0x18=0 ; count primary paints +0x19=6. Les six handle slots sont +0x1C à +0x44 par pas de 8 octets ; les raw_offset d'import sont 0x8000001C, 0x80000024, 0x8000002C, 0x80000034, 0x8000003C et 0x80000044. Le premier import est le schéma Palette à raw_offset 0x80000000.

Pour le cas sans ColourGroup, l'échantillon N=6 et le layout minimal N=1 de la spec concordent avec import_offset=align16(0x20+8*N), import_count=1+N et chunk0_size=import_offset+16*(1+N). C'est une règle dérivée à tester, pas encore une validation du writer. Les ColourGroup non vides restent hors contrat v1.

Le descripteur VehicleComponent 0x2AA1 a 33 champs / taille 0x98 ; les champs de tableau +0x7C, +0x80 et +0x84 portent respectivement count_pointer 0x270, 0x388 et 0x28C. Le dernier est de type ResourceID 0x0100000000060DF2, élément 0x14. Garder les autres champs comme types/hashes bruts tant qu'ils ne sont pas décodés.

Réserve : le DWORD d'en-tête +0x08 de l'objet 0x6A3E1 vaut 0xBEBA99CB, tandis que le DWORD +0x08 du descripteur 0x2AA1 vaut 0xD7249543. Le graph associe pourtant l'instance par le slot d'import explicite vers ResourceID 0x2AA1. Ne pas traiter +0x08 comme une clé de schéma universelle ; le conserver comme champ opaque jusqu'à résolution.

Cross-check des 94 unresolved : zéro correspondance full ResourceID et zéro collision low32 entre l'ensemble source/import de cette branche Palette/Paint et les 94 targets. C'est uniquement une non-intersection de cet échantillon ; aucune classe game_shared/package_owned/missing n'est attribuée.

Rapport détaillé : GTR_435169_PALETTE_PAYLOAD_CROSSWALK_2026-12-30.md, blob 7ab4bf265c6ced740571311d8b2dbbe0e70c0666. Spec constructeur actualisée : NFS13-addon-maker/research/VEHICLE_PAINT_CONSTRUCTOR_SPEC.md, blob 9d907370ff7d4ad5b9d3deadeed71ef14053deac.

Aucun BNDL source modifié, aucun writer implémenté, aucun hook, build ni test en jeu.


## Correction de continuité — 30 décembre 2026 : source-pair path guard validé en CI

L'inspecteur BNDL exporte maintenant `discovered_bundle_paths`, la liste complète des chemins relatifs BNDL découverts sous le root, y compris les bundles sans arêtes d'import. Le classificateur exige cette liste complète, vérifie son compte contre `bundle_files_found`, et la normalise sans doublons de casse.

- En mode exact, les deux `--source-bundle-path` HI/LO doivent exister dans cet inventaire; le résultat note `source_pair_match_mode=exact_relative_paths`.
- En mode legacy basename (ou défaut `VEH_<source_id>_HI/LO.BNDL`), chaque nom doit correspondre à exactement un chemin de tout le scan. Zéro ou plusieurs chemins provoquent un arrêt avec demande de `--source-bundle-path`; aucune copie homonyme n'est silencieusement marquée `source_pair`.
- Les BNDL situés sous un composant `mods` gardent leur catégorie `mods`, même s'ils portent un basename du donneur.

Pour le scan PC final, utiliser les deux chemins relatifs natifs réellement présents dans `discovered_bundle_paths`. Ne pas recopier le chemin de l'archive GitHub si le layout installé diffère. L'archive des mods reste un périmètre distinct du root jeu.

Code sur NFS13-addon-maker/main : scanner blob `104f03d2e59e367377c465dc6d2dcd8bb30e9620`, classificateur blob `d1b0447f754a39d5f6a0272cf43be0c833abc153`, tests scanner blob `a05bdf9999f8dd1850fa089878d0e8ca36615dab`, tests classificateur blob `ce3693da0cbf19a937d755105bc25074b9595a93`. CI run `52687007606`, commit `c8d387b1864253c3078942f9868bd6c591d83843` : compileall et **139 tests réussis**.

Le garde-fou supprime l'ambiguïté de basename, mais ne résout pas l'ownership globale : le scan de toutes les ResourceTables du vrai root PC reste nécessaire. Aucun BNDL source modifié, aucun hook, build ni test en jeu.
