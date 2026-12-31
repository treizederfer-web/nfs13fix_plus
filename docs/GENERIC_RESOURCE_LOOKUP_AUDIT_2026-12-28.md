# Generic Resource Lookup Audit — 2026-12-28

> **Current-state note — 31 December 2026:** this file preserves the chronological source audit, including historical hypotheses later superseded. For current donorless state and handoffs, read [START HERE](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/START_HERE_NFS13_DONORLESS.md) first. Queue2's second argument named `resourceType` is ResourceID.high32, not BNDL `type_id`. The IDB entry at RVA `0x006D0FD0` is a five-byte JMP to external target `0x61A43F30), outside the captured PE. NFS13Fix Plus hooks this entry and calls its original trampoline before any donor retry; this source fact does not expose the external resolver body. `AD2AC0` supplies its importing context in ECX, but the external body's search scope is not established. The adjacent local code at `AD0FD5` resembles an owner-index then fallback traversal, but it has no IDA function boundary/xrefs and is not reached by fall-through from the unconditional JMP. The separate `ACF810` candidate is also unreferenced. The 25-group/44-edge fallback graph is proven and is actively consumed by shader initialization `AD3AD0` (Shaders ContextId 20); this does not prove Queue2 consumes it. The ResourceTable context selector is now resolved: row byte `+0x43` (stream) indexes the current bundle descriptor DWORD table at `+0x0C`, and the selected ordinal is passed to `ACFDD0`. The mapping table producer and actual values per bundle request remain unknown. Queue3 `ADF170` also consumes each mapping entry and gates deferred processing on context `+0x204` (config row `+0x33`) plus four result-block status DWORDs equal to 2/3; it sends a 0x28-byte opcode-0x0E request through external thunk `AD7CE0` (`0x61A45C70`). The external body and status semantics remain opaque. Sections 1–6, 15–21 and §22 retain dated historical claims; the 31-12-2026 corrections at the end of this file and in the current START HERE supersede manager-wide/active-Queue2 claims. HSM `+0x70` remains identified as `VehiclePaint+0x74` selection GameChangerID, not a generic spawn parameter.

**Scope:** source-level audit of the current NFS13Fix Plus main branch. This is not yet a runtime trace of every resource family and must not be read as proof that the full package resolver exists.

## 1. Executive conclusion

The current ADDON implementation already has several useful pieces:
- multiple manifests are discovered under immediate subfolders of mods/ at startup;
- ADDON VehicleList entries can be found through the native vehicle index;
- EasyDrive obtains the ADDON's own resource key from its VehicleList row and resolves a resource pair;
- the resource request hook receives a vehicle ID and slot, and tracks ADDON pair addresses for up to 16 slots;
- the native resource manager already processes root and nested resource lookups.

However, current functionality is not donorless:
- the parser requires donorVehicleId;
- VehicleList/ManufacturerList registration derives data by copying/reading donor records;
- the current CarSwap candidate builder searches the donor's native candidate row for a spawn parameter;
- queue-2 key lookup retries failed ADDON root lookups against donor keys, including audio-derived donor keys;
- some Solo/EasyDrive/metadata helper paths still use donor identity;
- handling key recognition uses vehicleId + 23, a profile-specific observation.

The BNDL type_id→handler-descriptor registry is now statically resolved in §23. The next static target is the remaining vtable-slot consumers and the payload/fixup contracts for Model, ConvexHull and VehicleSound; this is not yet a complete generic Resource Resolver.

## 2. Source inventory and code facts

Audited source: `src/vehiclelist_addon.cpp` (15,501 lines), `src/addon_config.cpp` (687 lines), `src/addon_config.h`.

### 2.1 Manifest discovery and parser

| Area | Current source behavior | Implication |
|---|---|---|
| Folder discovery | `addon_config.cpp` scans immediate child directories under mods/ and looks for addon.json (LoadFromMods, around lines 553–617). | Multi-folder discovery already exists and should be retained. |
| Schema | ParseDefinition accepts only schemaVersion 1 (around 401–403). | No v2 parser exists. |
| Required identity | vehicleId, donorVehicleId and manufacturerId are required; model is also required (around 407–418). | Current ADDON cannot be declared donorless. |
| Limits | kMaximumAddonDefinitions=256; kMaximumJsonBytes=1 MiB (lines 24–25). | Parser limits are current implementation choices, not proven engine limits. |

### 2.2 Native VehicleList and ManufacturerList registration

Relevant functions: ValidateExistingLayout (around 832–940) and the ADDON row allocation/publication path (around 1397–1605).

Verified behavior:
- The code validates VehicleList entry count and manufacturer array count against kMaxMappings=1024 and kMaxManufacturers=1024 (lines 32–33, 849–855).
- VehicleList entries are 0x70-byte rows.
- ValidateExistingLayout insists that each configured donor exists as a playable native VehicleList entry (around 893–915).
- ADDON rows are copied byte-for-byte from that donor row, then the code rewrites selected fields including VehicleId, livery, display StringIds and ManufacturerId (around 1458–1490).
- Custom ManufacturerList records are seeded using the donor vehicle's manufacturer to obtain the region ID (around 1495–1530).
- This means donorVehicleId is currently a source of native row defaults and manufacturer-region data, not merely a fallback field in addon.json.

Open questions:
- Which copied fields are genuinely required by the game, which are vehicle-specific and which can be set using documented neutral/default values?
- Can all optional properties be populated directly from package metadata or an existing native manufacturer record?
- What are the actual native array/allocator limits and pointer lifetimes beyond the current code constants?

Do not replace the donor row with a zeroed row until every field's semantics and native invariants are established.

### 2.3 Metadata and Solo config paths

| Source | Current behavior | Classification |
|---|---|---|
| HookedVehicleMetadataPropertyQuery (around 4041–4054) | For an ADDON vehicle, forwards the metadata property query to definition->donorVehicleId. | Direct donor-derived metadata. Property indices and consumers still need classification. |
| HookedSoloManufacturerConfigLookup (around 4196–4212) | If the ADDON lookup fails and g_enableAddonNOnlineFallback is enabled, retries with the donor ID. | Optional gated fallback; default flag is initialized false in current source. Must not become a hidden v2 dependency. |
| IsAddonSoloLookupId / filters (around 4100 onward) | Recognises both ADDON IDs and configured donor IDs in selected list/filter paths. | Donor is still part of candidate discovery/eligibility logic. |

### 2.4 EasyDrive resource pair path — partly donor-independent already

HookedEasyDriveSoloPopulate (around 5860–6010) is important because it distinguishes a useful existing path from a donor dependency:

- For each ADDON, it finds the ADDON's own VehicleList entry by definition.vehicleId.
- It reads the resource key from that ADDON entry at +0x2C.
- It calls the native resource-pair resolver for that ADDON key.
- It passes the resulting pair and ADDON entry to AppendEasyDriveAddonVehicle and then adds the direct no-spot SWAP CAR child.
- The same wrapper also looks up PrimaryAddonDonorVehicleId and resolves donorPair, but those values are held for a one-off diagnostics snapshot/log. They are not passed into AppendEasyDriveAddonVehicle in the current body.

Conclusion: retain and generalize the ADDON-owned pair resolution. Do not mistake every diagnostic donor read in this wrapper for the live EasyDrive resource path.

This still does not prove all EasyDrive/CarSwap operations are donor-independent; the candidate build below has a separate donor input.

### 2.5 CarSwap candidate construction — real remaining donor dependency

AppendAddonCarSwapCandidate (around 6470–6635) currently:
- appends ADDON candidates to a native candidate table with 160-byte rows;
- validates a finite candidate table bound: nativeCandidateBase < 239 and candidateCount + addonDefinitionCount <= 240;
- for each ADDON, scans native candidate rows to find vehicleId == definition.donorVehicleId;
- reads that donor row's spawnParameter at +0x70;
- passes the donor-derived spawnParameter into the native candidate builder (sub_73B440) to create the ADDON candidate row.

This is not just a log. The donor candidate is a functional prerequisite for ADDON CarSwap candidate creation.

Next investigation:
- determine the semantic meaning of spawnParameter and whether it is generic spawn-context data, model-specific data or a required game lookup key;
- inspect the native builder's output for multiple vanilla cars and ADDON candidates;
- find a safe package-owned or neutral generation route;
- verify the 240-row limit and how the table interacts with pre-existing native candidates.

Do not simply pass zero or copy another vehicle's value without a contract and in-game validation.

### 2.6 Resource request context and nested lookup lifecycle

Current hooks of interest:

| Function / location | Observed inputs and behavior | What this proves / does not prove |
|---|---|---|
| HookedVehicleResourceRequest (around 8068) | Receives vehicleId, slot, arg5 and resourceManager; for an ADDON vehicle, records the address of the slot pair at self + 0x428 + slot*8; then calls native function. | A root request has explicit vehicle ID and slot context. This is a potential attachment point for package identity. It does not yet expose a full resource mapping. |
| HookedVehicleContextBatchUpdate (around 8085 onward) | Tracks up to 16 context slots; checks the required pair at self + 0x4A8 + slot*8 and defers the update if the resource object is absent. | The game has a slot-based asynchronous context lifecycle. Resolver state must follow slot ownership and handle retries/lifetime. |
| HookedVehicleResourceRecordInsert (around 9868–10000) | Observes the 32-bit resourceKey/type and inserts records into manager tables. Diagnostic tracking records Handling when key is recognized as vehicleId+23, and Physical when key equals the ADDON vehicle ID with type 0x01000002. Current captured-record globals are gated to LastAddonVehicleId(). | The game resource record has runtime key and type fields distinct from the 64-bit BNDL ResourceID. Current last-ADDON logic is diagnostic and not a general package registry. |
| HookedVehicleResourceRecordResolve (around 11864–11955) | Calls the native resolver. During selected ADDON Handling/Physical records, sets a thread-local parent-record pointer around the native call and restores it afterwards. | Parent/child request correlation is possible. Current instrumentation is only for the last ADDON's known roots, not a generic per-package context map. |
| HookedVehicleResourceQueue2KeyLookup (around 10244–10500) | Receives 32-bit key and resourceType; calls native lookup first. If it succeeds, returns it. If key is a tracked Handling key, records it for diagnostics. If a parent record is being resolved, child lookups are tagged as Handling/Physical child keys. If root lookup misses, it may retry with donor vehicle ID or donor-derived sound key. | This is the main known donor resource alias path. The key passed by the runtime is not proven to equal ResourceID.low32. |
| HookedVehicleBundleLoadRequest (around 10500 onward) | Receives vehicleId and highDetail (HI/LO) and calls the native request. | Confirms a vehicle-level bundle request boundary and variant input; no proof yet of catalog resolution for every resource inside it. |

