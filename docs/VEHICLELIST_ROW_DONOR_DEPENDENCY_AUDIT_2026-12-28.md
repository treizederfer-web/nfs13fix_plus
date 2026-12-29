# VehicleList / ManufacturerList donor-inheritance audit — MW2012 PC

**Date:** 2026-12-28 (consolidated with static corrections through 2026-12-29)  
**Scope:** NFS13Fix Plus current `main` runtime source, PC MW2012 VehicleList integration.  
**Status:** static source audit. This document maps fields that the patch writes/reads; it does not claim that every unknown field's native semantics are established.

> **Current-state guide:** read [START HERE — donorless](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/START_HERE_NFS13_DONORLESS.md) and [the donorless dependency inventory](DONORLESS_DEPENDENCY_INVENTORY_2026-12-29.md) first. Sections 1–6 below are the current VehicleList/ManufacturerList code audit. Sections 7–10.11 preserve chronological CarSwap investigation, including hypotheses later superseded. The current CarSwap/paint and native resource-manager corrections are in §§10.13–10.17. Do not copy older descriptions of HSM `+0x70` as a generic spawn parameter: it is the package's 32-bit VehiclePaint selection key (`VehiclePaint+0x74`) but the current runtime still sources it from the donor row. The Queue2 second DWORD is ResourceID.high32, not BNDL `type_id`.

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

## 5. Do not confuse VehicleList +0x70 with CarSwap HSM +0x70

The VehicleList row ends at +0x6F; it has no +0x70 field.

CarSwap HSM candidate rows are a separate 160-byte structure. In that structure:
- +0x64 is the candidate VehicleId.
- +0x70 is copied by sub_73B440 from its second input argument. The older source comments called that argument spawnParameter, but the newer native paint reverse demonstrates that this DWORD is a 32-bit VehiclePaint selection/livery key: it is compared against VehiclePaint+0x74 by sub_584EA0.
- The player entity's +0x164 stores that same kind of 32-bit livery selection key for the player's active vehicle; it is not automatically the correct key for a different ADDON's palette.

Keep this distinct from VehicleList metadata and from the full 64-bit BNDL ResourceID. The latest native validation/default logic is in section 10.14.

## 6. Required next reverse-engineering work

1. Recover the complete 0x70-byte VehicleList row construction/population path and identify the semantics of `+0x18`, `+0x1C..+0x37`, `+0x3C`, `+0x64` and `+0x6E`.
2. Trace the native registration/use of the `+0x64` eligibility flags and determine what an ADDON row needs to be selectable without borrowing flags.
3. Map every caller and property index passed to `sub_32D740`; replace donor forwarding with package-owned metadata or proven defaults.
4. Confirm the full five-DWORD ManufacturerList record layout and the meaning/default policy for `+0x0C` / `+0x10`; replace donor-derived `+0x08` region with package data.
5. The HSM +0x70 livery key's semantics are now established by section 10.14: it matches the VehiclePaint+0x74 selection field. The remaining work is to provide a package-owned VehiclePaint/VehicleColourPalette and wire its +0x74 value into the ADDON candidate instead of selecting a donor row.
6. Only after these fields have a complete package contract should the runtime stop copying the donor row.

**Safety rule:** no donorless VehicleList constructor should be committed by filling unknown bytes with zero, copying one universal native template, or assuming that optional stats omitted from JSON are harmless. Every field must be populated from package data or an evidenced native default.


## 7. CarSwap HSM +0x70 — passive capture reinterpreted as a per-paint livery key (updated 2026-12-29)

The 2026-12-28 passive runtime capture contains three native HSM rows for the same GT-R VehicleId 435169:

| HSM candidate index | VehicleId at +0x64 | DWORD at +0x70 |
|---:|---:|---:|
| 22 | 435169 | 0x00124627 |
| 54 | 435169 | 0x00124660 |
| 92 | 435169 | 0x0012465F |

These three DWORDs are not a single vehicle-wide constant. The 2026-12-29 static comparison resolves the ambiguity: each value matches a VehiclePaint+0x74 selection key in the extracted GT-R 435169 palette, and sub_584EA0 validates current livery values by comparing them against VehiclePaint+0x74 entries. The rows therefore represent distinct paint/livery selections associated with different native candidate entities/contexts; they are not arbitrary Jack Spot IDs.

The historical runtime log showed that AppendAddonCarSwapCandidate selected the first donor row matching donorVehicleId and copied its +0x70 value (0x00124627) into the synthetic ADDON row. That explains why the source was donor-catalogue dependent: it borrowed one of the donor's paint selection IDs. It does not show that this particular paint is a universal default.

Current source direction: use the ADDON package's own default VehiclePaint+0x74 selection key for HSM row+0x70. Do not use the player's entity+0x164 unless it is independently validated as a member of the ADDON's own palette; it ordinarily belongs to the player's active vehicle/component.

Earlier hypotheses in sections 7–9 that described +0x70 as a generic unresolved spawn/action context are superseded by section 10.14. The raw correlation between native entity+0x164 and candidate row+0x70 remains valid; its semantic meaning is now identified as a paint/livery selection key.

## 8. PC 1.5.0.0 native disassembly — the CarSwap livery-selection-key dataflow

**Binary evidence:** `MW2012-runtime-text_IDA_00401000_B80E81.bin`, SHA-256 `7736093c9cbc517139f78deef4edb35a08dbc9b408f1a7a6c4e33ac161ffdde4`. Addresses below are preferred VAs from the PC retail 1.5.0.0 executable.

### 8.1 `sub_73B440` is a row initializer

The function at `0x0073B440` copies seven stack arguments into the supplied HSM candidate row:

| Input | Destination |
|---|---|
| arg1 | `row + 0x64` |
| arg2 | `row + 0x70` |
| arg3 | `row + 0x60` |
| arg4 | `row + 0x68` |
| arg5 | `row + 0x6C` |
| arg6 pointer | 16 bytes to `row + 0x40` |
| arg7 pointer | 16 bytes to `row + 0x50` |

It then initializes `+0x74 = 0xFFFFFFFF`, `+0x78 = 0`, `+0x90 = 0.0f`, and `+0x94/+0x96 = 0`, and returns after cleaning seven arguments (`ret 0x1C`). It does **not** resolve a Jack Spot or calculate the livery-selection key; the DWORD is supplied by its caller.

The complete PC .text scan found one direct relative CALL to `sub_73B440`, at `0x0075F3E1`, inside `sub_75F190`.

### 8.2 Native caller `sub_75F190` selects a proximity candidate

The caller:
1. obtains the player's current transform;
2. iterates a table count returned by `sub_5EA220` of `0x1AF` (431) entries; helper `sub_5EA290` addresses an entry at a `0x80)-byte stride;
3. only processes entries whose low nibble at `entry + 0x6A` equals 1;
4. resolves a corresponding object via `sub_5EA3F0`, reads its transform at `+0x30`, compares its distance to the player's transform, and retains a closest candidate subject to the current threshold;
5. builds the selected HSM row through `sub_73B440`.

This is a **spatial/proximity-selected candidate path**, not a lookup by VehicleId alone.

### 8.3 The two candidate arguments have different origins

In the native `0x75F3E1` call:

- HSM row `+0x64` (arg1) is derived from the selected 0x80-byte table entry via its `+0x40` pointer, a nested `+0x28) pointer, the entry's `+0x44` index, and a DWORD at nested `+0x34). This is the identity value that appears as VehicleId in the HSM row.
- HSM row `+0x70` (arg2) is **not** that nested `+0x34` DWORD. The caller separately resolves an object using `sub_5EA2C0` / `sub_5EA5D0`, reads the object's DWORD at `+0x164`, and supplies that result as arg2.

The object's +0x164 field is now identified by section 10.14: it stores the active vehicle's 32-bit VehiclePaint selection/livery key and is checked against VehiclePaint+0x74. The earlier capture correlation was valid, but the field is not an arbitrary spawn context.

The native caller supplies zeros for args 3–5 (`+0x60`, `+0x68`, `+0x6C`) and supplies the selected/player transforms for args 6–7. This is the native call shape; the ADDON path intentionally uses a custom `+0x60) selection key, so the two rows are not identical contracts.

### 8.4 The selected row value flows into a transition event

After candidate construction, branch `0x0075F47A` reads `row + 0x70` for the selected row (or a separate fallback context value when no row is selected) and writes it into controller state `self + 0x9704`. It then invokes `sub_747A00` to prepare the associated candidate/context state.

A later controller path at `0x007590EC` passes `self + 0x9704` into `sub_846400`. That function:
- writes event type `0x16` into its event record;
- includes the supplied `+0x9704` value in the event payload (local record offset `+0x60`);
- submits a `0x70)-byte event record through `sub_84E840`.

A separate setup path (`sub_758F00`) can initialize `self + 0x9704` from the current player-entity record's `+0x164` value through `sub_83BED0`. That carries the livery-selection DWORD into the transition event. The later palette validation in sub_584EA0 identifies its semantics as the VehiclePaint+0x74 key.

### 8.5 Phase 1 conclusion

The passive log's three values for GT-R 435169 (`0x00124627`, `0x00124660`, `0x0012465F`) are now explained structurally: the native game can create distinct HSM candidates for the same vehicle, and the `+0x70` livery-selection key is obtained from the selected candidate entity's `+0x164` field and forwarded into the transition event. The same key is checked against the selected vehicle's VehiclePaint+0x74 palette entries. It is per-paint/per-entity, not a single per-vehicle constant.

**Superseded by section 10.14:** the object's +0x164 is the current vehicle's paint-selection key, not an unidentified spawn parameter. The remaining no-spot question is whether every ADDON transition prerequisite is satisfied; it is separate from the now-known paint key.

### 8.6 New passive capture build

Commit `95519c3deaf0e6ef3f10135eba5ac8e2afcb9b3c` adds a bounded raw dump of all 160 bytes for every donor-matching HSM native row, as four lines of ten DWORDs, on the first two passive trace hits. It changes no native function arguments and adds no detour. CI run [52312906929](https://github.com/treizederfer-web/nfs13fix_plus/actions/runs/52312906929) completed successfully, including the x86 build and steering response tests. The resulting ASI SHA-256 is `a1d2571c24041cc3d6a5f059400644c5971e5f37355b849e02b8516b413a10b5`; the ZIP SHA-256 is `b8e5d043f5f573fa31a6ba04aae50ae0b4305ff3af35cae7137c8268e6623cd0`.

Expected additional log prefix: `[addon][carswap-candidate-build] mode=passive phase=native-row-raw`.


## 9. Controller baseline and per-entity livery key — further PC disassembly (2026-12-28)

Additional disassembly around `sub_747A00` and `sub_758F00` clarifies where context values are held:

- `sub_747A00` resolves a candidate/entity index through `sub_5EA2C0` and `sub_5EA5D0`, obtains the resolved entity object from the global entity-object table, copies its transform data, and stores the entity object's `+0x164` DWORD in a context descriptor at `+0x34`.
- In `sub_75F190`'s selected-context branch (`0x75F47A)), the controller's `+0x9704` value is selected from either the active HSM row's `+0x70) when the selected candidate slot is valid, or the context descriptor's `+0x34) when the slot index is negative.
- `sub_758F00` separately obtains the current player's entity index from the player profile at `+0xA0), calls `sub_83BED0` to read that entity object's `+0x164), and initializes controller `+0x9704) and `+0x9708) with that value.

