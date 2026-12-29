# Donorless dependency inventory — MW2012 PC

**Date:** 2026-12-29  
**Branch:** `main`  
**Scope:** current NFS13Fix Plus runtime source, NFS13 Addon Maker production retargeter, and the archived GT-R 435169 HI/LO BNDL graph.  
**Method:** source review and static disassembly of the existing PC runtime dump. No diagnostic hooks/builds, runtime experiments or in-game tests were added or run for this report.

## 1. Executive conclusion

The ADDON runtime is still donor-backed. The dependency is not a single field that can be removed from JSON: it spans native catalogue construction, metadata, full-ResourceID lookup retries, CarSwap candidate paint selection, and package graph retargeting/ownership.

The **next blocking subsystem** is the generic resource resolver. The native resource manager keys records by the full 64-bit ResourceID split into low/high DWORDs. The current C++ hook typedef names the high DWORD `resourceType`, but this is ResourceID.high32, not BNDL `type_id`. The BNDL `type_id` is copied into resource-record `+0x3C`; `import_offset` is copied into `+0x38`; stream is the separate BNDL row byte `+0x43`. The remaining contract is the semantic mapping behind the descriptor key/value table, stream-context ownership, parent/child request context across async work, and HI/LO selection.

The static reverse has started at:
- `sub_ADB7A0` — Queue2 worker consumer;
- `sub_AD0FD0` / `sub_AD0F60` — full ResourceID low/high lookup;
- `sub_AD4810` — key-pair table lookup;
- `sub_AD27F0` — 72-byte record insertion;
- `sub_AD29C0` — resource-record resolution;
- `sub_ACFDE0` — descriptor key/value table lookup;
- `sub_ADEB10` — bundle parsing.