### 2.7 Current donor key mappings

Helpers near the top of vehiclelist_addon.cpp:
- VehicleResourceNameKey(vehicleId, suffix) computes a 32-bit CRC-based resource name key.
- VehicleSoundKey and CompetitorSoundKey derive resource keys from vehicle IDs and fixed suffixes.
- FindAddonHandlingResourceDefinition maps a 32-bit key to a definition when key == vehicleId + 23.

The key families have different meanings. The resolver must not use a single numeric rule for vehicle ID, handling resource, vehicle sound or competitor sound.

### 2.8 Exact donor retry in queue-2 lookup

In HookedVehicleResourceQueue2KeyLookup:
1. Native lookup is attempted with (key, resourceType).
2. If it succeeds, the native record is returned unchanged.
3. If it misses and key itself is the ADDON VehicleId, the retry key becomes donorVehicleId.
4. If ResourceID.high32 is 0 and the key matches an ADDON vehicle-sound or competitor-sound name key, a new key is computed from donorVehicleId.
5. The native lookup is called again with the donor key and the same manager/context arguments.

This is the clearest resource-loading behavior that must disappear for a truly standalone package. For v2 packages, a missing package-owned key should produce a deterministic package error/diagnostic, not a donor retry.

## 3. What we know about the current request context

Established:
- Vehicle-level requests expose the vehicle ID and one of 16 slots.
- Native context update later checks a pair associated with the same slot.
- During a selected parent ResourceRecordResolve call, the thread-local parent record allows nested Queue2 lookups to be identified as children of Handling or Physical.
- Queue2 itself receives a 32-bit key plus 32-bit resourceType.
- BNDL Resource entries expose 64-bit ResourceID, type_id and stream in the Addon Maker reader.

Not established yet:
- whether a child Queue2 key is a low32 GCID, a CRC/name hash, a table symbol, or another manager-local identity;
- how a resource record's key/type maps back to one or more HI/LO BNDL entries;
- whether the same request key can be valid in multiple streams or variants;
- how child context should be recovered when a request occurs outside the tracked parent-resolve scope;
- how audio, camera, upgrade, collision, model/material/texture and other resources enter the same or different lookup APIs;
- the exact game ownership/lifetime constraints for the resource pair and manager records.

## 4. Resource-resolution mapping table — initial evidence

| Resource family | Runtime trigger observed | Current package relation | Donor behavior | Next proof needed |
|---|---|---|---|---|
| Vehicle root / bundle | VehicleResourceRequest(vehicleId, slot, manager), BundleLoadRequest(vehicleId, HI/LO) | ADDON VehicleId and row key +0x2C | ADDON bundle request is passed to native game; other root lookup can retry donor key | Map row key and bundle name to HI/LO BNDL resources |
| HandlingBehaviour | Queue2 key recognized by vehicleId+23; parent record tracked | Current profile-specific ID rule | On failed direct request, queue2 can retry donorVehicleId for a root ADDON lookup | Trace key production across two structurally different vehicles; map exact resource type, GCID and BNDL record |
| RaceCarPhysicalDefinition | Queue2 root key equals vehicle ID with resourceType 0x01000002 in diagnostic capture | ADDON root key + type | Root key miss can retry donor vehicle ID | Validate key/type semantics across vehicles and nested collision resources |
| Nested physical/handling children | Queue2 called while thread-local parent record is set | Only parent record correlation for last ADDON currently | Child lookup is traced; no general package ownership mapping established | Correlate each child key/type with import offset and typed BNDL target |
| Vehicle sound | resourceType 0 plus VehicleSoundKey(vehicleId) | CRC-style name key derived from vehicle ID | Failed lookup retries VehicleSoundKey(donorVehicleId) | Determine required sound resource set, optionality and native path |
| Competitor sound | resourceType 0 plus CompetitorSoundKey(vehicleId) | CRC-style name key | Failed lookup retries donor competitor-sound key | Same as vehicle sound; determine whether optional/global |
| EasyDrive model display | Native manufacturer/model rows; ADDON row can resolve its own resource pair | Own ADDON VehicleList row and resource key | DonorPair is also sampled for diagnostics; separate CarSwap candidate requires donor spawnParameter | Validate all EasyDrive actions from own package and remove donor candidate template |
| Generic metadata property | VehicleMetadataPropertyQuery(vehicleId, propertyIndex) | ADDON definition found | Forwards property query to donor ID | Enumerate property indexes/callers; replace with package metadata or documented default |
| Solo config | SoloManufacturerConfigLookup(vehicleId, configIndex) | ADDON config first | Optional fallback to donor if feature flag enabled | Identify config index 0 semantics and all callers |
| Native CarSwap candidate | AppendAddonCarSwapCandidate; native candidate row selected by donor ID | ADDON candidate row is built via native sub_73B440 | Required spawnParameter is read from donor native candidate at +0x70 | Decode spawnParameter semantics, build package-independent candidate template and verify finite table bound |

The table is deliberately explicit about unknowns. Do not claim a fully mapped resource resolver until every mandatory family has evidence.

## 5. Engineering consequences

1. Preserve the existing ADDON-owned EasyDrive resource-pair path; make it one consumer of the future Package Registry.
2. Remove CarSwap's donor-candidate dependency only after decoding the spawn parameter and native builder contract.
3. Replace all direct donor metadata/property/config routing with package metadata and verified neutral values.
4. Build per-request/package context tracking that is keyed by vehicle/package and resource-manager slot, survives nested lookups, supports concurrent ADDONs and handles asynchronous request lifetimes.
5. Create a diagnostic mode that logs intended resolution as (package, lookup domain, key, type, variant, stream, ResourceID, ownership) before changing any lookup result.
6. Only then route package-owned resources to their own records and remove donor retries.
7. Keep package-global resource references explicit and separately validated.

## 6. Next audit targets

The following are highest priority:
- callsites that produce VehicleResourceRequest and assign its slot;
- complete VehicleContextBatchUpdate and context-pair lifetime;
- native Queue2 and descriptor/record lookup internals, including how key/type become a record;
- vehicle, handling, physical, sound and competitor sound BNDL imports and record identities;
- CarSwap native builder sub_73B440 inputs/outputs across multiple native candidates;
- EasyDrive candidate and jackspot child behavior;
- all calls to VehicleMetadataPropertyQuery and SoloManufacturerConfigLookup for property/config indexes.

Expected deliverable before implementation: a proven crosswalk from native lookup to BNDL record, with at least two vehicle layouts and no assumed ID deltas.


## 7. CarSwap spawnParameter remains a separate donor dependency

A further source/log pass distinguishes the EasyDrive resource-pair path from CarSwap candidate construction.

### Verified current source path

In AppendAddonCarSwapCandidate:
1. The native HSM candidate table is read as 160-byte rows, with the current bound of 240 total rows.
2. For each ADDON, the code scans the native candidate rows for row vehicleId at +0x64 equal to definition.donorVehicleId.
3. It reads that donor row's DWORD at +0x70 into spawnParameter.
4. It calls sub_73B440 at RVA 0x0033B440 with:
   - destination row;
   - initialVehicleId = 0;
   - spawnParameter = donor row +0x70;
   - selectionKey = ADDON vehicleId;
   - noSpotKey = 0;
   - reservedKey = 0;
   - two transform pointers.
5. The returned row is checked for key/vehicle/spatial/spawn/transform/state invariants. In particular, output +0x70 must equal the donor-derived input value; transform mode +0x74 must equal 0xFFFFFFFF; state +0x78 must be zero.

This is a functional donor dependency and is distinct from HookedEasyDriveSoloPopulate, which in the previously audited path resolves the ADDON's own VehicleList resource pair.

### Current runtime log evidence

The published NFS13Fix.log blob SHA is `3ab91643ed74ec96ee055d411f0b81fec5ba41b3` (235 lines in the retrieved snapshot).

The log records two ADDON definitions, both configured with donorVehicleId 435169. For both candidate rows:
- native candidate base = 183;
- ADDON candidate indices = 184 and 185;
- logged spawn parameter = 0x00124627;
- the second candidate-table rebuild repeats the same value.

This proves only that the currently tested donor row supplies 0x00124627 to the ADDON candidate constructor. It does **not** establish the semantic meaning of that field or whether a neutral/package-owned value can replace it.

### Diagnostic gap / next proof

The source contained HookedCarSwapCandidateBuild for sub_73B440, but the original installer was nested inside kEnableCarSwapDetailedTracing=false. The retrieved log therefore had no candidate-row-build hook installation line or [addon][carswap-candidate-build] records, and it did not establish the constructor arguments independently. This gating has now been corrected with the isolated CarSwapCandidateBuildTrace setting described in section 9.

The IDA Pro MCP health/analysis endpoint returned HTTP 429 during this pass. No decompilation-based semantic claim about spawnParameter is made.