This establishes that +0x164 carries a per-entity paint/livery selection key in both the current-player baseline and selected spatial-candidate paths. The newer sub_584EA0/sub_594560 analysis identifies that key as VehiclePaint+0x74; it is neither a VehicleList property nor a generic spawn statistic.

### New diagnostic comparison

Runtime commit `4b16e23738aa34954832660fa10184b3f1cf5af4` adds a bounded passive log of the current player's entity index and its `+0x164) value, using the same native accessor (`sub_83BED0`) as the controller setup path. New line prefix: `[addon][carswap-candidate-build] mode=passive phase=player-context`.

The read occurs only on the first two passive trace hits. It does not feed the ADDON candidate builder, change its arguments, or modify controller state. At the time this note is written, Windows x86 CI/runtime verification for commit `4b16e23738aa34954832660fa10184b3f1cf5af4` is pending.

**Superseded by section 10.14:** the player's +0x164 is the current player's VehiclePaint selection key. It is not automatically a valid key for the ADDON's separate palette; use a package-owned Paint+0x74 value instead.


### 9.1 Passive comparison build verified (2026-12-28)

- Source commit: `4b16e23738aa34954832660fa10184b3f1cf5af4`.
- GitHub Actions [run 52315968145](https://github.com/treizederfer-web/nfs13fix_plus/actions/runs/52315968145): completed successfully; Windows x86 configure/build and steering response tests all passed.
- Artifact ID: `18057533448`, archive contains only `NFS13Fix.asi` (9,442,816 bytes).
- ZIP SHA-256: `76f0cd4b36cbb54dd1d5ae829cafd2b431336d87885ffb73d47e5f033685099f`.
- ASI SHA-256: `addd04fbc8d425920c08c1e886ac7f190c741fe8892103470c21094361d8c894`.

This only verifies compilation/tests. The passive calls to `sub_83BED0` and the raw native-row trace have not yet been validated in-game. New lines are `phase=player-context` and `phase=native-row-raw`, limited to the first two CarSwap candidate-table builds when `CarSwapCandidateBuildTrace=1`. No candidate builder arguments or controller state are modified by the trace code.


## 10. PC static follow-up — entity-table +0x164 is a livery-selection DWORD; do not transfer pair semantics from another class (2026-12-28)

Further review of the PC retail .text dump identified an important class-boundary distinction.

### Entity-table evidence used by CarSwap

- Global entity-object table: `dword_10EDB68`.
- `sub_571160` resolves a supplied entity index (plus the manager's base index at `+0x293C)) through that table and returns the entity-object pointer.
- `sub_83BED0` calls `sub_571160`, reads only the returned entity object's DWORD at `+0x164), and copies that one DWORD to its output. It does **not** read `+0x168`.
- `sub_75F190` obtains a candidate entity object through `sub_5EA2C0` / `sub_5EA5D0), copies its transform, and reads its `+0x164) directly into the HSM row's `+0x70).
- `sub_747A00` resolves another candidate entity object through the same candidate-index/table path and reads its `+0x164) into the context descriptor at `+0x34).
- `sub_758F00` obtains the player's entity index from profile `+0xA0), calls `sub_83BED0), and stores the returned DWORD in controller `+0x9704) and `+0x9708).
- An independent consumer at `0x64B9C3` also calls `sub_83BED0`. It compares the returned DWORD with `0xFFFFFFFF`; when non-sentinel, it uses the value as an index into a manager-owned table at `+0xA5D0`. In the CarSwap/vehicle-palette path this DWORD is a VehiclePaint+0x74 selection key; this independent callsite may also use that key as an index into its own manager table. It is not a VehicleId or a Jack Spot ID.

### Separate controller-class pair evidence — not proven for entity objects

A different state/controller object has a two-DWORD field at `+0x164/+0x168):

- `sub_651460` copies both words from its `this) object to an output pair.
- `sub_64AD00` initializes that controller object's `+0x164/+0x168) and several adjacent pairs from globals `0x01177108/0x0117710C`.
- `sub_643B40` and its helper path produce/resolve that same sentinel-backed pair representation.

Those functions operate on a different manager/controller object; there is no evidence that the object returned from `dword_10EDB68` is the same class or that its `+0x164/+0x168) follows this pair contract. The previous note calling the entity-table field "pair-backed" was too strong and is corrected here.

### What remains unknown

- The semantic name and ownership of entity-table object `+0x164).
- The meaning of entity-table object `+0x168); the native CarSwap accessor does not read it.
- Whether the first DWORD is appropriate for a direct, no-Jack-Spot ADDON swap at the player's transform.
- Which object/event state must be initialized for the direct swap path.

The known GT-R HSM values (`0x00124627`, `0x00124660`, `0x0012465F)) are context-derived and not unique to VehicleId 435169. Do not synthesize them from VehicleId, copy the first matching donor row, or substitute zero.

### New bounded passive comparison

NFS13Fix Plus commit `7628c4a9892a37102871de9122924582d39e129b` extends the diagnostic-only player-context capture:
- It records the native `sub_83BED0) output.
- It resolves the same player entity object through `sub_571160) and records the object pointer plus raw `+0x164/+0x168).
- It logs whether raw `+0x164) matches the value returned by `sub_83BED0).

This is read-only and bounded to the first two CarSwap candidate-table builds. Neither raw value is passed to the ADDON builder, and no controller/HSM row is modified. CI run [52318932676](https://github.com/treizederfer-web/nfs13fix_plus/actions/runs/52318932676) is in progress at the time of this documentation correction; verify its Windows x86 result before distributing the new build.

The exact next static/runtime steps are:
1. Confirm the new capture's object pointer and both DWORDs.
2. Check whether entity `+0x168) is read/written by code operating on the same entity class.
3. Identify the constructor/vtable or other class evidence for objects in `dword_10EDB68).
4. Continue tracing the event type `0x16) consumer before choosing any direct-swap context value.


### 10.1 Two-word entity observation build verified (2026-12-28)

- Source commit: `7628c4a9892a37102871de9122924582d39e129b`.
- Windows x86 GitHub Actions [run 52318932676](https://github.com/treizederfer-web/nfs13fix_plus/actions/runs/52318932676): successful configure/build, CTest and artifact upload.
- Artifact ID: `18059941587`; archive contains only `NFS13Fix.asi` (9,443,328 bytes).
- ZIP SHA-256: `0f2b43725d3f5847dfb1cd8ef8103fcafedc1d605b71328f704d96670098bd6e`.
- ASI SHA-256: `af5d1050c861dfcc44a8598d6fd8f1d46f756e7215354dafcb476db548ea7895`.

The diagnostic log now records the raw player entity object pointer, `+0x164), `+0x168), the native accessor output, and a match check. It remains in-game untested and read-only.

 
## 10.2 Runtime capture — player context and candidate-row correlation (2026-12-28)

The new runtime log is present at `treizederfer-web/dumps-and-other-files/NFS13Fix.log` on `main` (blob SHA `2bb4d7723c81a21dc25f2a139911b517e1fd8ee8`, 311 lines). It contains both expected passive hits with `CarSwapCandidateBuildTrace=1`.

### Player entity observation

On both hits:
- Player entity index: `0`.
- Native `sub_83BED0` output: `0x00124628`.
- Resolved player entity object: `0x18EB4410`.
- Raw entity `+0x164): `0x00124628`, matching the native accessor.
- Raw entity `+0x168): `0x0F0E94B0` (observed, still semantically unknown).

The matching accessor/raw value validates that the diagnostic is reading the intended player entity field.

### Newly observed native HSM row correlation

Native HSM row index 6 logs:
`keys={00113BD2,122701,00113BD3,001E59D3,00124628}`.

The fifth DWORD is row `+0x70), and it exactly matches the player entity's `+0x164` value `0x00124628`. Given the static result that candidate row `+0x70) is populated from a resolved entity object's `+0x164), this suggests that row 6 may correspond to the current player entity/current vehicle. This is not yet proven because the current trace does not print row 6's source entity index or resolved entity-object pointer. Do not label `VehicleId=122701` as the player's current VehicleId solely from this correlation.

In contrast, donor VehicleId `435169` still appears in three HSM rows with different values:
- index 22: `+0x70 = 0x00124627`;
- index 54: `+0x70 = 0x00124660`;
- index 92: `+0x70 = 0x0012465F`.

This is direct runtime confirmation that the context value is per candidate/entity instance, not a vehicle-level field.

### ADDON candidate construction status

On both passive hits:
- Existing code passes `spawn=0x00124627` (the first donor-matching row, index 22) to the native ADDON row initializer.
- The resulting ADDON row is readable.
- The ADDON is appended at HSM index 184 (count 184→185).
- The ADDON candidate is armed with the player's transform.

This establishes that table construction and arming work. The log contains no ADDON selection/transition activation event, so it does not prove the final CarSwap or a direct no-Jack-Spot swap.

### Next steps

1. Trace the source entity index and resolved entity-object pointer that produced native HSM row 6; compare it to player object `0x18EB4410`.
2. Continue through the selected-row branch in `sub_75F190) / `sub_747A00) and the consumer of event type `0x16).
3. Determine whether the player context `0x00124628) is an appropriate ADDON transition input only after the native consumer path is understood.
4. Do not change the production builder argument, set it to zero, or toggle the no-spot flag based only on the current correlation.

The requested runtime capture is complete; no additional runtime log is required yet.


## 10.3 Static transition path — correction: row state 3 is not required for no-spot transition

A closer reading of `sub_761F40` shows two branches into `sub_758F00`, not a single mandatory `row+0x78 == 3` gate.

1. `sub_761C20` initializes controller `+0x96BC = 0xFFFFFFFF`.
2. `sub_761F40` calls `sub_75D290` on the selected row, then checks row `+0x78`.
3. If row `+0x78 == 3`, it copies row `+0x74` into controller `+0x96BC`, and proceeds to `sub_758F00).
4. Otherwise, it calls `sub_73B520(row)`. This validator returns true when row `+0x60` or `+0x68` equals global `dword_10C5BB4`; a false result exits, while true also proceeds to `sub_758F00`.
5. Native target setter `sub_73B7D0` writes the selected target key to `dword_10C5BB8) and `dword_10C5BB4`.
6. The ADDON synthetic row initialized by `sub_73B440` has row `+0x60 = definition.vehicleId`; the current selection hook wraps `sub_73B7D0`. Thus an ADDON target setter call yields the selected-key match in `sub_73B520`, even when the synthetic row's `+0x78` remains zero.