The full-ResourceID-pair-to-record mechanics, BNDL import_offset/type_id retention and stream-to-context selection are now partly established. The exact context-local descriptor mapping, HI/LO association and nested async package ownership remain unresolved. Do not change runtime routing until that crosswalk is proved.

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
| Audio key helpers | `VehicleSoundKey(id)` and `CompetitorSoundKey(id)` hash `<id>_vehiclesound` / `<id>_competitorsound`; fallback applies the same functions to donor ID (approx. lines 270–310 and 10565–10590). | Functional donor-derived audio identities. | Package-owned sound entries and an explicit native-key→BNDL mapping. These CRC keys are not full ResourceIDs. |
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
- Still inherited unless replaced by an explicit stat mask: category/unknown area `+0x18), opaque `+0x1C..+0x37), adjacent field `+0x3C`, eligibility/flags `+0x64), and `+0x6E`. Omitted optional stat fields are inherited too.
- ManufacturerList record size: `0x14`. Fields `+0x00) and `+0x04) are interpreted as ManufacturerId and name StringId; `+0x08) is donor-derived region; `+0x0C/+0x10) are currently zero but not semantically decoded.

Do not zero-initialize the row or use one native row as a universal template.

## 4. Donorless status by requested vehicle subsystem

This table distinguishes **explicit donor aliases in NFS13Fix code** from **mandatory BNDL ownership that has not yet been resolved end-to-end**.

| Subsystem | BNDL evidence in GT-R 435169 | Explicit runtime donor alias currently found | Remaining static work |
|---|---|---|---|
| Catalogue / HSM | VehicleList/ManufacturerList roots and 160-byte HSM CarSwap rows. | Yes: full VehicleList row clone, manufacturer region, donor HSM paint-selection key; property metadata forwarding. | Complete VehicleList row semantics and property indices; package-owned manufacturer metadata and CarSwap key. |
| Engine audio / competitor audio | Genesys `Vehicle_Sound` object; type registry labels `VehicleSound` 0x207, `GinsuEngineSound` 0x80, `Wave` 0x81, `WaveContainerTable` 0x82. | Yes: Queue2 sound-key fallback recalculates both audio keys from donor ID. | Producer/caller paths, ResourceID.low/high pair, BNDL type_id, record/descriptor mapping, wave/container imports, shared-vs-owned classification. |
| Wheels / tyres / rims | `SuspensionWheel` ×4, `WheelDamage` ×4, `WheelSizes` ×2, two `WheelSuspensionConstraint`, two `WheelSuspensionSpringConstraint`, `TyreVfxBehaviour`; HandlingBehaviour contains Tyres. | No separate wheel-specific donor fallback name was found in the audited runtime source. Generic root/child Queue2 misses may still reach donor aliases. | Trace model/rim visual resources through GraphicsSpec/Model; distinguish tyre physics, wheel constraints, damage, VFX and rendered rim geometry. |
| Physics / handling | `RaceCarPhysicalDefinition` and `HandlingBehaviour`, whose object graph links aero, engine, braking, steering, suspension, tyres and related behaviours. | Yes at the root on miss via generic VehicleId→donor Queue2 fallback; Handling key identity still uses +23 heuristic. | Prove root and child key producers, actual object/array links and type/stream mapping across a second structurally different car. |
| Camera | `VehicleCameraContainer` and `CameraGameplayShakeEffect`. | No dedicated camera donor alias found in the current runtime source inventory. | Trace camera key producers, container dependencies, runtime resourceType and package ownership. |
| Collision | `RaceCarPhysicalDefinition` imports physical child data; graph includes ConvexHull type 0x303. | No explicit ConvexHull donor alias identified. Generic parent/child key resolution may still be donor-backed. | Resolve the physical import closure, ConvexHull ownership and HI/LO variants; map each child key to its typed BNDL target. |
| Model / materials / textures / LOD | HI/LO VehicleGraphicsSpec roots; graph type registry includes Model 0x051, Material 0x002, Texture 0x001, Renderable 0x005 and related rendering resources. | No separate per-LOD donor alias found. Generic root-key miss fallback and incomplete package graphs remain risks. | Follow GraphicsSpec through all models/LODs, material/texture/renderable/shader dependencies and identify shared game resources. |

The absence of a named wheel/camera/collision/LOD fallback in the current source is **not proof** those systems are donor-independent. Their BNDL dependencies and runtime key routes are not yet fully traced.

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

Initial disassembly facts:

**PC BND2 resource-table row (verified against Maker's `bndl.py`):** entry stride `0x48`; ResourceID QWORD at `+0x00`; `import_offset` DWORD at `+0x38); BNDL `type_id` DWORD at `+0x3C); `import_count` u16 at `+0x40); flags byte at `+0x42); stream byte at `+0x43`. The two ResourceID DWORDs are the Queue2 map key. The BNDL `type_id` is separate metadata.


| Function | IDA VA | PE RVA | Static finding |
|---|---:|---:|---|
| Queue2 consumer `sub_ADB7A0` | `0x00ADB7A0` | `0x006DB7A0` | Consumes the 64-bit ResourceID as two DWORDs and calls Queue2 lookup with the low/high pair. |
| Queue2 manager lookup `sub_AD0FD0` | `0x00AD0FD0` | `0x006D0FD0` | Resolves a full ResourceID pair, then iterates additional per-manager maps; on success validates index/active flags/refcount and returns a record from `self+0x140 + index*0x48`. |
| Primary map lookup `sub_AD0F60` | `0x00AD0F60` | `0x006D0F60` | Calls `sub_AD4810` against the primary ResourceID map at `self+0x198`. |
| ResourceID-pair table helper `sub_AD4810` | `0x00AD4810` | `0x006D4810` | Searches a table of ResourceID low/high DWORD pairs and returns a matched entry or null. |
| Record insertion `sub_AD27F0` | `0x00AD27F0` | `0x006D27F0` | Writes a 0x48-byte record. ResourceID low/high are at `+0x00/+0x04`; the parser-sourced BNDL `import_offset` and `type_id` are stored at record `+0x38/+0x3C`; the full ResourceID pair is inserted into the current context map. |
| Record resolver `sub_AD29C0` | `0x00AD29C0` | `0x006D29C0` | Resolves an import from its ResourceID low/high pair. It also consumes the BNDL import `raw_offset` at import entry `+0x08` and relocates the target chunk slot (8-byte handle when the top bit is set; 4-byte pointer branch otherwise). |
| Descriptor key/value lookup `sub_ACFDE0` | `0x00ACFDE0` | `0x006CFDE0` | Linear scan over a context-local array of 8-byte key/value entries: compares the requested DWORD against the first word and returns the associated second DWORD. Exact semantic name of this descriptor mapping remains open. |
| Bundle parser `sub_ADEB10` | `0x00ADEB10` | `0x006DEB10` | Walks 0x48-byte BNDL resource-table entries. Reads `stream` from entry `+0x43`; uses a stream-indexed context path when it differs from the active stream. Reads `import_offset` `+0x38`, `type_id` `+0x3C`, `import_count` `+0x40` and flags `+0x42` while building runtime records. |

**What this proves:** Queue2's native map operates on the full ResourceID split into low/high 32-bit halves and returns an internal 72-byte runtime record. The hook typedef's second parameter name `resourceType` is misleading: the pair represents ResourceID.low32/high32. BNDL `type_id` is separate metadata stored in record `+0x3C`, while BNDL `import_offset` is at record `+0x38`.

**What it does not prove:** the exact semantic name/value mapping of the context-local descriptor key/value table, how HI/LO selection is attached to stream contexts, how nested package ownership survives asynchronous child requests, or which unresolved graph imports are global/shared.

### 6.1 Current resource-context findings (2026-12-29)

- `sub_AD0FD0` first searches the manager's primary ResourceID-pair map at `manager+0x198`, then iterates attached bundle contexts. The context count is at `manager+0x16C`; context pointers are read from `manager+0x170 + index*4`. Each context has its own ResourceID map at `context+0x198` and 0x48-byte resource records at `context+0x140 + recordIndex*0x48`.
- `sub_ACFDD0` returns a context entry using a 32-bit index into a 0x210-byte-stride table.
- `sub_ADEB10` walks BNDL resource rows at a 0x48 stride. It reads row stream at `+0x43); when it differs from the current stream selection, it resolves the corresponding context via the stream-indexed context table before continuing resource registration.
- `sub_AD27F0` copies BNDL row `import_offset +0x38` and `type_id +0x3C` into the runtime record at the same offsets. Queue2's ResourceID map key remains only the full ResourceID low/high pair.
- `sub_AD29C0` consumes an import entry's ResourceID low/high pair and `raw_offset +0x08). The raw-offset top bit selects the 8-byte handle-slot relocation branch; the non-handle branch writes the ordinary resolved pointer form.
- `sub_ACFDE0` searches a context-local 8-byte key/value table (count at `+0x04`, array pointer at `+0x08)); it returns the second DWORD for a matching first-DWORD key. The native semantic names for this map's keys/values are not yet proven.
- The stream field and the HI/LO bundle variant remain separate. This pass establishes stream-to-context routing, but does not yet prove the exact outer selection rule that associates the contexts with HI versus LO or how package identity is retained across asynchronous nested requests.

### 6.1 Current resource-context findings (2026-12-29)

- BNDL resource-table row size is `0x48). Fields confirmed by the Maker reader `bndl.py`: ResourceID QWORD at `+0x00`, `import_offset` DWORD at `+0x38`, BNDL `type_id` DWORD at `+0x3C`, `import_count` u16 at `+0x40), flags byte at `+0x42), stream byte at `+0x43`.
- `sub_AD0FD0` first searches the primary ResourceID-pair map at `manager+0x198), then attached bundle contexts. Count is at `manager+0x16C); context pointers are at `manager+0x170 + index*4). Each context has a ResourceID map at `context+0x198) and 0x48-byte records at `context+0x140 + index*0x48`.
- `sub_ACFDD0` selects a context from a 0x210-byte-stride table using an index.
- `sub_ADEB10` walks 0x48-byte BNDL rows and reads stream from `row+0x43). If it differs from the active stream, it resolves a stream-indexed context via the table selected by `sub_ACFDD0`.
- `sub_AD27F0` copies BNDL `import_offset` and `type_id` (source row `+0x38/+0x3C`) into runtime record `+0x38/+0x3C`. The ResourceID map remains keyed only by low/high DWORDs.
- `sub_AD29C0` resolves imports from their ResourceID low/high DWORDs and consumes the import `raw_offset` at entry `+0x08). The raw-offset top bit selects an 8-byte handle relocation; the ordinary path writes a 4-byte resolved pointer form.
- `sub_ACFDE0` searches a context-local array of 8-byte key/value entries (count `+0x04), compares the query with the first DWORD, and returns the second DWORD. The semantic names of these keys/values are not yet established.
- The stream field and HI/LO variant are not interchangeable. This pass proves stream-to-context selection but does not yet prove the rule associating those contexts with HI versus LO or how an ADDON/package identity survives asynchronous child requests.

## 7. Priority and next static action

**Next blocker:** complete the runtime-key → record/descriptor → BNDL-resource crosswalk.

**One next action:** continue the static trace through `sub_ADEB10`/`sub_ACFDE0` to name the descriptor mapping and follow the `stream` byte into its 0x210-stride bundle context (`sub_ACFDD0`). Then trace the import `raw_offset` relocation and how a parent record selects the correct package/context for nested asynchronous requests. Do not change runtime routing or add hooks meanwhile.

Only after that crosswalk is proved should implementation begin for a package-owned Resource Catalog/Resolver and removal of donor retries. VehicleList row reconstruction and CarSwap's package-owned paint selection follow as separate required workstreams.

## 8. Historical assumptions explicitly superseded

- The HSM CarSwap candidate row `+0x70` is a VehiclePaint selection key validated against `VehiclePaint+0x74`; it is not a generic spawnParameter and not a 64-bit BNDL ResourceID.
- A VehicleList row has size `0x70) and ends at `+0x6F`; it has no VehicleList `+0x70) field.
- ResourceID (64-bit), GameChangerID/selection keys (32-bit), runtime Queue2 key/type and VehicleList/HSM offsets are separate domains.
- GT-R's +23/+4..+8 identity profile is not a universal contract.