Next:
1. Run the new isolated trace for a short capture with Log=1, AddonDiagnostics=0 and CarSwapCandidateBuildTrace=1.
2. Confirm the targeted hook installation line, then collect the first 32 general calls plus the 32 ADDON-keyed calls from sub_73B440.
3. Compare native candidate inputs/outputs with the ADDON call; identify the producer and consumer of candidate +0x70 and determine whether it is a spawn descriptor, vehicle class/lookup key or another native parameter.
4. Only then replace the donor lookup with a documented package-owned/default value and validate CarSwap on at least two structurally different ADDONs.

Do not pass zero, invent a value, or borrow a value from an arbitrary vanilla vehicle as a workaround.


## 8. BNDL type labels available to the companion Maker graph inspector

Addon Maker now has a reference type-name table in `src/nfs13_addon_maker/resource_types.py` (derived from BNDLExplorer revision `9e2ed011d9497adc417c203798304d2c0fa34e5b`). It labels types such as Model (0x051), PolygonSoupList (0x060), AnimationList (0x0B0), Skeleton (0x0B2), Animation (0x0B3), VehicleGraphicsSpec (0x106) and ConvexHull (0x303). BNDLExplorer documents its names as PS3-prototype debug labels; they help triage the PC graph but do not prove PC payload layout or ownership.

This is useful for categorizing a v3 report, but runtime key routing is still unresolved: Queue2 key/type does not yet have a proven mapping to the package's complete ResourceID, stream and HI/LO context. Do not feed display names directly into the runtime resolver as semantic types until PC behavior is validated.


## 9. Isolated CarSwap candidate-constructor trace — implemented

The existing `HookedCarSwapCandidateBuild` wrapper around `sub_73B440` was previously installed only inside `kEnableCarSwapDetailedTracing`, which is false by default. It therefore could not be enabled without opting into the broader detailed CarSwap trace group.

NFS13Fix Plus now has a dedicated INI setting:
- `CarSwapCandidateBuildTrace=0` by default;
- requires `Log=1`;
- independent of `AddonDiagnostics`, full HSM state tracing and Jack Spot diagnostics;
- installation is guarded by the existing function signature scan for `sub_73B440`.

When enabled, the wrapper reports the five scalar arguments, caller address, resulting candidate-row key/vehicle/spatial/spawn/transform/state fields and transform words. Sampling is bounded to the first 32 calls overall **plus** the first 32 calls whose selection key is a configured ADDON VehicleId. This is necessary because the game may build many native candidate rows before it builds the ADDON row. The filter uses the `selectionKey` argument (`a4` in the wrapper), which matches the current ADDON call contract.

Configuration:
~~~ini
[Fix]
Log=1
AddonDiagnostics=0
CarSwapCandidateBuildTrace=1
~~~

Disable it again after the short capture by setting `CarSwapCandidateBuildTrace=0`. Do not enable `AddonDiagnostics=1` for this test.

Implementation commits:
- Isolated trace setting and installer: `6302e499087888c77143781bc3157ce0f65c13d8`.
- ADDON-targeted sample budget: `bc9e10fc4c7f0a487c57081ba3f422a3f2d5c42b`.

The trace does not alter constructor arguments or the candidate row. It is intended to establish whether `spawnParameter` varies between native vehicles and which value is passed specifically when selectionKey is an ADDON VehicleId. The semantic meaning of `+0x70` remains unresolved until the trace is captured and the native consumers are reverse-engineered.


## 10. CarSwap trace implementation and Windows x86 build verification

The isolated trace is now implemented and compiled.
- INI setting: CarSwapCandidateBuildTrace=0 by default; requires Log=1.
- It is independent of AddonDiagnostics, full HSM state tracing and Jack Spot diagnostics.
- The hook reports the five scalar sub_73B440 arguments, caller, candidate row fields and transform words.
- Sampling includes the first 32 calls overall plus the first 32 calls whose selection key is a configured ADDON VehicleId, so the trace cannot miss the ADDON row merely because many native candidates were built earlier.

Commits:
- Dedicated setting/installer: 6302e499087888c77143781bc3157ce0f65c13d8.
- ADDON-targeted sample window: bc9e10fc4c7f0a487c57081ba3f422a3f2d5c42b.
- Final log argument-format fix: c3ea656bae7f0cc062c0627dd7c448c358285f2d.
- README test instructions: 7ce618c87742b3836adbf4abd6e576094c5c6158.
- This audit update follows the earlier lookup inventory.

GitHub Actions Windows x86 run 52296497357 on commit c3ea656 completed successfully:
- CMake configure succeeded.
- Release Win32 NFS13Fix.asi build succeeded.
- CTest: steering_response_test passed (1/1).
- Workflow artifact NFS13Fix-win32 was uploaded.

Artifact verification:
- NFS13Fix.asi SHA-256: 39630d1d27b37aed5f5c66c94d388768df33ac0de7e038f142c52262369823b7.
- Test package ZIP SHA-256: 7fd3292309a6fbd80138cafb491727b21181fd97993c3bad9a1d37ed9c87eda9.
- Package includes the exact CI-built ASI and README; no modified INI is bundled.

The remaining required evidence is a short in-game NFS13Fix.log capture with the targeted setting enabled. Do not remove the donorVehicleId +0x70 lookup or guess a replacement until the native trace and consumers have been analyzed.


## 11. Crash du test de trace CarSwap — log et régression potentielle (28 décembre 2026)

Le log publié après le test est le blob GitHub `dumps-and-other-files/NFS13Fix.log`, SHA `61e448e8cf737353e91b1fbc0cfe1b4d20f442c3` (175 lignes). Les réglages runtime montrent `QuickSteer=1`, linearity 25, smoothing 55 ms, et `CarSwapCandidateBuildTrace=1`. Le traceur est installé sur `0073B440` (trampoline `04E10000`). Le journal valide la ligne ADDON puis termine par `[vehiclelist] snapshot complete`. Aucune trace du callback candidat ou d'exception n'est enregistrée.

### Changements de runtime nouveaux dans le build
Le compare Git `c762755...c3ea656` contient 24 commits, mais les changements qui modifient effectivement le runtime se ramènent à :
- QuickSteer progressif : `2e9726c` + série de réimplémentations se terminant à `f5eff77`, puis `fb31e4d`. Nouveau `steering_response.h`, appel C++ de filtrage depuis le hook naked, calcul du delta via QueryPerformanceCounter et smoothing. Le log prouve que cette voie est demandée et installée. Les tests CI vérifient uniquement les fonctions mathématiques, pas le hook/ABI en jeu.
- Trace CarSwap isolée : `6302e49`, puis `bc9e10f`. Le setting permet d'installer `HookedCarSwapCandidateBuild` séparément du groupe de diagnostics détaillés. Le hook appelle le trampoline natif puis inspecte/journalise le résultat. Cette voie est nouvelle/activée dans le log ; la trace peut être absente si le natif ne retourne pas.
- `c3ea656` corrige uniquement le type passé à LOGF. HEAD `31038ae` ne change que les documents.

Ces deux hooks sont les suspects ciblés ; aucune causalité n'est démontrée. Le CarSwap trace est un candidat de risque car il patche `sub_73B440`; QuickSteer est également à isoler car actif et nouvellement réimplémenté. Le log seul ne permet pas de choisir.

### Procédure d'isolation
Désactiver temporairement QuickSteer et le traceur CarSwap ensemble sur le même binaire. Ensuite, si le jeu démarre, tester chaque option seule dans des démarrages séparés. Si le crash persiste alors que les deux options sont à 0, chercher le code d'exception/module/offset via Windows Error Reporting avant toute nouvelle modification runtime. Ne pas modifier le spawnParameter au hasard.


## 12. Résultat A/B utilisateur : CarSwapCandidateBuildTrace est la cause isolée

L'utilisateur a confirmé le contrôle A/B suivant : QuickSteer est resté activé (à 1), les autres réglages n'ont pas changé, et le jeu redevient normal uniquement en passant `CarSwapCandidateBuildTrace` de 1 à 0. La fonction de trace CarSwap est donc la cause isolée du crash du build testé. QuickSteer est innocent dans cet essai.

Le traceur actuel installe un detour via `LM_HookCode` sur `sub_73B440` (`0x0073B440`), puis fait passer les appels natifs par `HookedCarSwapCandidateBuild`. Il n'est pas encore établi si la panne intervient dans l'installation du detour, l'ABI/trampoline ou l'exécution du callback. Le log n'avait pas de ligne callback, seulement la confirmation d'installation.

Décision : remplacer cette instrumentation par une trace passive sans detour sur le constructeur natif. `AppendAddonCarSwapCandidate` dispose déjà du tableau des candidats natifs et effectue déjà l'appel ADDON au constructeur. Lire un échantillon borné de lignes candidates (premières lignes + ligne donneur explicitement), puis enregistrer les arguments et le résultat autour de l'appel ADDON direct. Cela doit fournir les observations comparatives nécessaires sans installer de hook additionnel sur `sub_73B440`.


## 13. CarSwap trace crash fix — passive instrumentation replaces the detour

The user's A/B test proved that the old `CarSwapCandidateBuildTrace=1` detour was the cause of the crash: QuickSteer remained enabled, and the game returned to normal when only the trace setting was changed to 0.

The crashing implementation has been removed from the runtime:
- no `HookedCarSwapCandidateBuild`;
- no `LM_HookCode` call for `sub_73B440`;
- no trace trampoline/pointer for that function;
- the ADDON path still calls the same native builder directly as before.

The setting remains for compatibility but now enables a **passive** snapshot inside `AppendAddonCarSwapCandidate`: first 32 native candidate rows plus any configured donor row, for at most the first two candidate-table rebuilds; then the arguments and output row for the existing ADDON native-builder call. No native arguments are changed. This records the relevant comparison without patching the builder entry point.