On that normal non-`3` path, controller `+0x96BC` remains the `0xFFFFFFFF` default. `sub_758F00` checks this field before its physical-spot event / lookup block and skips that block when the sentinel remains.

The native candidate initializer `sub_73B440` sets row `+0x74 = 0xFFFFFFFF` and `+0x78 = 0`. Current ADDON arm code changes only row `+0x40/+0x50` transforms and `+0x64) VehicleId, so it preserves both defaults.

**Important correction to section 10's earlier interpretation:** `row+0x78 == 3` is an alternate branch that loads `row+0x74` into controller `+0x96BC`; it is not required to enter `sub_758F00`. The ordinary selected-key validation branch also reaches it and retains the no-spot sentinel.

Static control-flow now indicates a generic no-physical-spot route already exists for the synthetic row. Runtime proof is still required that EasyDrive reaches the target setter / selected-row transition for the ADDON and that event type `0x16` completes. The donor-derived `row+0x70` context is still unresolved and must not be changed without evidence.

### 10.4 Player profile field diagnostic build

- Source commit: `6b772484912b384989bd34b552beed18313df4a0`.
- Windows x86 CI run `52335728937`: success, including configure/build, CTest, artifact upload.
- Artifact ID `18067262234`; ZIP SHA-256 `70b1991be064ed57bd919818758a54d5ba7881f41cb13c7e8a1f19c3e89993ce`; ASI SHA-256 `e143f4fa5e02cf96a207a0142c7498ab933c7e79dd8b471c5284cde66751559f`.
- New passive trace records controller/HSM `+0x970C` as `profile970C` and emits `phase=player-context-row` for native rows whose `+0x70` equals player entity `+0x164`. This is diagnostic only; it does not change builder args or row state.
- Expected new lines: `phase=player-context` (includes profile970C) and `phase=player-context-row`; the first runtime result is recorded in section 10.5 below. `carswap-hsm-tick` traces are expected only once the ADDON is actually made the target.


### 10.5 Runtime result — player VehicleId correlation and unresolved activation (log SHA ebeb9c0b915ceb57cb047edf4cd89de683ae9b21)

The uploaded log was captured with `CarSwapCandidateBuildTrace=1`, source build containing the passive `profile970C` instrumentation. It supersedes the row-6 expectation above.

- Player entity index 0 resolves to object `0x18EB4410`; entity `+0x164 = 0x00124628`. Controller `+0x970C = 0x00108E4F`, which is decimal VehicleId `1085007`.
- Native HSM row 34 contains VehicleId `1085007`, context `+0x70 = 0x00124628`, and `profile970CMatchesVehicle=1`. This is the runtime match between the controller profile field and the current player VehicleId in this capture.
- Row 6 is VehicleId `122701` and reports `profile970CMatchesVehicle=0`. It shares context `0x00124628` with row 34 and several additional rows. Therefore row+0x70 equality with player entity+0x164 is not a unique current-vehicle test; the prior hypothesis that row 6 was the player's current vehicle is rejected.
- The donor VehicleId `435169` is present on HSM rows 22, 54, and 92 with contexts `0x00124627`, `0x00124660`, and `0x0012465F`. The current builder still picks row 22 / `0x00124627`; none of the observed evidence proves that choice is semantically correct for ADDON spawn.
- The ADDON candidate is built and appended at index 184 (count 184→185), with selection key `2000000100`, spatial key zero, and player transform arm. EasyDrive ADDON model and one no-spot child are injected. Skyline V38 localized text, HI bundle request, HandlingBehaviour lookup, and addon resource lookups resolve.
- No EasyDrive child-selection, native CarSwap target-setter, event-dispatch, or transition hit appears in this log. Thus it demonstrates construction/injection/resource resolution, not an actual selection, event, or successful swap.

**Next:** record a fresh trace only after explicitly entering the ADDON `SWAP CAR` child and activating it once. Observe the child-selection hook, `sub_73B7D0` target setter, event dispatch at `0x008188E0`, and transition at `0x0075D590`. Do not change the donor context to `0x00124628`, VehicleId `1085007`, or zero based on this log alone. If the selection hook remains silent after a confirmed activation, inspect EasyDrive callback wiring before mutating candidate fields. No production code change is justified yet.


## 10.6 Static EasyDrive action route — SWAP CAR selection dispatches native JackIt directly

The complete PC executable was used to verify the event routing and the exact callback path. These are static findings; no additional runtime trace was added.

### Native event routing

- The EasyDrive event dispatcher is `sub_80E7A0`. It dispatches the event IDs resolved from the game's string hash table.
- `SelectLocation` resolves to hash `0x85446B83` (data slot `0x0117F2F0`) and routes to `sub_803BF0`.
- `JackIt` resolves to hash `0x5FBBB8C7` (data slot `0x0117F7C0`) and routes to `sub_803C60`.
- `SetWaypointToJackspot` is a separate action; it is not required for the direct addon swap route.
- The strings `StartGameModeTimer` and `StopGameModeTimer` are present at `.rdata` addresses `0x00FB9720` and `0x00FB9734` respectively. The listener registration in `sub_693F90` associates them with `sub_675EA0` and `sub_675EC0`.

### Native selection and activation

- `sub_803BF0` parses the selected child ID, walks the model's 12-byte child records (model pointer at `self+0xD4`, list at model `+0x18`, count at model `+0x10`), and writes the matching child pointer to `self+0xD8`.
- `sub_803C60` is the native `JackIt` action. It requires the model and selected-child pointers, then checks GameModeManager `TimerRunning` at context `+0x2E74`. It also reads the player's profile record and refuses the action while lifecycle state `+0x89C` equals 1 or 3. If both gates pass, it calls `sub_73B7E0`, `sub_73B7F0`, then calls `sub_73B7D0` with the selected child `child[0]`.
- `sub_73B7D0` stores its input to both target globals `dword_10C5BB8` and `dword_10C5BB4`. The current `HookedCarSwapTargetSet` wraps this function and arms the selected ADDON candidate immediately after the native target is set.
- Source `HookedEasyDriveChildSelect` already implements the intended direct route: it calls native `sub_803BF0` first, validates that the newly selected child is the ADDON's `{vehicleId, 0xFFFFFFFF, 2366058}` SWAP CAR record, then calls native `sub_803C60` directly. This does not open the normal Jack Spot action submenu; the action is started immediately after child selection.
- `HookedEasyDriveSetDestination` separately suppresses the physical destination path for an ADDON child whose spatial key is `0xFFFFFFFF`. These two hooks have distinct jobs: child selection launches JackIt; the Set Destination guard prevents the no-spot sentinel from being dereferenced as a physical spot.

### What the gates mean

- `TimerRunning` is a GameModeManager byte at `+0x2E74`. The setter `sub_6F4650` starts the timer machinery when setting it to 1 and stops it when setting it to 0. Registered event handlers `sub_675EA0` / `sub_675EC0` set and clear this byte for Start/StopGameModeTimer.
- Player record `+0x89C` is a transient lifecycle state. The action does not test the ADDON VehicleId, ownership, bundle, manufacturer, donor ID, or Jack Spot key here. It only rejects states 1 and 3 while the player is in those phases.
- Thus a failed direct action can be caused by the timer or temporary player lifecycle gate. Neither is evidence by itself that the ADDON child structure or candidate key is malformed.
- Static analysis confirms the conditions and their setters/registration, but cannot prove the timer byte and player lifecycle state at the exact moment the user operates EasyDrive in a live Solo session. This is one of the remaining end-to-end runtime facts; do not request a diagnostic build just to observe it.

### Important interpretation of the previous log

The earlier `NFS13Fix.log` does not contain a child-selection activation hit because `HookedEasyDriveChildSelect` has no hit counter or selection log. The native `sub_803C60` function is called directly from this hook and is not wrapped by the logging-only helper `HookedEasyDriveSelectedChildActivate`. Therefore the absence of an activation line in that log is **not evidence** that the child was not selected or that the callback did not run. This supersedes the earlier "missing activation hit" interpretation in section 10.5.

## 10.7 Historical candidate-context hypothesis — superseded by the 2026-12-29 VehiclePaint reverse

The earlier interpretation that candidate +0x70 must be the player's entity context was based on a correlation through entity+0x164. That interpretation is superseded by the later native resource-graph review documented in section 10.12.

Current correction:
- sub_747AA0 copies the native descriptor DWORD at entry+0x10 into HSM candidate row+0x70; the related entry+0x1C DWORD is copied to row+0x64.
- In the extracted GT-R 435169 HI/LO resource graph, the values associated with the native candidate +0x70 field correspond to VehiclePaint resource keys; each sampled VehiclePaint object's +0x74 UniqueId equals the low DWORD of its own 64-bit BNDL ResourceID.
- sub_68C480 commits a selected customization object's resource value into the active vehicle slot context. It does not choose a default palette entry.
- The current AppendAddonCarSwapCandidate therefore uses a donor-owned paint key as a temporary compatibility source; it no longer reads the player's entity+0x164 as its paint value. This still depends on the donor's palette and is not donorless.
- The older player-context commits and log remain historical evidence about entity context, but they do not prove that entity+0x164 is the correct paint resource for a synthetic ADDON. Do not reintroduce that earlier assumption.

See section 10.14 for the native livery/default rule and package construction implications.


## 10.8 Native transition event ordering and no-spot sentinel timing

The selected-target → HSM transition chain is now traced through the main executable's control flow:

1. Native `sub_803C60` (JackIt) calls `sub_73B7E0`, `sub_73B7F0`, then `sub_73B7D0(child[0])). The target setter stores the ADDON selection key in both target globals. The ADDON hook then calls `ArmAddonCarSwapCandidate`, refreshes the player transforms while preserving the candidate's assigned `row+0x70` paint-resource key, and writes the ADDON VehicleId to `row+0x64` only after the transform writes succeed.
2. Native HSM handler `sub_761C20` sees the target global in its event-record list, checks the event's VehicleId with `VehicleAvailability_Check_Thunk_68F190`, and initializes its transition state. The existing ADDON availability hook returns true for a configured, ready ADDON VehicleId at this gate.
3. `sub_761C20` initializes controller fields, sets `+0x96BC = 0xFFFFFFFF` (no physical Jack Spot), and initially copies the event's third DWORD to `+0x96B8`. It then calls `sub_75D590`.
4. `sub_75D590` performs transition-begin setup (including internal state/flags and setting controller `+0x9700 = 1`); the disassembled body does not call `sub_758F00` synchronously. Therefore `HookedCarSwapTransitionBegin`, which calls the native function first and then writes `+0x96B8 = 0xFFFFFFFF` for the synthetic ADDON row, completes before the later selected-row HSM tick consumes the candidate.
5. The subsequent selected-row handler `sub_761F40` calls `sub_75D290(row)`. For row state `+0x78 != 3`, it takes the normal `sub_73B520(row)` key-validation path; that validator accepts the synthetic row because `row+0x60 = VehicleId` and the target setter set the same global target key. The alternate state-3 branch is not required.
6. On success, `sub_761F40` calls `sub_758F00`. This reads selected candidate `+0x64` and `+0x70` and passes those two values together to external/patched `sub_6C2020`. It skips the physical Jack Spot route because controller `+0x96BC` remains `0xFFFFFFFF`.