Runtime fix commit: `1c89d9ac48bf938b34a3f0f27bf303d42eaf4c0f` plus cleanup commit `4b78dbdfade0de4f82a60686cc2f1a8039c61680`. The passive observation was introduced by `c8c8afd51b1011b9f4e84ab54298ac932089efb1`. Windows x86 CI for the final source commit is pending at workflow run `52303529454`; do not ask for an in-game retest until CI succeeds and the new artifact is packaged.

The prior sections describing installation of the constructor detour are historical and superseded by this section.


### Final passive-trace build verification
Final runtime source commit: `4b78dbdfade0de4f82a60686cc2f1a8039c61680`. Windows x86 workflow run `52303529454` completed successfully: Win32 build passed, `steering_response_test` passed, ASI artifact uploaded. ASI SHA-256: `35941d565ccbe40dd669c5f4d85f3eed79fa712bac54f1bf352bbcf72abef5b6`. Artifact ZIP SHA-256: `c7c16d8604fe8fb9aece6f217d93130286afa9e2906941699fc8bd7425830291` (contains only `NFS13Fix.asi`). Runtime validation remains pending: launch with the new ASI and `CarSwapCandidateBuildTrace=1`, confirm no crash and inspect `mode=passive` entries. The old detour build `c3ea656` must not be used for this test.


## 14. Runtime validation of passive CarSwap snapshots and steering feedback (28 December 2026)

The latest published user log is `dumps-and-other-files/NFS13Fix.log`, blob SHA `f975577f62e4abfb668a8c233d43706d923935e9` (285 lines).

The log confirms:
- `CarSwapCandidateBuildTrace=1` starts with the explicit message `passive; no sub_73B440 detour`.
- Two candidate-table rebuilds were observed in passive mode.
- Each rebuild saw 184 native entries and appended ADDON VehicleId `2000000100` at index 184 (`184 -> 185`).
- The ADDON no-Jack-Spot EasyDrive child was added, and the candidate action was armed with `result=READY`, `transform=player`.
- The sampled handling and resource-key lookups resolve through ADDON keys; there is no donor-fallback line in this capture.
- No crash/exception marker appears. This capture validates the passive trace path for this session; it does not by itself prove every later in-game swap transition.

### QuickSteer source correction

The same log reports the old runtime settings `SteeringLinearity=5`, `SteeringSmoothing=80` and confirms that the hook installed at structure offset `0x1BF0`.

Source review found that the previous quadratic response curve only mildly softened partial stick values even at linearity 5. More importantly, `Filter::Update` set its stored output to zero whenever the measured frame delta exceeded 100 ms. A collision/recovery pause could therefore appear to deactivate and reactivate the steering filter.

Commit `958dfcf4d749be54a922fd3d461655f6bb1e9ffc` changes the curve to a stronger monotonic power curve, expands smoothing to 10–300 ms (default 160 ms), and preserves the last filter output across long stalls instead of resetting it. Unit tests now cover strong softening at linearity 5, monotonicity at several linearity levels, and continuity after a long pause.

Windows x86 CI run `52306401757` completed successfully for commit `958dfcf4d749be54a922fd3d461655f6bb1e9ffc`: Win32 build passed, `steering_response_test` passed (1/1), and the ASI artifact was uploaded. Artifact ID `18053213878`; ZIP SHA-256 `5859583cd042d74b3692d65da0b3e6ab9565a1a6d749f28857e2d316ac580f27`; extracted ASI SHA-256 `4141239a18ef489540a628111757df763709a4360de89662f96897228ae18f29` (9,441,792 bytes). The ZIP contains only `NFS13Fix.asi`. Build/unit-test validation is complete; runtime steering feel and collision recovery remain to be tested in game. For the next in-game pass, keep `SteeringLinearity=5` and set `SteeringSmoothing=160` (the existing INI value of 80 remains until manually changed).



## 15. Phase 1 — consolidated donor dependency inventory (28 December 2026)

This section supersedes any interpretation that the project only needs a menu/CarSwap fix. The active target is a completely donorless ADDON runtime. The five-phase product roadmap is maintained in `dumps-and-other-files/contexte/MASTER_SPEC_NFS13_ADDON_PLATFORM.md`; Phase 1 is the only active product phase until a no-donor package passes in game.

### Confirmed functional donor dependencies

| Source path / function | Evidence in current main | Why it is a real dependency | Phase 1 replacement |
|---|---|---|---|
| `addon_config.cpp::ParseDefinition` | SchemaVersion 1 requires positive `donorVehicleId` (around lines 407–411). | No manifest can currently declare a donorless ADDON. | New v2 package contract with no donor field; retain v1 only as an explicit migration path. |
| VehicleList preflight | Finds a playable native donor row and aborts if absent (around lines 894–918). | ADDON registration cannot proceed without a donor vehicle present in the native list. | Validate the package and build the native row from declared metadata plus fully understood defaults. |
| VehicleList row synthesis | Copies the donor's full `0x70` row, then overwrites selected fields (around lines 1465–1490). | All unoverwritten fields remain borrowed from another car. | Decode the full row contract; own every field or document a neutral/default value. |
| ManufacturerList synthesis | Reads donor maker ID, then copies the donor maker's region into the new manufacturer row (around lines 1500–1525). | Package registration inherits a region value not declared by the package. | Add manufacturer-region/country semantics to the v2 package data or prove a native neutral default. |
| `HookedVehicleMetadataPropertyQuery` | Reissues ADDON property query against `definition->donorVehicleId` (around lines 4040–4050). | Gameplay/UI metadata is inherited from donor. | Identify every property index and serve it from package metadata or a proven native default. |
| `HookedSoloManufacturerConfigLookup` | If the ADDON's index-0 lookup misses and the flag is true, retries with donor (around lines 4185–4210). | Optional donor fallback can still affect behavior when enabled. | Map the relevant config symbols and package values; remove the fallback. |
| `HookedVehicleResourceQueue2KeyLookup` | Calls native lookup with ADDON key first; on miss retries donor VehicleId. For audio key space it constructs donor vehicle/competitor sound keys (around lines 10480–10515). | Some resource paths can be satisfied by donor content after ADDON miss. | Resource Catalog maps request context + domain + key/type/variant to the package's full typed ResourceID, or an approved game-shared dependency. |
| `AppendAddonCarSwapCandidate` | Finds native HSM candidate with donor VehicleId, reads row `+0x70` and passes it to native candidate builder (around lines 6530–6600). | A successful ADDON CarSwap candidate currently needs a donor-provided spawnParameter. | Trace the field's native producer and consumers, define package-owned semantics or a documented native default, then test across different cars. |

### Confirmed diagnostic-only donor observations (not proof of live dependency)

- `HookedEasyDriveSoloPopulate` resolves each ADDON's own resource pair from its own VehicleList row/key and uses that pair when appending the ADDON model. The same wrapper also resolves/samples the donor pair for a diagnostic comparison; the donor pair does not feed `AppendEasyDriveAddonVehicle`.
- `HookedEasyDriveManufacturerListBuild` samples donor source records and the donor model's nested children to compare native catalogue layouts. The output is logged as `easy-drive-donor-template`; do not classify this probe as a donor-based ADDON row constructor without further evidence.
- `PrimaryAddonDonorVehicleId` / `IsConfiguredAddonDonor` are also used by trace filters, state observers and the bundle-load diagnostic predicate. Classify each callsite before removing helpers.
- The `+0x70` donor read in CarSwap is different: that value is passed directly to the native builder and is therefore a real functional dependency.

### Separate non-donor profile assumption

`FindAddonHandlingResourceDefinition` still relies on the HandlingBehaviour key convention `vehicleId + 23`. Replace this with resource-graph/catalog discovery; do not generalize the numeric delta from the GT-R profile.

### Runtime lookup crosswalk still required

For every mandatory lookup family, record: function/caller, incoming 32-bit key semantics, package context source, requested type, resource-manager record/descriptor, full 64-bit ResourceID, stream, HI/LO variant, nested import path and current donor fallback. The context must survive child requests and async resource loading. The key must not be assumed equal to ResourceID.low32.

### Safest implementation order

1. Preserve current working ADDON v1 runtime while the key/context crosswalk is completed.
2. Build/read a per-package resource catalog from separate HI and LO graphs; compare with global BNDL imports to classify shared references.
3. Add package context and resolver in shadow mode (log the intended package result while native lookup still decides the result).
4. Verify the same lookups on at least two structurally different cars.
5. Route one resource family at a time to package-owned records, with fail-closed diagnostics for unresolved mandatory resources.
6. Replace VehicleList and ManufacturerList donor inheritance.
7. Replace metadata/config/audio and CarSwap donor use.
8. Add v2 parser/writer only after the runtime can pass a donorless package without any donor read/fallback.

Do not set the donor value to zero, use an arbitrary native vehicle as a universal template, or simply increase the old retargeter's ID window.


## 16. GT-R 435169 ResourceGraph v3 + global import scanner preparation (2026-12-28)