### Candidate eligibility details

- `sub_742400` compares target key with candidate `+0x60/+0x68`, checks candidate VehicleId `+0x64` through the same `VehicleAvailability_Check_Thunk_68F190` availability gate, then updates row `+0x98`. A target-matching synthetic row has its selection key at `+0x60`; its `+0x68) spatial key remains zero as required for no-spot.
- Native candidate constructor `sub_73B440` initializes the remaining candidate state fields, including `+0x74), `+0x78), `+0x98), and `+0x99). The ADDON arm path deliberately preserves these native defaults and only refreshes transforms, context, and VehicleId.
- `sub_75D290` processes the candidate state before `sub_73B520). The branch that copies `row+0x74` to controller `+0x96BC` requires candidate state 3; that is an alternate physical-spot route. The normal selected-key route remains available while the synthetic row has state 0.
- The two controller fields remain distinct: `+0x96B8) is the auxiliary spot/event key forced to `FFFFFFFF` by the ADDON transition hook; `+0x96BC) is the physical-spot sentinel already initialized to `FFFFFFFF` on the normal selected-key route. Do not interchange them.

This ordering confirms that the current hooks are placed before the native selected-row consumer, and that the candidate's key and state defaults are consistent with the no-physical-spot path. The external/patched implementation reached through `sub_6C2020` remains the main static boundary in this captured image.


## 10.9 JackIt HSM refresh — synthetic candidate is rebuilt and re-armed before target processing

The full update path around `0x761700–0x761C20` clarifies the exact ordering after EasyDrive calls native JackIt.

### Native JackIt request sequence

1. `sub_73B7E0` writes byte `0x1179DDC = 1`. This is a request for the CarSwap candidate catalogue to refresh; it is not the separate adjacent byte `0x1179DDD`.
2. `sub_73B7F0` writes `FFFFFFFF` to `dword_10C5BB4`.
3. `sub_73B7D0(targetKey)` writes the selected target VehicleId to both `dword_10C5BB8` and `dword_10C5BB4`. For the ADDON, the target key is the configured addon VehicleId.
4. The existing `HookedCarSwapTargetSet` arms the current synthetic row after the native setter. This is an immediate arm attempt against the current table.

### HSM refresh path

At code path `0x761B75` in the HSM update:

1. It checks `byte_1179DDC`.
2. If set, it iterates the current HSM candidate rows (base `self+0x50`, stride `0xA0`). Rows with lifecycle state `+0x78 == 2` or `== 3` are cleaned with `sub_758B00`.
3. It calls `sub_747AA0` to rebuild the native candidate catalogue.
4. The source hook `HookedCarSwapCandidateTableBuild` wraps that exact native rebuild and calls `AppendAddonCarSwapCandidate` after the native function returns. The append routine resets its cached indices, appends the ADDON candidate to the rebuilt table, and — because the native target globals still equal the ADDON VehicleId — calls `ArmAddonCarSwapCandidate`.
5. The append/re-arm therefore happens after the catalogue has been rebuilt and before the subsequent pending-target processing in the same HSM update path. The row is recreated at the new synthetic index; its transforms are refreshed from the player, while its +0x70 paint key remains the ADDON candidate's assigned resource key.
6. The refresh path clears `byte_1179DDC` after `sub_747AA0` returns.

This proves that the synthetic row is not expected to survive as the same memory/index across JackIt's refresh. It is deliberately reconstructed by our hook and re-armed using the fresh row pointer. The initial arm in `HookedCarSwapTargetSet` is followed by a second, authoritative arm during the refresh.

### Pending target / candidate eligibility

- After the refresh, the HSM update continues to its pending-target scan. The transition record target key is compared to `dword_10C5BB8`; its associated VehicleId is checked through `VehicleAvailability_Check_Thunk_68F190`. A successful record initializes the transition and later reaches `sub_75D590`.
- `sub_742400` compares the current target key against candidate `+0x60/+0x68`. It writes candidate byte `+0x98 = 0` when the candidate key is already the selected target. It can write `+0x98 = 1` for a non-target candidate when VehicleId availability / native ownership checks pass. Therefore a zero `+0x98` on the selected ADDON candidate is the expected selected-target result; do not force it to 1.
- The selected-row transition path separately validates the selected key with `sub_73B520`. The no-spot synthetic row is designed to follow that normal key path with `+0x78 = 0), not the state-3 physical Jack Spot branch.
- The adjacent byte `0x1179DDD` is a different state latch, written independently by the HSM update path at `0x761885` / `0x761A01`. Its complete semantic name is not established here. Do not treat it as the JackIt refresh flag `0x1179DDC`.

### Consequence for ADDON source

The current two-stage arming design is consistent with the native lifecycle:
- `HookedCarSwapTargetSet`: arm the current ADDON row immediately after target storage.
- `HookedCarSwapCandidateTableBuild`: reconstruct the ADDON row after native catalogue refresh and re-arm with fresh player transforms / preserved ADDON paint key.

No additional code change is indicated by this ordering. The remaining non-static boundary is the external/patched call reached by `sub_758F00` (`sub_6C2020)); final end-to-end behavior still requires one consolidated validation after static review is exhausted.


## 10.10 Stale EasyDrive child pointer — verify current event and selected-model ownership before JackIt

A further review of `sub_803BF0` and `sub_803B60` found a concrete stale-state edge case in the direct JackIt wrapper.

### Native selection semantics

- `sub_803BF0` receives the current event's child selection name as a decimal string.
- It calls `sub_EDB8AA`, a wrapper around base-10 signed integer parsing.
- It scans the currently selected model's child array at `model+0x18`, count `model+0x10`, with 12-byte entries. It compares the parsed value directly to each entry's first DWORD `child[0]`; **there is no decrement in the child selector**.
- Only on a match does it write `self+0xD8 = &child[i]`.
- On no match it returns without clearing `self+0xD8`.
- `sub_803B60` changes the selected model pointer at `self+0xD4`, but does not clear `self+0xD8`. Thus a previously selected model's child pointer can remain after a model change until a new child match overwrites it.

### Risk in the original direct activation wrapper

The previous `HookedEasyDriveChildSelect` called native `sub_803BF0`, then checked only the stored pointer at `self+0xD8` and its three child words. If the current event's selection did not match a child, or if the selected model had just changed, that pointer could be stale. In an unlucky sequence it might still point to an ADDON `SWAP CAR` entry and incorrectly call `sub_803C60`.

### Static-safe correction

Source commits:
- `4da51449dee8594dd2dafa3433bdaf60ddf96c1e`: introduced current-event selection parsing; its initial `parsedSelection - 1` comparison was incorrect and has been corrected.
- `141ead76b207fd6e3a9007bd1898552f4d9802e6`: require the stored child pointer to lie within the currently selected model's current 12-byte child array, on a 12-byte boundary, and require that array to be readable.
- `0116b5f49249db7d9f81a5be2487b12068b7fd4d`: correct the matching condition to `parsedSelection == child[0]`, exactly matching `sub_803BF0`.

The wrapper still calls native `sub_803BF0` first and only calls `sub_803C60` after all of these conditions and the ADDON-specific three-DWORD child match pass. No native selection behavior is changed; the hook now verifies that the native selected pointer corresponds to the current request and current model.

This correction is entirely static-derived. It does not need a diagnostic hook or an intermediate in-game test. The consolidated final validation remains deferred until the remaining static transition review is complete.


## 10.11 Signed decimal EasyDrive child-key range — corrected

The parser is signed, but the child selector does **not** add or subtract one from the parsed key.

- `sub_EDB8AA` is a thunk to `sub_EDB87B`; `sub_EDB87B` calls `sub_EE0060` with base 10 and flags 0. `sub_EE0060` calls the signed integer parser `sub_EDFE35`.
- In `sub_803BF0` (the child selector), the parsed EAX is compared directly to each child record's first DWORD. There is no `dec eax` or `sub eax,1` in this function.
- The decrement appears in a different function, `sub_803B60`, which selects a model row by one-based menu index. That model-selection rule must not be applied to child selection.
- Manifest validation continues to enforce `vehicleId <= INT32_MAX`; `INT32_MAX` itself is representable by the signed parser and is a valid child key. The previous temporary restriction to `INT32_MAX-1` was incorrect and has been reverted.
- Source commit `0116b5f49249db7d9f81a5be2487b12068b7fd4d` corrects the EasyDrive hook guard to require `parsedSelection == childVehicleId`. Source commit `19492d7fd4640fa540029308637e7fd65d2405de` restores the manifest bound to `vehicleId <= INT32_MAX`.
- The stale child-pointer guards from `4da5144` and `141ead7` remain valid; only their parsed-key equality condition changed from the incorrect decremented comparison to the exact native comparison.

Keep the child-key and model-index semantics separate in future code and Addon Maker documentation.


## 10.12 — 2026-12-29 static reverse: VehiclePaint source, native palette commit, and donorless package design

This section is the current source of truth for the CarSwap HSM +0x70 paint-resource problem. It supersedes the earlier player-entity-context interpretation in section 10.7 and the related wording in older chronological notes.

### A. Native sub_747AA0: HSM candidate source

Static disassembly of sub_747AA0 (0x747AA0) establishes the native descriptor-to-HSM copies:
- The function obtains the currently relevant vehicle/entity descriptor records through the manager's vehicle-list table.
- For a descriptor pointer entry, it copies entry+0x1C into HSM row+0x64 (VehicleId).
- It separately copies entry+0x10 into HSM row+0x70.
- The HSM row stride is 0xA0; candidate +0x70 is therefore populated from an existing descriptor field, not computed from the player's transform or by enumerating the palette in this function.
- The function resolves/validates entity state and transforms while building candidate rows, but it does not itself enumerate VehicleColourPalette or select a VehiclePaint import by array order.

The GT-R resource extraction provides the key cross-check for the HSM livery-key interpretation: each of the six sampled paint objects has its own +0x74 UniqueId equal to the low 32 bits of that paint object's 64-bit BNDL ResourceID. The observed GT-R HSM row+0x70 values match these +0x74 selection values. This supports treating ADDON candidate +0x70 as the package-owned 32-bit livery-selection key, not as the full ResourceID. The field +0x70 inside each VehiclePaint is a separate UI image reference, as established in section 10.14.

### B. Native sub_68C480: selected customization value is committed, not defaulted

Static disassembly of sub_68C480 (0x68C480) and its helper sub_6842D0 shows:
- sub_6842D0 scans a nested customization-choice tree. It compares the requested selection key with each child object's DWORD at +0x14.
- When a child is found, sub_68C480 obtains its stored resource value. It prefers child +0x1C when nonzero; otherwise it falls back to +0x0C, then +0x10 where present.
- The chosen value is written to the active slot context at manager + 0x82B0 + slot * 0xD8, then native customization events are dispatched.
- This is the commit path for an already-selected customization item. It does not walk the palette and does not establish that the first palette import is the default.

Therefore the package must carry an explicit default paint identity, or a separately proven native default-selection field. Import order alone is not evidence of default selection.

### C. GT-R 435169 HI/LO package graph — exact observed layout

The extracted HI and LO BNDL payloads have the same relevant resource graph:
- VehicleComponent ResourceID 0x010000000006A3E1, BNDL entry type 0x015, references VehicleColourPalette 0x010000000006A408 through its object import at +0x1C.
- VehicleColourPalette ResourceID 0x010000000006A408, BNDL entry type 0x015, references schema 0x0100000000002AA0 and six VehiclePaint objects at:
  - 0x0100000000124627
  - 0x0100000000124660
  - 0x010000000012465F
  - 0x0100000000163210
  - 0x010000000012462A
  - 0x0100000000124661
- Each of those six resources is a BNDL 0x015 Genesys object with one schema import, Genesys.Gen.VehiclePaint schema 0x2AA7. The extracted object payloads are 0xC0 bytes each.
In every one of the six sampled paint payloads, the schema-declared UniqueId at object +0x74 exactly equals the low 32 bits of its own 64-bit BNDL ResourceID; static sub_584EA0 compares this +0x74 value against the current 32-bit livery selection key. The separate UniqueId at +0x70 has different values (0x001B8B5A, 0x001B8B61, 0x001B8B59, 0x001B8B84, 0x001B8B5B, 0x001B8B82 in this sample); the global cross-BNDL scan resolves these values to type-0x1 image resources under UI/IMAGES/STREAMED. It is therefore an image/UI reference in the sampled VehiclePaint objects, not the CarSwap livery key. Preserve or replace it with a valid image reference; do not copy it into HSM row+0x70.
VehicleColourPalette uses schema 0x2AA0 (schema size 0x1C). The primary array is the pointer-to-array field at object +0x10; its count property is the byte at +0x19 (resolved through schema field-table pointer 0x94). Its six 8-byte pointer/offset entries occupy +0x1C through +0x4B and correspond to the six paint imports. The secondary field at +0x14 is pointer-to-array-to-pointer; its count property is the byte at +0x18 (schema field-table pointer 0x78). In this GT-R sample +0x18=0, so that secondary list is empty; +0x19=6 is the primary paint count. The secondary nested element schema remains unnecessary for a simple palette with secondary count zero.
- HI and LO contain the same six paint IDs and import topology. A package generator must preserve matching IDs/import relationships across both variants.

Static sub_584EA0 and the vehicle-entity initialization fallback around sub_594560 establish the simple-palette default rule: the current livery is accepted if it matches any VehiclePaint+0x74 in the active palette. If it does not match and the secondary list count at palette+0x18 is zero, initialization reads the first entry of the primary array at palette+0x10 and writes that referenced VehiclePaint+0x74 to entity+0x164. Thus the first primary array element is the default in the empty-secondary-list case; BNDL import-table order alone is not the rule.

### D. Native resource resolver — package-local exposure is structurally possible

The resource manager disassembly establishes:
- sub_6D27F0 copies a resource record's first two DWORDs into the resource-record table and inserts that (DWORD key, DWORD type) pair into the manager's lookup map at manager+0x198.
- sub_6D0FD0 first searches the current bundle/context map. If no valid record is found, it iterates the associated bundle contexts (+0x170, count +0x16C) and searches their maps.
- The local-first/associated-bundle search means a resource embedded in the ADDON's own BNDL can be visible through the game's normal resource-manager context model once the correct record is parsed and indexed.
- Important correction from the completed static dataflow: the pair inserted into the runtime lookup map is the full 64-bit ResourceID split into low and high DWORDs. sub_6D27F0 copies input DWORDs at offsets +0x00/+0x04 into resource-record +0x00/+0x04 and passes those two fields to the map insert; sub_AD4700 stores them as a pair. The map lookup sub_AD4810, reached by sub_6D0FD0, compares both query DWORDs against those stored values. The resourceType parameter name in the current C++ typedef is misleading here: it is the high DWORD of the ResourceID, not the BNDL type_id. The BNDL type_id (0x015 for the sampled Genesys objects) is stored separately at resource-record +0x3C by sub_6D27F0; it is not part of the lookup key. For the sampled GT-R VehiclePaint ResourceID 0x0100000000124627, the exact map key pair is (0x00124627, 0x01000000). Do not equate the high ResourceID DWORD with BNDL type_id.
- Current HookedVehicleResourceQueue2KeyLookup calls the native typed lookup first, then applies explicit donor fallback only for currently supported ADDON resource categories. It has no manifest-owned default paint mapping yet.

### E. Addon Maker current capabilities and gap

Current main-branch code state:
- bndl.py can read and rewrite BND2 v5 bundles. Its writer rebuilds the resource entry count/table and chunk offsets from the in-memory resource list, and its Resource dataclass represents the required entry fields/chunks/imports. Thus the low-level BND2 serializer is capable of serializing additional Resource objects if constructed and appended.
- The present converter policy is nevertheless resource-preserving: its documented retarget path does not add or remove bundle entries. There is no public add-resource constructor/graph editor in the current workflow.
- genesys.py provides schema discovery, field parsing, import resolution and targeted field updates; it does not yet provide a generic safe Genesys object builder with pointer-array/import-table creation.
- retarget.py retargets the existing VehicleComponent, physical definition, HandlingBehaviour, GraphicsSpec and known child resources; it does not synthesize a new palette or paint object.
- manifest.py currently requires donorVehicleId and has no explicit package-owned default VehiclePaint field.

### F. Donorless VehiclePaint design — proposed, not implemented or runtime-validated

The package contract should stop borrowing the donor's palette by making the default paint an explicit package-owned resource:
1. Add explicit manifest fields separating identity domains: defaultVehiclePaintResourceId (full 64-bit BNDL ResourceID of the GenesysObject) and defaultVehiclePaintSelectionId (32-bit value stored at VehiclePaint+0x74 and copied into the HSM row+0x70 livery key). Validate that the full resource exists in both HI and LO, is a type-0x15 GenesysObject using schema 0x2AA7, and that its +0x74 selection value appears in the package's own palette. The sample's +0x74 happens to equal the ResourceID low DWORD, but the manifest should not silently assume equality for all generated objects.
2. Extend Addon Maker with schema-aware constructors for VehiclePaint and VehicleColourPalette. The VehiclePaint schema 0x2AA7 is 0xB0 bytes and declares six inline 16-byte vector fields (+0x10..+0x60), a UI image-resource UniqueId at +0x70, the 32-bit selection/livery UniqueId at +0x74, then further scalar/enum fields through +0xA1. The +0x70 image reference and +0x74 selection key must remain separate. A safe builder must preserve/initialize every schema field using verified semantics or a validated neutral template; do not invent the vector/scalar/enum values. For a simple one-paint palette, create the primary array at +0x10 with one 8-byte imported-resource reference, set primary count +0x19=1, set secondary count +0x18=0, and represent an empty secondary array at +0x14. The precise one-entry byte layout should be generated from the schema and BND2 import rules, then read-back verified.
3. Append the new Genesys object entries to both HI and LO and rewrite the ADDON's VehicleComponent palette import at +0x1C to point to the new palette. Ensure HI/LO IDs, schema imports, palette references and object data are symmetric where required, then reopen and validate each written BNDL.
4. Have NFS13Fix load/validate the package-owned paint through its full 64-bit ResourceID and the native bundle map pair (low DWORD, high DWORD). Separately read the paint's +0x74 32-bit selection key and assign that value to the synthetic HSM candidate's row+0x70. This is the same kind of 32-bit value the native entity initialization validates and writes at entity+0x164; it is not the full ResourceID and does not require the high DWORD in the HSM row.
5. The full ResourceID pair is used by BNDL resource registration and import resolution; the BNDL type_id=0x015 is a separate record field. The HSM livery value is a different 32-bit selection key stored at VehiclePaint+0x74. sub_584EA0 compares it to the current livery and palette entries, while the HSM/CarSwap event path carries it as a DWORD. Do not append the ResourceID high DWORD to the HSM candidate or event. Package-local exposure is provided by the VehicleComponent → package-owned VehicleColourPalette → package-owned VehiclePaint imports, parsed/indexed under their full ResourceIDs.
6. In the simple palette case (secondary count +0x18=0), the engine fallback rule is the first primary array entry. Still retain defaultVehiclePaintResourceId and defaultVehiclePaintSelectionId explicitly in addon.json so validation does not depend on assuming that the BNDL import-table ordering mirrors the primary array.

This removes the donor paint-catalogue dependency from the CarSwap candidate path once package-owned paint/palette construction and runtime wiring are implemented. The current source still selects a donor row's +0x70 paint key provisionally. It does not yet remove other donor dependencies from the overall ADDON platform: VehicleList metadata, physical/model/render resources, handling fallbacks and other package references remain separate audit items. No runtime change or in-game test is justified while the VehiclePaint material fields and schema-safe object builder can still be researched statically.

### G. Current source behavior / CI checkpoint

- Current NFS13Fix source commit 4fe5b4e165b41449b3d0c64e250f56948b9cc3b2 builds successfully (Windows x86 workflow run 52445325232).
- The preceding functional paint-key source change 246f4da585986222f6b260afce8663e2489b2f60 also passed Windows x86 (run 52445072058).
- Current Addon Maker tests at 54e2c297d4d63d95430135778cc1872ccfb8d7b0 passed (run 52366711663).
- HI/LO paint payload extraction for GT-R 435169 passed read-only research workflow 52445456471 (artifact 18112474766).
- These are static/build/tooling checks only; they do not establish that a synthetic no-spot ADDON with a package-owned paint swaps correctly in-game.