The read-only v3 ResourceGraph scan of the archived PC GT-R HI/LO BNDLs completed in dumps-and-other-files workflow [52309829600](https://github.com/treizederfer-web/dumps-and-other-files/actions/runs/52309829600). Full findings are in `dumps-and-other-files/contexte/GTR_435169_RESOURCE_GRAPH_V3_2026-12-28.md`.

- HI: 167 nodes, 550 data edges, 235 imports unresolved inside HI, 916 schema-metadata edges, 78 own-identity GCID matches.
- LO: 174 nodes, 584 data edges, 235 imports unresolved inside LO, 916 schema-metadata edges, 78 own-identity GCID matches.
- HI and LO have 100 exact ResourceIDs in common and 241 in their union before root normalization.
- After paired GraphicsSpec root normalization there remain 66 HI-only and 73 LO-only IDs plus 146 stream-placement differences.
- The 235 pair-local unresolved imports per variant may refer to other game BNDLs or non-local resource domains; they are not established missing assets.

NFS13 Addon Maker now supports scanning these exact graph IDs against a complete game BNDL root:
- Maker commit `2f2ab4379d4c9e254427b8dbc1458b1486091441` adds `--resource-graph-report` to the read-only global import scanner. It reads full 64-bit ResourceIDs from both HI/LO node arrays and filters by exact ID, retaining variant/type/stream provenance.
- Maker commit `a77082cbdd478c97738e0e32494a7a26b54134ea` restricts accepted graph versions to v1/v2/v3 and preserves multiple stream/depth values per variant.
- CI [run 52311041288](https://github.com/treizederfer-web/NFS13-addon-maker/actions/runs/52311041288) passed compileall and all 126 tests.

**Current status:** the scanner code is ready, but the GT-R global incoming-import catalog is still pending. The archive used to build the graph contains only the GT-R HI/LO pair, not the user's entire installed game BNDL tree. Run the exact PowerShell command in `GTR_435169_RESOURCE_GRAPH_V3_2026-12-28.md` against `D:\EA\Need for Speed(TM) Most Wanted`. The classifier will reject incomplete exact-ID coverage or any bundle/resource scan error. No BNDL is modified. Its ownership labels will remain evidence about serialized importers only, not a definitive ownership oracle.


## 17. VehicleList / ManufacturerList row donor inheritance — field-level audit

The new field-level report is [VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md](VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md). The key point is that custom stat writes do not remove the row donor: current code copies all 0x70 bytes, then overrides IDs/localization and only stats present in the mask. Omitted stats and unknown fields remain inherited. The report separates the VehicleList 0x70-byte row from the unrelated 160-byte CarSwap candidate structure whose +0x70 DWORD is passed as spawnParameter.


## 18. CarSwap candidate spawnParameter — multiple native rows disprove donor-unique semantics (2026-12-28)

The latest passive runtime log is blob `f975577f62e4abfb668a8c233d43706d923935e9`. It shows three HSM candidate rows for donor VehicleId `435169`, at indices 22, 54 and 92, with their `+0x70` fields equal to `0x00124627`, `0x00124660` and `0x0012465F` respectively.

Current `AppendAddonCarSwapCandidate` selects the first matching VehicleId and passes that first row's `+0x70` value to `sub_73B440`. Thus the chosen `spawnParameter` is an artifact of candidate ordering, not a proven per-vehicle property. The log shows `sub_73B440` returns 0, the ADDON candidate is appended (184→185) and then armed with the player's transform, but it does not establish that the copied parameter is correct for a standalone ADDON or a no-Jack-Spot direct swap.

**Do not hardcode the first value, pass zero or copy another donor's value.** The next reverse-engineering task is to trace the HSM `+0x70` producer and all readers/consumers through `sub_73B440` and the CarSwap transition. Determine whether it identifies a Jack Spot, action, spawn profile or other candidate-specific state. The detailed table and call arguments are in [VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md](VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md), section 7.

This is a distinct 160-byte HSM candidate field. It is not part of the 0x70-byte VehicleListEntry row (which ends at offset +0x6F).


## 19. Native CarSwap spawnParameter source — static PC disassembly completed (2026-12-28)

The field-level native flow is documented in [VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md](VEHICLELIST_ROW_DONOR_DEPENDENCY_AUDIT_2026-12-28.md), section 8. The PC 1.5.0.0 code dump proves:
- `sub_73B440` is only a seven-argument HSM row initializer; it copies arg2 to row `+0x70`.
- Its only direct call site in the scanned PC .text is `sub_75F190` at `0x0075F3E1`.
- `sub_75F190` walks 431 fixed-stride (0x80-byte) candidate records, accepts entries with low nibble `entry+0x6A == 1`, resolves a transform, and chooses a spatially close candidate relative to the player's transform.
- The row's VehicleId-like field `+0x64) and context field `+0x70) come from separate data paths. The `+0x70) value comes from `+0x164` of the resolved candidate context object, not from the record's nested `+0x34` field.
- The controller copies selected row `+0x70) into state `+0x9704`; a later event builder writes event type `0x16` and includes that value in a 0x70-byte event record.

This narrows the no-donor problem to the candidate-context object and transition-event contract. Its `+0x164` semantic name is still unknown. No production behavior was changed by this analysis.


## 20. Player entity context comparison added to the passive CarSwap trace

The native controller baseline in `sub_758F00` reads the current player's entity index at profile `+0xA0), obtains that entity object's `+0x164) value through `sub_83BED0), and writes it into controller `+0x9704/+0x9708). The `sub_747A00` path also stores a resolved candidate entity object's `+0x164) in a context descriptor `+0x34), which is used by a branch of `sub_75F190` when no selected HSM row index is active.

NFS13Fix Plus commit `4b16e23738aa34954832660fa10184b3f1cf5af4` adds a passive `phase=player-context` record with the current player's entity index and `+0x164) value on the first two trace hits. It is a read-only comparison and is **not** passed into CarSwap. CI status at time of writing: pending. Do not equate this player context with the correct no-spot ADDON spawn parameter until runtime evidence is examined.


## 21. Player-context passive trace build verification

NFS13Fix Plus commit `4b16e23738aa34954832660fa10184b3f1cf5af4` adds `phase=player-context` to compare the current player's entity context (`sub_83BED0` / entity object `+0x164)) with donor-matched HSM raw rows. Windows x86 CI [run 52315968145](https://github.com/treizederfer-web/nfs13fix_plus/actions/runs/52315968145) passed build and existing tests. The verified ASI SHA-256 is `addd04fbc8d425920c08c1e886ac7f190c741fe8892103470c21094361d8c894`; ZIP SHA-256 `76f0cd4b36cbb54dd1d5ae829cafd2b431336d87885ffb73d47e5f033685099f`. This remains **in-game untested**; no production CarSwap behavior uses the player-context value.


## 19. Correction — do not attribute another class's +0x164/+0x168 pair to entity-table objects (2026-12-28)

The earlier section that described the CarSwap entity object's `+0x164) as part of a two-DWORD pair was too categorical. Static code shows that pair behavior on a **different controller/state object**, not proven for entity objects returned from `dword_10EDB68`.

For the entity-table path:
- `sub_571160) resolves an entity object through `dword_10EDB68) using the manager's base index plus the requested entity index.
- `sub_83BED0) reads only entity-object `+0x164) and returns that DWORD; it does not inspect `+0x168).
- `sub_75F190) and `sub_747A00) also read entity-object `+0x164) as candidate-specific context.
- At least one separate consumer (`0x64B9C3)) compares the returned value against `0xFFFFFFFF), then uses it as an index into a manager-owned table at `+0xA5D0). This justifies calling it an opaque entity-context key/index at that callsite, but not a known semantic term such as Jack Spot ID or VehicleId.

The pair-like contract involving `sub_651460), `sub_64AD00), `sub_643B40) and sentinel globals `0x01177108/0x0117710C) is for a different controller/state object. Do not project that class layout onto entity-table objects without constructor/vtable evidence.

A new diagnostic-only source commit `7628c4a9892a37102871de9122924582d39e129b) logs the player entity object pointer and raw `+0x164/+0x168), alongside the exact `sub_83BED0) output and a first-word comparison. The raw `+0x168) value is not interpreted. CI run `52318932676` was still running when this correction was written. No runtime swap input or state was changed.


## 20. Two-DWORD entity observation build — CI verified (2026-12-28)

NFS13Fix Plus commit `7628c4a9892a37102871de9122924582d39e129b) extends the bounded passive player-context trace. The log now includes:
- player entity index and native `sub_83BED0) output;
- resolved entity-object pointer via `sub_571160);
- raw entity object `+0x164) and `+0x168);
- a comparison showing whether raw `+0x164) matches the native accessor output.

GitHub Actions [run 52318932676](https://github.com/treizederfer-web/nfs13fix_plus/actions/runs/52318932676) passed Windows x86 build, CTest and artifact upload. Artifact ID `18059941587`; ZIP SHA-256 `0f2b43725d3f5847dfb1cd8ef8103fcafedc1d605b71328f704d96670098bd6e`; ASI SHA-256 `af5d1050c861dfcc44a8598d6fd8f1d46f756e7215354dafcb476db548ea7895`.

The build is not yet validated in-game. It only reads/logs entity data on the first two passive CarSwap candidate-table builds and does not change builder arguments or controller state. Do not interpret `+0x168) until the runtime capture is reviewed.


## 22. Current static reverse — Queue2, handler registry and package isolation (2026-12-29)

This section is the current static result and supersedes earlier generic `key/type` descriptions and the historical CarSwap donor-parameter interpretation. For the cold-start status and subsystem inventory, see [START HERE](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/START_HERE_NFS13_DONORLESS.md) and [DONORLESS_DEPENDENCY_INVENTORY_2026-12-29.md](DONORLESS_DEPENDENCY_INVENTORY_2026-12-29.md).

### 22.1 BND2 row and Queue2 ResourceID pair

The PC retail BND2 resource-table entry is `0x48` bytes:
- `+0x00`: full 64-bit ResourceID;
- `+0x38`: BNDL `import_offset` (DWORD);
- `+0x3C`: BNDL `type_id` (DWORD);
- `+0x40`: `import_count` (u16);
- `+0x42`: resource flags (byte);
- `+0x43`: stream (byte).

Queue2's map key is the full ResourceID split into low/high DWORDs. In `HookedVehicleResourceQueue2KeyLookup`, the second DWORD parameter is still named `resourceType`, but the name is misleading: it is ResourceID.high32, not BNDL `type_id`. The observed Physical root pair is low32=VehicleId / high32=`0x01000002`; the sound fallback test `resourceType==0` is really ResourceID.high32==0.