## 10.13 — 2026-12-29 static correction: Queue2 uses full ResourceID low/high; BNDL type_id is a descriptor lookup key

The PC executable disassembly establishes that the Queue2 resource map uses the full 64-bit ResourceID split into two DWORDs. The second Queue2 argument is not BNDL `type_id`; the C++ hook parameter name `resourceType` is misleading and represents ResourceID.high32.

### BND2 resource-table row

The PC BND2 resource-table entry has stride `0x48`:
- `+0x00`: full ResourceID QWORD;
- `+0x38`: BNDL `import_offset` DWORD;
- `+0x3C`: BNDL `type_id` DWORD;
- `+0x40`: `import_count` u16;
- `+0x42`: flags byte;
- `+0x43`: stream byte.

### Native lookup and record construction

1. Parser `sub_ADEB10` walks BNDL entries at a `0x48` stride. It reads `type_id` from row `+0x3C` and passes it to `sub_ACFDE0` at callsite VA `0x00ADECDE`.
2. `sub_ACFDE0` searches a local 8-byte key/value table. The `type_id` lookup result is stored in the parser input structure at `+0x2C).
3. The BNDL row's `import_offset` from `+0x38` is stored in the parser input structure at `+0x30).
4. `sub_AD27F0` creates the 0x48-byte runtime record:
   - input ResourceID low/high `+0x00/+0x04` → record `+0x00/+0x04`;
   - input type-descriptor value `+0x2C` → record `+0x38`;
   - input BNDL `import_offset` `+0x30` → record `+0x3C`.
   The original BNDL `type_id` is therefore a descriptor-map lookup key; it is **not** copied as the same numeric value into record `+0x3C`.
5. The same parser calls `sub_ACFDE0` a second time at VA `0x00ADEDC6` with constant `0x20`. It reads the returned descriptor's `+0x28` member and places that value in parser input `+0x18`, which `sub_AD27F0` copies into runtime record `+0x18`. The record `+0x18` value is consumed by the four chunk-buffer allocation calls as an alignment/granularity parameter (see section 10.16); the exact Genesys field name and valid value set remain unknown.
6. `sub_AD27F0` passes the full ResourceID low/high pair to the map insert helper. `sub_AD4810` searches the map by comparing both DWORDs.
7. `sub_AD0FD0` (RVA `0x006D0FD0`, IDA VA `0x00AD0FD0`) searches the primary manager map and then attached bundle contexts. The current C++ Queue2 wrapper calls the second DWORD `resourceType`, but it is ResourceID.high32. The sound fallback predicate `resourceType==0` is therefore ResourceID.high32==0; the observed Physical root pair is low32=VehicleId / high32=`0x01000002`.

This corrects the former interpretation that the BNDL `type_id` is stored at runtime record `+0x3C). The field at record `+0x3C` is the BNDL `import_offset`; record `+0x38` stores the value returned by the BNDL `type_id` descriptor lookup.

### Stream and import context

- `sub_ACFDD0` selects a context entry from a table with `0x210)-byte stride.
- `sub_ADEB10` compares BNDL row stream `+0x43` with the active stream and switches to the corresponding context when required.
- `sub_AD29C0` resolves imports from the full ResourceID low/high pair and uses import-entry `raw_offset` at `+0x08` to choose an 8-byte handle relocation (high bit set) or the ordinary pointer relocation path.
- The exact descriptor classes/vtables, HI/LO selection and parent context across asynchronous child requests remain open.

## 10.14 — 2026-12-29 static reverse: native paint validation/default and package-owned one-paint palette

### A. VehiclePaint field roles in the inspected schema/sample
- Genesys schema 0x2AA7 declares VehiclePaint object size 0xB0. The six inline vector fields occupy +0x10, +0x20, +0x30, +0x40, +0x50 and +0x60 (each 16 bytes).
- Field +0x70 is the schema-named UniqueId `Display_Texture` (hash 0xED6F3C90). In all six GT-R 435169 paint objects its values resolve through the global cross-BNDL catalogue to type-0x1 image resources in UI/IMAGES/STREAMED. It is a swatch/image reference, not the CarSwap livery key; its global null-safety remains unproven (see section 10.15).
- Field +0x74 is a separate CgsCore.UniqueId (name hash 0x655D3F5F). sub_584EA0 compares this DWORD against the requested/current livery key. In all six inspected GT-R paints it equals the low DWORD of that paint's full BNDL ResourceID, but this equality is an observed sample convention, not a universal generation rule.
- Remaining fields +0x78..+0xA1 include another UniqueId, eight 32-bit typed scalar fields, and two 16-bit/byte-sized typed values. The semantics of all visual/material parameters are not yet decoded; a generator must not zero or fabricate them.

### B. sub_584EA0 — membership validation
- Resolves the vehicle's active VehicleComponent and its VehicleColourPalette import at component +0x1C.
- Reads palette secondary-list count at +0x18. If nonzero, iterates the secondary array at +0x14, calls sub_57C3A0 for each entry, and compares either the entry's selection field +0x24 or the nested referenced paint object's +0x74 against the requested livery DWORD.
- If secondary count +0x18 is zero, reads primary-list count at +0x19 and iterates 8-byte resource references from the primary array pointer at +0x10; each referenced VehiclePaint object's +0x74 is compared with the requested livery DWORD.
- Returns true when the key belongs to the active palette, false otherwise. Thus HSM row+0x70 is a 32-bit VehiclePaint selection key, not a BNDL ResourceID and not VehiclePaint+0x70's UI image key.

### C. sub_594560 — default selection on vehicle-entity initialization
- The initialization path first passes the entity's current livery DWORD at entity +0x164 to sub_584EA0.
- If sub_584EA0 accepts it, the existing selection is retained.
- If validation fails and the palette secondary count at +0x18 is nonzero, the code takes the first secondary entry, resolves its nested paint reference, reads that VehiclePaint object's +0x74, and writes it to entity +0x164.
- If the secondary count is zero, the code instead follows the primary array at +0x10, takes its first 8-byte reference, reads the referenced VehiclePaint object's +0x74, and writes that value to entity +0x164. The code assumes that primary array has an entry; for a valid simple palette, set +0x19=1.
- Therefore the default in a simple palette is the first primary array element, not merely the first BNDL import. This is a demonstrated native fallback rule. The alternative non-empty secondary-list semantics are only partially decoded and are not required for a one-paint package.

### D. Exact simple palette schema/layout facts
- Schema 0x2AA0 is 0x1C bytes, with primary pointer-to-array field +0x10, secondary pointer-to-array-to-pointer field +0x14, secondary count byte +0x18, and primary count byte +0x19.
- Schema field-table count-pointer 0x94 resolves to field record at table offset 0x94, object field +0x19. Count-pointer 0x78 resolves to table offset 0x78, object field +0x18. This explains the GT-R sample's +0x18=0 and +0x19=6: secondary array empty, primary palette has six paints.
- In the six-paint BNDL sample, +0x10 points to chunk offset 0x1C; six 8-byte entries extend through 0x4B; +0x14 points to 0x4C (the empty secondary array); import table starts at aligned offset 0x50. HI and LO use the same structure and imports.
- For a one-paint simple palette, the statically derived layout is: +0x10 points to 0x1C; one 8-byte reference at +0x1C; +0x14 points immediately after it at +0x24; +0x18=0; +0x19=1. The import table must be re-laid out after the data region with the writer's alignment rules (the sample's six-entry layout aligns the import table to 0x50). Exact one-entry chunk bytes are a serializer implementation detail to be unit-tested and read-back verified; this layout has not been runtime-tested.

### E. Donorless package/resource design — revised
1. addon.json should carry two distinct required values: defaultVehiclePaintResourceId (full 64-bit BNDL ResourceID of the GenesysObject) and defaultVehiclePaintSelectionId (32-bit value from that object at +0x74, used as HSM row+0x70). Keep them separate even though the six GT-R examples have equal low ResourceID DWORD and +0x74.
2. Carry a separate defaultVehiclePaintDisplayTextureId for VehiclePaint+0x70. This is a UI dependency, not the CarSwap selection. Validate the referenced global image resource independently; current evidence supports a shared UI image reference and does not require embedding a duplicate texture in the car BNDL.
3. Addon Maker must create a VehiclePaint GenesysObject (BNDL type_id 0x015; schema import ResourceID 0x0100000000002AA7) and a VehicleColourPalette GenesysObject (BNDL type_id 0x015; schema import ResourceID 0x0100000000002AA0), then rewrite the ADDON VehicleComponent's +0x1C import to the package palette.
4. For the initial donorless/default-only package, use the simple primary palette layout: one primary reference, +0x19=1, +0x18=0. The default livery key is the generated paint object's +0x74, and native initialization uses it as fallback when the current key is invalid.
5. Append the new resource objects and imports to both HI and LO bundles with consistent full ResourceIDs, then reopen each BNDL and validate resource count/table, chunks, schema imports, palette primary/secondary array counts, and that the default paint is an actual member of the new palette.
6. The BND2 serializer already rebuilds entry/import offsets from its resource list and save(verify=True) reopens and checks the output. The current workflow is still resource-preserving and genesys.py has no generic Genesys object/pointer-array writer, so this is a Maker feature gap, not a BNDL-format blocker.
7. VehiclePaint+0x10..+0x60 vectors and +0x78..+0xA1 fields are now partly decoded in section 10.15. The eight floats +0x7C..+0x98 are live render-state parameters but their public names/units remain unknown; PaintColour/Type are enum-typed and their allowed values have not been decoded. V1 therefore remains template-preserving. Copying a paint object and changing only +0x74 makes it package-local but still inherits its source visual/material parameters; do not call this from-scratch or neutral paint authoring.

### F. CarSwap relationship — no high-DWORD in HSM
- Full 64-bit ResourceID low/high DWORDs are used by the BNDL resource map and import resolution. That is how the package's VehicleComponent, palette and paint objects are loaded.
- Separately, sub_747AA0 puts a 32-bit livery selection key into HSM row+0x70. sub_6C2026/event type 3 carries this value as a DWORD through the slot livery context; sub_594560 validates/falls back using VehiclePaint+0x74. Do not reconstruct or append the ResourceID high DWORD to row+0x70.
- This completes the three-way distinction: full BNDL ResourceID (resource lookup), VehiclePaint+0x74 (32-bit livery selection), VehiclePaint+0x70 (UI image reference in the inspected sample).

### G. Current implementation boundary
- NFS13Fix still takes a donor row's 32-bit paint selection key provisionally; the package-owned paint/palette mapping is not implemented.
- Addon Maker still cannot construct and append generic Genesys objects with schema-typed array/import metadata, despite its BND2 writer being able to serialize a larger resource list.
- This work proves the native default-selection mechanism for a simple palette; it does not prove a full standalone paint authoring UI or remove donor use elsewhere in ADDON vehicle identity, physical, model, graphics or handling resources.
- No runtime change or in-game test was performed or is justified while the static schema consumers/material parameter fields and object writer remain researchable.


## 10.15 — 2026-12-29 static reverse: VehiclePaint material fields and Display_Texture consumers

This section extends 10.14 with the exact field schema, the native material loader and the evidence boundary for the swatch image. It does not change runtime code.

### A. Exact PC schema field table

The extracted PC GenesysType resource `0x0100000000002AA7` (HI and LO; chunk0 0x400 bytes) identifies the field types and offsets below. The separate schema-name registry supplies `DirtColour`, `DustColour`, `Display_Texture`, `GameChangerID`, `Name`, `PaintColour`, `Type` and `ExpungeCityscape`.

| Offset | Field/name hash | Type resource | Type/role |
|---|---|---|---|
| +0x10 | DirtColour `0x98E122F0` | `0x0000000028209F12` | 16-byte vector |
| +0x20 | DustColour `0xA64332CE` | `0x0000000028209F12` | 16-byte vector |
| +0x30 | `0x9DA3C1DC` | `0x0000000028209F12` | 16-byte vector; native diffuse |
| +0x40 | `0xAFE77A43` | `0x0000000028209F12` | 16-byte vector; native pearlescent/secondary colour |
| +0x50 | `0x19F88A2D` | `0x0000000028209F12` | 16-byte vector; specular colour |
| +0x60 | `0xDA86606A` | `0x0000000028209F12` | 16-byte vector; second diffuse/flake channel |
| +0x70 | Display_Texture `0xED6F3C90` | `0x00000000B92285F2` | 4-byte UniqueId / image swatch reference |
| +0x74 | GameChangerID `0x655D3F5F` | `0x00000000B92285F2` | 4-byte UniqueId / 32-bit selection key |
| +0x78 | Name `0x4E616D65` | `0x00000000B92285F2` | 4-byte UniqueId; zero in every record in the inspected 443-record inventory |
| +0x7C..+0x98 | eight distinct hashes | `0x00000000530A6D87` | eight 4-byte typed scalar values |
| +0x9C | PaintColour `0x3CA4110C` | `0x01000000000031F6` | 2-byte enum-typed field |
| +0x9E | Type (literal name hash `0x54797065`) | `0x01000000000031F0` | 2-byte enum-typed field |
| +0xA0 | ExpungeCityscape `0xB7CC0017` | `0x000000005246D78C` | 1-byte field; semantics unclassified |
| +0xA1 | `0x6A83DC34` | `0x000000005246D78C` | 1-byte field; name unresolved |

The schema proves `PaintColour` and `Type` are enum-typed fields linked to separate GenesysType resources. Their observed numeric values do not prove enum labels. Do not equate Type=1 with a PBR metalness scalar. The current external 443-record inventory calls 0/1 solid/metallic but marks those labels as unconfirmed.

### B. Native material-state dataflow

`sub_58EDD0` loads the paint object into the vehicle's material state:
- +0x10 (`DirtColour`) and +0x20 (`DustColour`) are copied only when the owning `VehicleComponent+0x93` feature flag is active; otherwise those state vectors are set to zero by the loader.
- +0x30, +0x40, +0x50 and +0x60 are copied into distinct vector slots used by the body-paint state. They are not one shared colour field.
- The eight 32-bit scalar values are copied in reverse offset order into state slots: `+0x7C → state+0xBC`, `+0x80 → state+0xB8`, `+0x84 → state+0xB4`, `+0x88 → state+0xB0`, `+0x8C → state+0xAC`, `+0x90 → state+0xA8`, `+0x94 → state+0xA4`, `+0x98 → state+0xA0`.
- The downstream state update/calculation path consumes those material slots. The current static pass has not proven a one-to-one semantic name/unit for the eight scalar fields or completed the trace from each slot to its final shader constant. The IDA MCP follow-up was unavailable (429) during this pass; do not invent meanings such as roughness, clearcoat weight or metallic amount.
- The swatch UI uses `+0x30` and `+0x60` to compute the main swatch (average, clamp 0..1, ×255) and reads `+0x40` for the pearlescent swatch. Those are UI colour operations; they do not prove that the rendered material shader uses the same average.

### C. Exact six-paint GT-R evidence

The six HI and LO payloads are byte-identical across variants. Their exact float32 values, sRGB conversions and scalar tuples are recorded in Addon Maker `research/VEHICLE_PAINT_CONSTRUCTOR_SPEC.md` sections 3–4. A useful abbreviated view of diffuse `+0x30` is:

| GT-R ResourceID | Derived sRGB | Description indicative (not PaintPack name) | Type | PaintColour |
|---|---:|---|---:|---:|
| `0x0100000000124627` | `(200,204,197)` | argent / blanc cassé | 0 | 1 |
| `0x0100000000124660` | `(147,11,22)` | rouge sombre | 1 | 4 |
| `0x010000000012465F` | `(209,165,41)` | or / jaune | 0 | 6 |
| `0x0100000000163210` | `(6,40,76)` | bleu foncé | 1 | 7 |
| `0x010000000012462A` | `(100,97,102)` | gris | 1 | 2 |
| `0x0100000000124661` | `(56,56,56)` | charbon | 1 | 0 |

These are six distinct records from one vanilla car bundle, not a complete raw cross-vehicle sample. The external 47PADO47 dataset reports 443 records across 93 cars and one shared paint ID (`0x0012462A`) used in a Veyron Super Sport paint pack, but the inspected repository does not include that second car's raw BNDL payload. No exact cross-vehicle vector comparison is claimed here.

### D. Display_Texture — native consumer audit and null-safety boundary

The six GT-R `Display_Texture` values are `0x001B8B5A`, `0x001B8B61`, `0x001B8B59`, `0x001B8B84`, `0x001B8B5B`, `0x001B8B82`. The global import scan resolves each to a BNDL type-0x1 image resource under `UI/IMAGES/STREAMED`.

The PC call paths inspected for the paint selection/render/UI lifecycle do not dereference this field directly:
- paint/component resolution `sub_58B9A0` resolves the selected paint resource and routes it into the render-state loader;
- `sub_58EDD0` reads the paint vectors, scalars and enum fields but does not read `+0x70`;
- palette membership/default `sub_584EA0` / `sub_594560` use the paint `+0x74` selection key and the palette arrays;
- customization selection/name getters use `+0x74` (`GameChangerID`) and `+0x78` (`Name`);
- swatch colour getters use `+0x30`, `+0x60` and `+0x40` rather than `Display_Texture`.

No direct native consumer of `VehiclePaint+0x70` was demonstrated in these routes. This is **not** proof that every Scaleform/FNG/UI framework path accepts null, nor that no untraced image-list consumer exists elsewhere in the executable. Every vanilla sample uses a valid non-zero global image key.

**Decision v1:** require `Display_Texture != 0` and validate that the ID resolves to an existing global UI image resource under `UI/IMAGES/STREAMED`. Keep it as an external/shared game reference. Current evidence gives no reason to copy the image resource into the vehicle BNDL; the field is an ID reference, while the car bundle contains the paint object. A future zero/null option requires a full xref/consumer proof or a specific schema/runtime null contract.

### E. Consequence for the Addon Maker constructor

The first safe constructor is **template-preserving**, not from-scratch material authoring:
1. Clone a verified vanilla `VehiclePaint` object (candidate seed `0x0100000000124627`, silver/white-ish diffuse, nonzero `Display_Texture`).
2. Allocate a new full 64-bit BNDL ResourceID and a distinct 32-bit `GameChangerID` at `+0x74`; do not assume the GameChangerID must equal ResourceID.low32 even though the six GT-R samples do.
3. Keep `Display_Texture` nonzero and globally resolvable. Preserve `Name+0x78` and every unclassified scalar/enum/byte/vector byte unless a future field-level writer proves its semantics.
4. Add a package-owned `VehicleColourPalette` with one primary paint handle and empty secondary ColourGroup list, then rewire `VehicleComponent+0x1C` in both HI and LO.
5. Unit-test schema offsets, field types, import handles, BNDL entry metadata, HI/LO identity and `Bundle.save(verify=True)` read-back before any runtime integration.

The candidate silver seed is a **known vanilla template**, not a proven neutral PBR material. A material neutral-from-scratch and editable metallic/clearcoat/roughness controls remain unresolved.


## 10.16 — 2026-12-29 static reverse: resource handler vtable, chunk alignment and nested import fixups

This section follows the BNDL `type_id` descriptor into the resource-record lifecycle. It is static PC disassembly only; no runtime behavior or code was changed.

### A. `record+0x38` is a resource-type handler interface

- `sub_ACFE80` (`0x00ACFE80`) loops attached contexts, filters resource-record state byte `2`, reads the handler pointer at `record+0x38`, and checks `handler+0x24 == 1`.
- If enabled, it calls handler vtable slot `+0x1C` with the first chunk buffer at `record+0x28` and one additional argument passed by its caller. The only direct callsite to this dispatcher in the scanned `.text` is `0x0086CFB9`, inside the function at `0x0086CF80`.
- Cleanup paths call the same handler vtable slot `+0x18` with `record+0x28`. Directly observed in `sub_AD2710` (`0x00AD2710`), `sub_AD0E50` (`0x00AD0E50`) and other context teardown code.
- Therefore the descriptor chosen by BNDL `type_id` is not merely descriptive metadata: it is a polymorphic type-specific handler interface. Slot `+0x1C` is the processing/dispatch method; slot `+0x18` is the cleanup/release method. The method names and concrete handler classes remain unknown.

### B. `record+0x18` is an allocation alignment/quantum parameter

- The parser's special `sub_ACFDE0(0x20)` result contributes its member `+0x28` to parser input `+0x18`, which is copied into resource record `+0x18` by `sub_AD27F0`.
- During resource-record registration, `sub_AD27F0` calls `sub_AD2650` (`0x00AD2650`) with the newly constructed record. `sub_AD2650` processes four chunk buffers with sizes stored in record `+0x08/+0x0C/+0x10/+0x14`.
- For each nonzero chunk, `sub_AD2650` calls `sub_AD1AC0` (`0x00AD1AC0`) and passes record `+0x18` as that allocator's third argument.
- At the start of `sub_AD1AC0`, that argument is used in `(requestedSize + alignment - 1) & ~(alignment - 1)` before the allocation path is selected. This is strong evidence that record `+0x18` supplies the chunk-buffer alignment or allocation granularity. Its exact Genesys field name and supported values are not yet proven; the allocator has a distinct branch for values `<= 0x10`.

### C. Nested import materialization