### 22.2 Native manager maps and stream-specific contexts

- `sub_AD0FD0` (`0x00AD0FD0`, RVA `0x006D0FD0`) searches the primary ResourceID map at `manager+0x198`, then iterates attached bundle contexts. Count is at `manager+0x16C`; 4-byte context pointers begin at `manager+0x170`. Each context has its own ResourceID map at `context+0x198` and 0x48-byte resource records at `context+0x140 + index*0x48`.
- `sub_AD4810` (`0x00AD4810`) compares both ResourceID DWORDs in the sorted pair table.
- `sub_ACFDD0` (`0x00ACFDD0`, RVA `0x006CFDD0`) selects a context entry using an index into a table with `0x210`-byte stride.
- `sub_ADEB10` (`0x00ADEB10`, RVA `0x006DEB10`) walks BNDL rows at `0x48` stride and reads their stream at `+0x43`. When the row stream differs from the active stream selection, it uses the `sub_ACFDD0` path to choose the stream-specific context.

### 22.3 BNDL type_id handlers and runtime record fields

- `sub_ACFDE0` (`0x00ACFDE0`, RVA `0x006CFDE0`) searches an 8-byte key/value table (count `+0x04`, pointer `+0x08`, stride 8). `sub_ADEB10` callsite `0x00ADECDE` passes the BNDL row `type_id` (`row+0x3C`). The returned value becomes parser input `+0x2C` and is copied by `sub_AD27F0` into runtime record `+0x38`.
- A second callsite, `0x00ADEDC6`, passes special key `0x20` to `sub_ACFDE0`. The returned descriptor's member `+0x28` becomes parser input `+0x18`, then runtime record `+0x18`.
- `sub_AD27F0` (`0x00AD27F0`, RVA `0x006D27F0`) writes ResourceID low/high to runtime record `+0x00/+0x04`, the type_id-resolved descriptor value to record `+0x38`, and the BNDL `import_offset` to record `+0x3C`. The original BNDL `type_id` is the descriptor-table key; it is not copied unchanged into record `+0x3C`.
- `record+0x38` is a type-specific polymorphic handler pointer. `sub_ACFE80` (`0x00ACFE80`) iterates attached contexts, selects records with state byte `2`, reads the handler at `record+0x38`, checks `handler+0x24 == 1`, then calls the handler vtable slot `+0x1C` with chunk buffer `record+0x28`. The only direct callsite to this dispatcher in the captured `.text` is `0x0086CFB9` (caller `0x0086CF80`).
- Cleanup uses the same handler vtable at `+0x18`, passing `record+0x28`; this is visible in `sub_AD2710` (`0x00AD2710`), `sub_AD0E50` (`0x00AD0E50`) and context teardown paths. The per-type factories, handler instances and vtables are mapped in section 23; the higher-level BND2 lifecycle dispatch into several virtual slots remains a separate open question.
- `record+0x18` is used as the third allocation argument for each of the four chunk buffers. `sub_AD2650` (`0x00AD2650`) calls `sub_AD1AC0` (`0x00AD1AC0`) for the chunk sizes at record `+0x08/+0x0C/+0x10/+0x14`. `sub_AD1AC0` rounds using `(size + alignment - 1) & ~(alignment - 1)`. This strongly indicates an allocation alignment/granularity value; its exact Genesys field name and supported values remain unknown, and the allocator has a separate path for values `<=0x10`.

### 22.4 Nested import materialization and child lookup scope

- `sub_AD2AC0` (`0x00AD2AC0`) iterates attached contexts and resource records whose state flag has bit `2` set. Per-context import counts are read from `context+0x160[index]`.
- For each record, the import table begins at `record+0x28 + record+0x3C` (chunk-data buffer plus BNDL `import_offset`). Each serialized import entry is 16 bytes: child ResourceID low/high at `+0x00/+0x04`, and `raw_offset` at `+0x08`.
- Each child is resolved by calling `sub_AD0FD0` with the resource-manager pointer and the child's full ResourceID low/high pair. If `raw_offset` has its high bit set, the routine patches an 8-byte handle slot in the parent chunk buffer; otherwise it writes the child's chunk-data pointer (`childRecord+0x28`) into a 4-byte pointer slot.
- **The child lookup is manager-wide, not parent-context scoped.** `sub_AD2AC0` does not pass the parent resource context as an input constraint. `sub_AD0FD0` first searches the primary manager map, then searches every attached context in order. It returns the matched record and writes the matched context through an output parameter; that output reports which context matched but does not restrict the lookup.
- No actual cross-package ResourceID collision was demonstrated, but the code permits a child in one package to resolve from another attached context when the full ResourceID is duplicated. Donorless package-owned ResourceIDs must therefore be unique across all simultaneously loaded/attached package graphs, or the runtime must add explicit package/context-aware child resolution. Game-global shared dependencies must be declared and resolved deliberately.

### 22.5 BNDL type descriptor registry provenance — final

- `BNDL_BuildTypeHandlerRegistry_AD11D0` (`0x00AD11D0`) creates the dynamic descriptor index at `manager+0x27D00`: entry count at `+0x04`, pointer to 8-byte key/value pairs at `+0x08`.
- `BNDL_FindTypeHandlerByID_ACFDE0` (`0x00ACFDE0`) performs lookup by BNDL `type_id`. Factories create descriptor instances; their numeric type key is at descriptor `+0x24`, and the descriptor pointer is stored as the value.
- `BNDL_InitializeHandlerRegistry_AD16A0` (`0x00AD16A0`) participates in startup. `sub_486D00` registers descriptor factories, `sub_487700` supplies the factory table, and `sub_AD11D0` builds the manager index.
- `BNDL_InitializeLoaderWorker_AD7BE0` (`0x00AD7BE0`) passes the manager's actual index pointer to each worker's `worker+0x4C`. `BNDL_ParseBundleResourceTable_ADEB10` (`0x00ADEB10`) reads BNDL `type_id` from row `+0x3C`, calls `BNDL_FindTypeHandlerByID_ACFDE0`, and passes the returned descriptor to `BNDL_ConstructResourceRecord_AD27F0`, which stores it in resource-record `+0x38`.
- `0x00F90D60` is not this registry: it is a UTF-16 `.rdata` string (`spike strip deploy`) used by the separate Input Device Manager object initialized by `InputDeviceManager_Initialize_410820`. The matching `+0x4C` field offset in that object is not proof of object identity with the BNDL parser worker.
- The exact type_id→factory/handler/vtable mappings are documented in section 23 and the central IDA symbol register. `VehicleSound 0x207`, `Ginsu 0x080`, `Wave 0x081`, `WaveContainerTable 0x082`, `WaveDictionary 0x084`, `MicroMonoStream 0x085` and `Reverb 0x086` are separate registered families; registry membership does not prove that every vehicle uses every family.

### 22.6 Deterministic identity requirement for isolated ADDON packages

Because §22.4 proves that child imports resolve manager-wide, every package-owned resource must have a deterministic full 64-bit ResourceID unique across all concurrently attached packages and the installed game's resource catalogue. This is a package/compiler requirement, not a claim that the current Addon Maker allocator already implements it.

The allocation contract must:
- derive each candidate from an immutable canonical package identity and a stable logical resource key using a versioned, domain-separated deterministic function;
- retain the valid namespace required by that resource family rather than assuming BNDL `type_id`, ResourceID.high32, VehicleId or GameChangerID are the same domain;
- preserve the same ResourceID for the same logical resource represented in HI and LO, while assigning distinct IDs to genuinely variant-specific nodes;
- check exact full 64-bit collisions against game resources and all package-owned IDs before publishing, and fail closed or use a deterministic, recorded collision-resolution procedure;
- leave `game_shared` references unchanged and explicitly catalogued;
- keep schema-proven GCID/UniqueId identity fields separate from ResourceID allocation;
- record package identity, allocator version, logical-key→ResourceID map and collision-check result in the report.

A generated hash is only a candidate until global collision validation succeeds. No namespace or unresolved ownership may be guessed. This rule addresses the static cross-package aliasing risk; it does not demonstrate that any real collision has occurred.


## 22.6. Historical correction — `0x00F90D60` is not the BNDL registry (2026-12-29)

The complete `NFS13_dump.exe` PE32/i386 dump (base `0x00400000`) shows that `0x00F90D60` maps into `.rdata`, at file offset `0x00B90160`, and begins the UTF-16 string `spike strip deploy`. `InputDeviceManager_Initialize_410820` writes that address into its own object's `+0x4C` field.

The earlier hypothesis that this value was the BNDL parser's descriptor table was withdrawn. The true registry is the manager-owned dynamic index at `manager+0x27D00`, constructed by `BNDL_BuildTypeHandlerRegistry_AD11D0` and queried by `BNDL_FindTypeHandlerByID_ACFDE0` (see §22.5 and §23). The `+0x4C` field in the Input Device Manager and the worker's `+0x4C` field are different object dataflows.

IDA MCP was unavailable during the initial PE-only check; the later full IDB reverse and symbol register resolved the actual dynamic map and its factory/handler/vtable links. Retain the old address only as `String_Utf16_SpikeStripDeploy_F90D60`, never as a registry global.

## 2026-12-29 — Follow-up static crosswalk: `sub_ADF170` state-method table (not the BNDL registry)

Static inspection found a function/state-method pointer table at `0x00F98F64`, with `sub_ADF170` at `0x00F98F70`. `sub_424B20` installs pointers to this table at fields `object+0x68` and `object+0x188`. This evidence describes a method/state table associated with those objects; it does **not** identify the BNDL type descriptor registry.