- `sub_AD2AC0` (`0x00AD2AC0`) iterates attached contexts and resource records whose state flag has bit `2` set. Per-context import counts are read from `context+0x160[index]`.
- For each record, the import table begins at `record+0x28 + record+0x3C` (chunk-data buffer plus the BNDL `import_offset` copied into record `+0x3C`). Each serialized import entry is 16 bytes: ResourceID low/high at `+0x00/+0x04`, `raw_offset` at `+0x08`.
- Each child is resolved by calling `sub_AD0FD0` with the import's full ResourceID low/high pair. If `raw_offset` has its high bit set, the routine patches an 8-byte handle slot in the parent chunk buffer; otherwise it writes the child's chunk-data pointer (`childRecord+0x28`) into a 4-byte pointer slot.
- This proves that the resource manager materializes BNDL dependency edges as child ResourceID lookups and pointer/handle fixups. Section 10.17 establishes that the child lookup is manager-wide (primary map then attached contexts), not restricted to the parent context.

### D. Next static question

Identify how the BNDL `type_id`→handler table is populated, then map handler vtable implementations for the essential resource types (GenesysObject, Model, ConvexHull, VehicleSound). At the same time, prove whether `sub_AD2AC0` child lookup is restricted by the parent context or uses a manager-wide search across all attached contexts. This determines whether the native manager can safely isolate two autonomous ADDON package graphs without cross-contamination.


## 10.17 — 2026-12-29 static correction: child imports resolve manager-wide, registry pointer is global

### A. No parent-context restriction in child lookup

- `sub_AD2AC0` (`0x00AD2AC0`) materializes each parent record's import table by calling `sub_AD0FD0` with the resource-manager object and the import's full ResourceID low/high pair. The call does not supply the parent's resource context as an input constraint.
- `sub_AD0FD0` (`0x00AD0FD0`, RVA `0x006D0FD0`) first searches the manager's primary ResourceID map at `manager+0x198`. If it misses, it loops the entire attached-context list: count at `manager+0x16C`, context pointers at `manager+0x170 + index*4`, each context's ResourceID map at `context+0x198`, and records at `context+0x140 + index*0x48`.
- On a match, it returns the record pointer and writes the selected context through an output pointer. That output reports the context that matched; it does not restrict the lookup to the parent.
- **Conclusion:** the native import materializer is manager-wide. It can resolve an import from the primary map or any attached context. If two package-owned graphs publish the same full 64-bit ResourceID, the first matching context may satisfy the child's lookup. This is a credible cross-package aliasing risk; this static pass did not demonstrate an actual collision.
- **Donorless rule:** full package-owned ResourceIDs must be unique across all simultaneously installed/attached packages, not just unique inside each HI/LO pair, unless NFS13Fix adds an explicit package/context-aware child resolver. Game-global shared resources remain allowed only as deliberate shared dependencies.

### B. Global descriptor / identity registry pointer

- `sub_ADEB10` loads the registry object from `loader+0x4C` for the BNDL `type_id`→handler lookup (`sub_ACFDE0`).
- `sub_ADF170` direct callsite `0x00ADF1EB` passes the same `loader+0x4C` object into `sub_AD67C0`, which reads/updates 64-bit sequence state at object `+0x18/+0x1C` and `+0x28/+0x2C`. This object therefore combines the descriptor-table lookup and a 64-bit sequence allocator; its exact class name is not proven.
- Constructor/setup `sub_410820` (`0x00410820`), called by `sub_40F310` at `0x0040F38E`, writes the shared address `0x00F90D60` into the constructed object's `+0x4C`. That global pointer is subsequently read by the resource parsing path through `loader+0x4C`.
- The `.text`-only dump does not contain the global table at `0x00F90D60`, so its entry contents and actual per-type handler vtables cannot be enumerated from that file.
- A complete unpacked executable dump `NFS13_dump.exe` exists in `treizederfer-web/dumps-and-other-files` (blob SHA `730eb908cb730cde52ae6d102c2240b1e38d66b9`, 14,529,536 bytes). This is the next static source to inspect at `0x00F90D60`.

### C. Next static action

Open the archived full `NFS13_dump.exe` in IDA, inspect global registry `0x00F90D60`, identify the `type_id`→handler entries, and trace vtable slot `+0x1C` for GenesysObject (`0x015`), Model (`0x051`), ConvexHull (`0x303`) and VehicleSound (`0x207`). Do not add runtime hooks or in-game tests. Before runtime changes, make the package ID allocator enforce full ResourceID uniqueness across all installed package-owned graphs (or design an explicitly context-aware child lookup).


## 2026-12-29 — ADDON donorless cold-start continuity and ResourceID isolation

For the current donorless work, `contexte/START_HERE_NFS13_DONORLESS.md` is the mandatory cold-start entry and must be updated first on `main` after every static discovery, code/spec change or meaningful validation. Before an agent concludes, it must update the referenced handoffs/audits/specs and refresh their blob SHAs in START HERE so another agent can resume without prior chat context. Static reverse first: no diagnostic hooks, runtime changes or intermediate in-game tests while static questions remain open.

The native nested BNDL import lookup is manager-wide: `sub_AD2AC0` calls `sub_AD0FD0` with the child's full ResourceID; `sub_AD0FD0` searches the primary map and then every attached context without a parent-context constraint. Consequently, every package-owned resource must receive a deterministic full 64-bit ResourceID unique across all concurrently attached ADDON packages and non-colliding with active game/shared IDs. Game-shared references retain their existing IDs. See the Addon Maker `research/GENERIC_PACKAGE_CONTRACT_DESIGN.md` cross-package ResourceID rule; this is a design requirement, not an implemented allocator.

Registry reverse correction: the full `NFS13_dump.exe` PE32/i386 dump (base `0x00400000`, blob `730eb908cb730cde52ae6d102c2240b1e38d66b9`) confirms the instruction at `0x00410820` writes `0x00F90D60` to `[esi+0x4C]`. But PE mapping places VA `0x00F90D60` in `.rdata` at file offset `0x00B90160`, where the bytes begin UTF-16 `spike strip deploy`. Although `sub_ADEB10` reads `[esi+0x4C]`, the parser object's identity has not been tied to the object initialized by `sub_410820`. The previous claimed registry pointer crosswalk is unresolved; no BNDL type_id→handler table or vtables have been certified. Trace `sub_ADEB10` callers and its `esi` constructor/+0x4C producer before enumerating handlers. No runtime instrumentation or test was performed.


## 2026-12-29 — Donorless registry reverse: latest static handoff

Read the latest [START HERE — NFS13Fix Plus / ADDON donorless](START_HERE_NFS13_DONORLESS.md) on `main` first; it is the mandatory cold-start authority. The direct call to `sub_ADEB10` is at `0x00ADF22F` inside `sub_ADF170`; `sub_ADF170` reads its current object's `+0x4C`. Its function address appears in the method/state pointer table at `0x00F98F64), which `sub_424B20` installs at object `+0x68` (and installs `0x00F98F6C` at `+0x188`). This table is not the BNDL type registry. The old candidate `0x00F90D60` maps to UTF-16 `spike strip deploy` in the full PE dump and is not accepted as that registry. Actual `type_id→handler` entries remain unknown; next trace the `sub_ADF170` subobject and producer of `[esi+0x4C]`. See the current START HERE and the refreshed resource lookup audit for offsets/evidence. No hooks/runtime tests.

---

## Normalisation des symboles CarSwap / VehiclePaint dans l'IDB (29 décembre 2026)

Les noms normalisés de toutes les fonctions et globals CarSwap/VehiclePaint sont consignés dans le [registre IDA Chameleon](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/IDA_SYMBOL_RENAME_REGISTER_2026-12-29.md). Les principales correspondances sont :

- `sub_584EA0` (`0x00584EA0`) → `VehiclePaint_ValidateSelectionKey_584EA0` ; `sub_58EDD0` (`0x0058EDD0`) → `VehiclePaint_LoadMaterialState_58EDD0` ; `sub_58B9A0` (`0x0058B9A0`) → `VehiclePaint_ResolveSelectedPaint_58B9A0`.
- `sub_73B440` (`0x0073B440`) → `CarSwap_InitializeCandidateRow_73B440` ; `sub_747AA0` (`0x00747AA0`) → `CarSwap_RebuildCandidateTable_747AA0` ; `sub_73B7D0` (`0x0073B7D0`) → `CarSwap_SetTargetVehicleId_73B7D0`.
- `sub_7615F0` (`0x007615F0`) → `CarSwap_HandleTargetEvent_7615F0` ; `sub_761D70` (`0x00761D70`) → `CarSwap_HandleSelectedCandidate_761D70` ; `sub_758F00` (`0x00758F00`) → `CarSwap_DispatchSelectedCandidateContext_758F00`.
- `sub_75D590` (`0x0075D590`) → `CarSwap_BeginTransition_75D590`; `sub_73B520` (`0x0073B520`) → `CarSwap_ValidateCandidateTargetKey_73B520`.

Attention : les anciens labels documentaires `sub_594560`, `sub_761C20` et `sub_761F40` sont des adresses intérieures et non des frontières de fonction dans l'IDB courant ; commentaires IDA ajoutés. Ne pas les utiliser comme nom de fonction autonome.


## Normalisation IDA — compléments CarSwap / HSM (29 décembre 2026)

Le registre central [IDA_SYMBOL_RENAME_REGISTER_2026-12-29.md](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/IDA_SYMBOL_RENAME_REGISTER_2026-12-29.md) couvre maintenant les fonctions lifecycle candidats qui étaient encore désignées par leurs noms sub_ :

- `sub_75D290` (`0x0075D290`) → `CarSwap_UpdateCandidateStateAndEligibility_75D290`.
- `sub_758B00` (`0x00758B00`) → `CarSwap_ResetCandidateById_758B00` ; `sub_63D410` (`0x0063D410`) → `HSM_ResetIndexedStateSlot_63D410`.
- `sub_8188E0` (`0x008188E0`) → `CarSwap_DispatchStateEventByHashedName_8188E0`.
- `sub_66F950`, `sub_76A480`, `sub_84CF70`, `sub_844660` portent désormais des noms décrivant explicitement la taille/type des records qu'ils ajoutent aux files.

Ne pas surinterpréter `EntityTable_ReadOpaqueField164_83BED0` : seul le read à l'offset `+0x164` est certain ; le sens du champ reste ouvert. Aucun changement de code runtime.

### IDA — correction du symbole VehicleAvailability thunk (29 décembre 2026)

L'ancien label `sub_68F190` à `0x0068F190` a été remplacé dans l'IDB par `VehicleAvailability_Check_Thunk_68F190`. Contrôle IDA : fonction de 5 octets, instruction `jmp 0x61A3DDB0`, la cible est externe au dump capturé. Les usages décrits ici passent par ce thunk ; le corps de la fonction cible n'est pas analysé localement.