The earlier attempt to connect this table and an object `+0x4C` field to the type registry is superseded. The true BNDL registry is the dynamic index at `manager+0x27D00`, constructed by `BNDL_BuildTypeHandlerRegistry_AD11D0` and queried by `BNDL_FindTypeHandlerByID_ACFDE0`, as documented in sections 22.5 and 23. Do not infer handler mappings from the `0x00F98F64` state-method table or the unrelated Input Device Manager string at `0x00F90D60`.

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
- **Audio resources are outside this car-pair subgraph, but are now crosswalked separately:** no BNDL resource nodes of type 0x207 VehicleSound, 0x080 Ginsu, 0x081 Wave or 0x082 WaveContainerTable were present inside either GT-R HI/LO ResourceGraph. This absence is only about graph membership; it does not mean the resources are absent from the installed BNDL catalogue. The GenesysObject `Genesys.Gen.Vehicle_Sound` is ResourceID `0x010000000006A40C`, stream3 in both variants, chunk0 length 80. Its scalar at `+0x10=0x226BE` resolves to ResourceID `0x01000000000226BE`, type `GenesysObject 0x015`, stream0 in `SOUND/METALCAR.BNDL`; the Wave table at `+0x20` (count `+0x24`) refers to Wave ResourceIDs `0x01000000001D1C65/67/68`, type `0x081`, stream1 HI. Separately, Queue2 audio CRCs `0x642D499F` / `0xC5F44DA8` map to external BNDL roots `VehicleSound 0x207` with imports described in section 12. `+0x14=0x6A40C` matches the owner ResourceID low32; `+0x18=0x22FFC` remains opaque. `Ginsu 0x080` was not imported by the two GT-R VehicleSound roots. SoundDistanceFalloff GenesysObject nodes are also present, with HI/LO stream-placement differences.
- The 235 imports unresolved in each supplied variant comprise 72 owned by VehicleGraphicsSpec type0x106, 76 by GenesysObject type0x015 and 87 by Material type0x002. “Unresolved in this pair” does not mean absent from the game. A complete installed-game BNDL catalog scan is required before classifying them as game_shared or package_owned.
- The Supra 122682 incoming-import report scanned 2,067 BNDLs, with 3,853 filtered import edges and zero scan errors. Its external-reference set has one EngineSound schema label, but that report does not associate it to GT-R GCIDs 140990/143356 or to the BNDL handler types 0x080/0x207. Do not infer this crosswalk.

### Donorless autonomy consequence and next unique static blocker

The local GT-R Model→Renderable→Material→Texture/SamplerState subgraph and the ConvexHull leaf payloads have structural/stream evidence, but the package cannot be certified fully autonomous while 87 Material imports per variant and the other 148 pair-local unresolved imports per variant lack ownership classification. HI and LO graphs must remain distinct.

The runtime-to-BNDL audio crosswalk is now established for GT-R 435169: Queue2 CRC keys `0x642D499F` / `0xC5F44DA8` map to full ResourceIDs with BNDL type `VehicleSound 0x207`; the engine root imports five `GenesysObject 0x015` and three `Wave 0x081`, while the competitor root imports three `GenesysObject`. No `Ginsu 0x080` appears in these two roots. The separate scalar `Vehicle_Sound+0x10=0x226BE` maps to `SOUND/METALCAR.BNDL`. The `+0x18=0x22FFC` payload field remains opaque. This is a GT-R-specific crosswalk, not a universal vehicle schema. The outstanding GT-R graph task is now the exact global ownership scan for the 94 distinct ResourceIDs represented by the 235 pair-local unresolved-import references per HI/LO variant. Duplicate audio roots in vanilla and ADDON contexts remain a manager-wide precedence ambiguity. No hooks, runtime changes or in-game tests while the ownership scan is pending.

---

## Mise à jour 2026-12-29 — consommateurs de Vehicle_Sound et séparation des clés audio

Les fonctions IDA `sub_5776A6` (`0x005776A6`) et `sub_6077C0` (`0x006077C0`) appellent `sub_ADCDA0` avec la clé `0x226BE` et le chemin `Sound/MetalCar.bndl` (`off_10C46F4` et `off_10C4D1C` pointent tous deux vers cette chaîne). Cette valeur correspond au champ scalaire Genesys `Vehicle_Sound` `0x771E695D`, résolu en unique ResourceID de type `0x15` dans `SOUND/METALCAR.BNDL` par le catalogue cross-BNDL.

Le tableau Genesys `Vehicle_Sound` `0x5B91DF69` (`+0x20`, count `+0x24`) fournit séparément les Wave `0x01000000001D1C65/67/68` type `0x81` pour le GT-R HI. Les ressources BNDL type `0x207 VehicleSound` ont leurs propres tables d'import vers Waves/GenesysObject : ne pas traiter le scalaire, les références Wave et les ResourceID de VehicleSound comme une clé unique.

`sub_6077C0` transforme chaque ID du tableau TrafficData en `%d_COMPETITORSOUND`, le hash via `sub_ACEEA0`, et forme les demandes audio competitor. La relation exacte avec les clés ADDON `_competitorsound` de NFS13Fix n'est pas démontrée. Le champ payload `Vehicle_Sound+0x18=0x22FFC` n'a pas de correspondance IDA probante ; `+0x14=0x6A40C` concorde avec le low32 du ResourceID propriétaire.

Enfin, le global cross-BNDL catalog scan de 2 067 BNDL a résolu les 2 237 arêtes filtrées sur les références nested et les ressources source `0x207`, mais il n'incluait pas le filtre exact des 235 imports unresolved du rapport ResourceGraph v3 GT-R. Leur classification package-owned/game-shared demeure en attente d'un scan exact via `--resource-graph-report` sur le root complet. Cela ne constitue pas un échec du resolver ni une preuve d'absence.

---

## Normalisation des symboles IDA — 29 décembre 2026

Les noms IDA correspondants à ce reverse sont centralisés dans le [registre Chameleon IDA](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/IDA_SYMBOL_RENAME_REGISTER_2026-12-29.md). En particulier :

- `sub_AD2AC0` (`0x00AD2AC0`) s'appelle maintenant `BNDL_MaterializeChildImports_AD2AC0`.
- `sub_AD0FD0` (`0x00AD0FD0`) s'appelle `BNDL_ResolveResourceID_Thunk_AD0FD0` ; c'est un thunk 5-byte vers `0x61A43F30`, pas le corps local de la fonction.
- `sub_AD11D0` → `BNDL_BuildTypeHandlerRegistry_AD11D0`; `sub_ACFDE0` → `BNDL_FindTypeHandlerByID_ACFDE0`; `sub_ADEB10` → `BNDL_ParseBundleResourceTable_ADEB10`.
- `sub_AD27F0` → `BNDL_ConstructResourceRecord_AD27F0`; `sub_AD1AC0` → `BNDL_AllocateAlignedChunk_AD1AC0`; `sub_AD2650` → `BNDL_AllocateRecordChunks_AD2650`.
- La vtable VehicleSound `off_FA1C50` est `Handler_VehicleSound_vtbl_FA1C50`; la routine inverse réelle `sub_42E0B0` est `Handler_VehicleSound_RelocatePointersInverse_42E0B0`. La slot +0 `0x42E040` n'est pas définie comme fonction dans l'IDB et est commentée.

Les noms des factories, handlers Model/ConvexHull/audio, slots communs, vtables et globals figurent dans le registre. Les anciennes adresses internes et cibles externes non définies ne sont pas renommées.

---

## Queue2 audio fallback CRC keys versus BNDL root type_id (29 décembre 2026)

`HookedVehicleResourceQueue2KeyLookup` (`vehiclelist_addon.cpp`, hook RVA `0x006D0FD0` / VA IDA `0x00AD0FD0`) is the exact NFS13Fix consumer of the audio CRC keys. The C++ helpers format the decimal vehicle ID with `_vehiclesound` or `_competitorsound` and compute reflected CRC-32. The hook passes that 32-bit value as the Queue2 resource key and `resourceType==0`; the latter is `ResourceID.high32`, not the BNDL `type_id`. Native Queue2 lookup is attempted first. On miss, the hook finds an ADDON definition by exact sound CRC and retries with the same suffix hash from the donor vehicle ID.

For GT-R 435169, the exact low32 values are `0x642D499F` and `0xC5F44DA8`; each is a full BND2 ResourceID with high32 zero and an actual ResourceTable `type_id=0x207 VehicleSound`. The old full BNDL catalogue shows the records in the donor HI/LO files and in `ADDON_Skyline_V38_2000000100` package copies. The custom vehicle ID `2000000100` calculates different keys (`0x5E16FEAF` / `0xFB107959`) and those are absent as type `0x207` root records in that old catalogue; the package therefore still carries donor-keyed VehicleSound roots and depends on the donor retry in this sample.

The `0x642D499F` root has 8 imports (5 GenesysObject `0x15`, 3 Wave `0x81`); the three Wave IDs are `0x01000000001D1C65/67/68`. The `0xC5F44DA8` root has 3 imports, all GenesysObject `0x15`. Ginsu `0x80` is registered by the native handler registry but does not appear among these two GT-R roots or their imports.

Do not conflate this Queue2 path with `Vehicle_Sound+0x10=0x226BE`: that scalar resolves to `0x01000000000226BE`, type `0x15`, stream 0 in `SOUND/METALCAR.BNDL`; `Audio_InitializeMetalCarBundle_5776A6` and `TrafficData_InitializeTrafficAndSoundResources_6077C0` submit it using `BNDL_QueueResourceByNumericID_ADCDA0`. These are separate resource routes.

The native resource-name hash function RVA `0x0061D640` (IDA VA `0x00A1D640`) is an external 5-byte thunk `VehicleResourceNameHash_Thunk_A1D640` to `0x61A430D0`, called by `ResourceKey_HashString_ACEEA0`. Its exact body is not present in the dump; the numeric CRC↔ResourceID correspondence above is independently confirmed by the C++ helper and the BNDL resource table catalogue.

**Context ambiguity remains:** full ResourceIDs for the audio roots are duplicated between the vanilla donor bundle and the ADDON package. Since `BNDL_ResolveResourceID_Thunk_AD0FD0` resolves manager-wide rather than parent-bundle-scoped, current static evidence does not establish which duplicate context wins at runtime. No hook/build/game test was performed.


## 2026-12-30 — ResourceGraph exact unresolved imports: source artifact and coverage correction

The GT-R v3 report is available, not expired: workflow run 52445456471, artifact ID 18112023989, expiry 2027-01-28. Source graph JSON SHA-256: 357525fad1784b4687cb670b54001da0bd88bbdcaade07e929b2b9b6ff74ad8f.

The exact unresolved-import set contains 94 full ResourceIDs, identical across HI and LO. Each variant contains 235 references, owner reference counts 72 VehicleGraphicsSpec 0x106, 76 GenesysObject 0x015 and 87 Material 0x002. Distinct target counts grouped by referring owner type are 8 / 38 / 48, respectively. These are **the source/importer types**, not target resource types. Target ResourceID.high32 distribution is 75 × 0x01000000 and 19 × 0x01000053; these are observations only, not ownership labels.

The exact target inventory is published in dumps-and-other-files:
- GTR_435169_UNRESOLVED_IMPORT_TARGETS_2026-12-30.md, blob 9ce8ccc2b0beedbb7c88fec3db71030355b722f4.
- gtr-435169-unresolved-import-target-seed-v1.json, blob d6cf3fab82c6dfd39824285044acd8fff3486b43.

Old vehicle-import-reference-catalog-v1.json (blob 4927c420ba59ea0fd87871341b8a048fb568bb94) scanned 2067/2067 BNDLs, 373882 ResourceTable rows, 2237 filtered edges, zero errors. It filtered only 226 UniqueId low32 values and source type 0x207. It contains 0/94 coverage for the exact target set. It does not preserve all scanned ResourceTable rows; therefore this is a filtered-report coverage gap, **not** evidence that the 94 resources are missing.

The complete installed game root D:\EA\Need for Speed(TM) Most Wanted is not mounted in this session. The exact all-ResourceTable scan is still pending; no ownership class is assigned. Run the fixed scanner with --resource-graph-report against the full root and then the classifier. Require exact 94/94 ResourceTable coverage, all expected bundles scanned, zero errors, retained HI/LO provenance and inspection of all duplicate locations. A target found only in another vehicle BNDL is not automatically game_shared. No manifest v2 until the ownership report is reviewed. Do not extrapolate GT-R counts/topology to all cars.

No runtime hook, code change, build or game test was performed.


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


## 31-12-2026 — Queue2 external thunk reachability correction

The dated §22 audit inferred a manager-wide lookup (primary map, then all attached contexts). That interpretation must not be used as current truth.

The current IDB shows `0x00AD0FD0` as a five-byte unconditional JMP to external target `0x61A43F30`, outside the captured PE. NFS13Fix Plus current source `src/vehiclelist_addon.cpp` (blob `88d8dbaa34b80e60c16f010401205a95d0f055a0`) installs a hook at RVA `0x006D0FD0` with `LM_HookCode`, stores the original trampoline, and calls that trampoline from `HookedVehicleResourceQueue2KeyLookup` before an optional donor-key retry. This proves the original detoured entry is invoked; it does not expose the external target's body or lookup scope.

`sub_AD2AC0` calls the Queue2 thunk at `0x00AD2B89` with ECX=this, the context that owns the parent resource/import table. This proves the importing context pointer is passed as an argument. It does **not** prove that the external target searches the owner map, a primary manager map, all attached contexts, or configured fallback contexts.

The bytes after the five-byte JMP at `0x00AD0FD5` are decoded as an unreferenced local code-region candidate (no IDA function boundary and no xrefs to its entry). The bytes look like a local ResourceID lookup at `this+0x198`, followed by a walk of `this+0x16C/+0x170` fallback pointers with candidate-local `AD4810`, state/refcount and mask tests. The unconditional JMP at AD0FD0 does not fall through to these bytes. A branch/tailcall from external target `0x61A43F30` back to AD0FD5 is not present in the captured PE or current IDB xrefs. Treat the adjacent body as a candidate algorithm, not an active Queue2 body.

The separate `ACF810` code region is also not an IDA-defined function and has no xrefs to its entry; do not conflate it with AD0FD5.

The fallback-list construction is independently confirmed:
- static table at `0x010C1AAC), 25 configured group records, stride `0x68), IDs 0..24;
- `record+0x30` supplies ContextId, `record+0x32` supplies count, signed bytes from `record+0x28` supply ordered fallback ContextIds;
- 44 fallback edges resolve and no target ID is missing;
- `AD16A0` allocates 26 context slots of stride `0x210`; `AD4280/AD41D0 → AD3D60` populates them; `AD03D0 → ACFD20 → ACF670` builds the pointer arrays.

A separate active consumer proves the arrays are live: `AD3AD0`, called from `0x0046FAD0` and `0x00477590), reads each context's `+0x16C/+0x170` array during shader initialization, searches for candidate ContextId 20 (`Shaders`), and invokes `AD3550` for the owner context. This proves shader fallback use, not Queue2 fallback use.

Current unresolved work:
1. Trace or recover the external body at `0x61A43F30` to establish Queue2's actual lookup scope.
2. Trace how BNDL ResourceTable stream/category data maps to the `ACFDD0` context ordinal.
3. Identify which BNDL/archive files populate each named resource-context group, then inventory duplicate ResourceIDs within each actual lookup domain.
4. Decode source bytes `record+0x31/+0x33` without inventing their semantics.

No runtime source code, hook, build, BNDL write, local PC scan, deployment, or in-game test was performed during this correction.

## 31-12-2026 — ResourceTable stream-to-context-ordinal mapping

A targeted IDA pass resolved the consumer formula for BNDL ResourceTable context selection:

- The row is 0x48 bytes; BNDL type_id is at row+0x3C and stream is the byte at row+0x43.
- In BNDL_ParseBundleResourceTable_ADEB10, the current bundle descriptor is at parser this+0x12C. Its +0x0C pointer addresses a DWORD mapping table.
- For each row, the parser obtains stream = row[0x43] and reads ordinal = *(DWORD *)(bundleDescriptor+0x0C + stream*4).
- That mapped value is supplied as the third stack argument to ACFDD0. The raw bytes at ACFDD0 begin 8B 44 24 0C; the helper reads [ESP+0x0C], multiplies by 0x210, and adds the context array base at manager+0x10.
- Additional ResourceTable paths AD9910, AD9AA0, and AD9DA0 use the same descriptor+0x0C[stream] mapping.
- Therefore, the stream byte is a mapping-table index, not itself the ContextId, slot ordinal, or BNDL type_id. This is separate from the static 25-group ContextId/fallback table.

Still open: producer of bundleDescriptor+0x0C, the mapping length and actual ordinal values for each BNDL request, and the mapping from those ordinals to named context groups/files. The formula is known; the table source and contents are not.

The Queue2 boundary remains unchanged: AD0FD0 jumps to unmapped external target 0x61A43F30; AD2AC0 passes the importing context in ECX, but the external body's search scope is unavailable. The adjacent local code at AD0FD5 remains an unreferenced candidate, not proven active Queue2 code. Shader initialization AD3AD0 actively consumes the fallback pointers, and Queue3 ADF170 actively consumes the selected context's +0x204 deferred-request gate.

No NFS13Fix runtime source, hooks, build, BNDL writes, local PC scan, deployment, or in-game test was performed.


## 31-12-2026 — Queue3 context gate and deferred BND2 request

The new IDA pass on `ADF170` proves a Queue3 consumer of the per-descriptor context mapping:

- Task descriptor is `this+0x12C`. Its `+0x08` count controls a loop; `+0x0C` is the DWORD context-slot ordinal mapping table. Each mapping entry is passed to `ACFDD0`.
- For each mapped context, ADF170 tests four DWORD statuses in its corresponding 0x60-byte result block, beginning at `+0x10`. The deferred condition is met when any one equals 2 or 3. Meaning of the four status values is still unknown.
- It also checks context byte `+0x204`. The static table producer chain establishes this byte comes from resource-context config row `+0x33), through temporary descriptor byte `+0x54) and `AD3D60)'s 0x58-byte copy.
- If context+0x204 is nonzero and any status is 2/3, ADF170 builds a 0x28-byte request: DWORD[0] opcode 0x0E, DWORD[1] -2, DWORD[2] context identity +0x110, DWORD[3] mapping-entry index, DWORD[4] descriptor flag bit 3. Other words are manager/context/result-block references and remain opaque.
- It calls `AD7CE0`, a five-byte JMP thunk to external target `0x61A45C70), increments pending count and enters state 8 ("Waiting for Defrag to Complete"). State 8 drains completion records, maps the mapping-entry index again through descriptor+0x0C and ACFDD0, then calls `ADBBA0`. Entries not taking this deferred path are finalized directly.
- The body at external target `0x61A45C70` is not present/mapped in the IDB; no allocator/defragmentation semantics are inferred from the thunk.

This proves a Queue3 consumer of descriptor ordinals and context+0x204. It is separate from the proven shader fallback consumer `AD3AD0`, and does **not** prove the Queue2 thunk uses the configured fallback lists. Queue2 `AD0FD0` still jumps to external `0x61A43F30`, which is unmapped in the captured IDB; its search scope remains unknown.

No runtime source edit, hook, build, BNDL write, local PC scan, deployment, or in-game test was performed.
