# Generic Resource Lookup Audit — 2026-12-28

> **Current-state note — 29 December 2026:** this file preserves the chronological first audit and earlier CarSwap hypotheses. For a cold start, read [START HERE](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/START_HERE_NFS13_DONORLESS.md) and [DONORLESS_DEPENDENCY_INVENTORY_2026-12-29.md](DONORLESS_DEPENDENCY_INVENTORY_2026-12-29.md) first. The current Queue2 pair is the full ResourceID split into low/high DWORDs; the old parameter name `resourceType` is misleading. Child lookups are manager-wide (primary map, then all attached contexts), not scoped to the parent resource context. HSM `+0x70` is now identified as `VehiclePaint+0x74` selection GameChangerID, not a generic spawn parameter. The old sections 7–9 / 18–20 are historical CarSwap snapshots. Sections 1–6 and 15–21 are also dated investigation snapshots; later ResourceID, BNDL descriptor and stream-context corrections in §22 and the 2026-12-29 donorless inventory take precedence wherever they differ.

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

The highest-value next step is not editing the JSON parser. It is to finish the mapping from native ResourceID low/high → stream-specific bundle context → type_id-selected handler descriptor → child import lookup, while proving whether parent package/HI-LO context constrains child resolution. This is the prerequisite to a safe generic Resource Resolver.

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


## 22. Static correction — ResourceID pair, BNDL metadata, and stream contexts (2026-12-29)

This section supersedes earlier descriptions of Queue2 as a generic `(key, resourceType)` lookup.

### BND2 resource-table entry layout

The PC retail BND2 resource-table entry is `0x48` bytes. The Maker reader `src/nfs13_addon_maker/bndl.py` decodes:
- `+0x00`: full 64-bit ResourceID;
- `+0x38`: `import_offset` (DWORD);
- `+0x3C`: BNDL `type_id` (DWORD);
- `+0x40`: `import_count` (u16);
- `+0x42`: resource flags (byte);
- `+0x43`: stream (byte).

The native parser `sub_ADEB10` walks these entries at a `0x48` stride. This confirms that BNDL `type_id` is not ResourceID.high32.

### Queue2 ResourceID lookup

- `sub_AD0FD0` receives the full ResourceID low/high DWORD pair. It searches the manager's primary map at `manager+0x198`, then iterates attached bundle contexts (`count=manager+0x16C`, context-pointer array=`manager+0x170`, 4-byte stride). Each context has its own ResourceID map at `context+0x198` and 0x48-byte record array at `context+0x140`.
- `sub_AD4810` searches the sorted pair table for an exact match of both DWORDs.
- `sub_AD27F0` writes ResourceID low/high to runtime record `+0x00/+0x04`, the descriptor value resolved from BNDL `type_id` to record `+0x38`, and BNDL `import_offset` to record `+0x3C`. The original `type_id` is the descriptor-map key, not the value copied to record `+0x3C`.
- Therefore the second Queue2 DWORD in the current `HookedVehicleResourceQueue2KeyLookup` typedef is ResourceID.high32, despite the parameter being named `resourceType`. The sound fallback condition `resourceType==0` is really `ResourceID.high32==0`; the observed Physical root pair is low32 VehicleId / high32 `0x01000002`.

### Stream and nested-import handling

- `sub_ACFDD0` selects one bundle context by index from a table with `0x210`-byte entries.
- In `sub_ADEB10`, the BNDL entry stream byte at `+0x43` is compared with the active stream selection. If they differ, the parser resolves the stream-indexed context via the `sub_ACFDD0` path.
- `sub_AD29C0` takes an import's ResourceID low/high pair and uses its `raw_offset` at import-entry `+0x08` to relocate the referring chunk. The high bit selects an 8-byte handle slot; the regular branch writes the resolved pointer form.
- `sub_ACFDE0` searches an 8-byte key/value table (count `+0x04`, pointer `+0x08`, stride 8). Its first callsite in `sub_ADEB10` at `0x00ADECDE` passes the BNDL row `type_id` (`row+0x3C`); that returned value becomes parser-input `+0x2C` and is copied by `sub_AD27F0` to runtime record `+0x38`. The second callsite at `0x00ADEDC6` passes constant `0x20`; its returned descriptor's `+0x28` member becomes parser-input `+0x18` and is copied to runtime record `+0x18`. The descriptor structures and consumers of record `+0x18/+0x38` still need decoding.
- The code establishes stream-to-context selection, type_id→descriptor lookup into record `+0x38`, the special 0x20 descriptor member→record `+0x18`, import_offset→record `+0x3C`, and import-handle relocation. It does not establish the descriptor structures' semantic names/consumers, the complete HI/LO selection policy, or durable package ownership across asynchronous child lookups.

**Next static action:** open the archived full `NFS13_dump.exe` and inspect the registry at `0x00F90D60` to enumerate BNDL `type_id`→handler entries and their `handler+0x1C` implementations for GenesysObject, Model, ConvexHull and VehicleSound. Child lookup is already proven manager-wide; enforce global package-owned ResourceID uniqueness or design explicit context-aware resolution before implementing runtime routing.
### 22.1 Handler descriptor dispatch and chunk allocation (2026-12-29)

- `sub_ACFE80` (`0x00ACFE80`) iterates attached bundle contexts, selects resource records with state byte `2`, reads the type-handler pointer from `record+0x38`, and checks `handler+0x24 == 1`. When enabled, it calls handler vtable slot `+0x1C` with `record+0x28` (the first chunk data buffer) and the caller's extra argument. The only direct callsite to this dispatcher in the scanned `.text` is `0x0086CFB9`, inside the function at `0x0086CF80`.
- Cleanup calls the same handler vtable slot `+0x18` with `record+0x28`. This is visible in `sub_AD2710` (`0x00AD2710`), `sub_AD0E50` (`0x00AD0E50`) and other context teardown paths. Current evidence therefore supports an interface with `+0x1C` as the processing/dispatch method and `+0x18` as the cleanup method; the handler class and public method names remain unknown.
- `sub_AD27F0` copies the descriptor chosen from BNDL `type_id` into `record+0x38`. Thus type_id selects the resource-type handler object, not just a BNDL metadata number.
- The special `sub_ACFDE0(0x20)` result contributes its member `+0x28` to `record+0x18`. `sub_AD2650` (`0x00AD2650`) then processes four chunk buffers (sizes in record `+0x08/+0x0C/+0x10/+0x14`) and calls `sub_AD1AC0` (`0x00AD1AC0`) for each. It passes `record+0x18` as the third allocation argument.
- At the start of `sub_AD1AC0`, that third argument is used in `(size + alignment - 1) & ~(alignment - 1)` before the allocator path is selected. This strongly indicates that record `+0x18` supplies an allocation alignment/granularity value. The exact Genesys field name and the supported value set are not established; the allocator has a separate path for values `<= 0x10`.

### 22.2 Nested import materialization (2026-12-29)
### 22.3 Child ResourceID lookup scope and package isolation (2026-12-29)

`sub_AD2AC0` resolves each import child by calling `sub_AD0FD0` with the resource-manager pointer, the child ResourceID low/high pair and output/lookup parameters. It does not pass the parent resource context as an input constraint.

`sub_AD0FD0` performs this lookup in the following order:
1. Search the primary ResourceID map at `manager+0x198`.
2. If absent, read attached context count from `manager+0x16C` and context pointers from `manager+0x170 + index*4`.
3. Search each attached context's ResourceID map at `context+0x198` and its record table at `context+0x140 + recordIndex*0x48`.
4. On success, return the matched record and write the matched context pointer through an output parameter. That is an output describing the selected record's owner; it does not restrict the search to the parent.

**Conclusion:** the native import materializer is manager-wide. It can resolve a child from the primary map or any attached context. If two package-owned graphs publish the same full 64-bit ResourceID, whichever matching context is found first can satisfy the lookup. No actual collision was demonstrated, but the code path permits aliasing.

**Donorless isolation rule:** all package-owned full ResourceIDs must be unique across every installed/attached ADDON graph (not merely within one HI/LO pair), unless the runtime is redesigned to carry explicit package/context ownership through every child lookup. Game-global shared resources may intentionally be referenced by multiple packages, but must be classified as approved shared dependencies and resolved deliberately rather than by accidental first-match collision.

### 22.4 Registry object source and data-dump boundary (2026-12-29)

`sub_ADEB10` loads the object at `loader+0x4C` before the `sub_ACFDE0` descriptor lookups. The same pointer is passed by `sub_ADF170` at direct callsite `0x00ADF1EB` to `sub_AD67C0`, whose fields `+0x18/+0x1C` and `+0x28/+0x2C` implement a 64-bit current/next sequence allocator. The object therefore combines the `type_id` lookup table used by `sub_ACFDE0` with sequence state; its concrete class name is not proven.

A constructor/setup function `sub_410820` (`0x00410820`), called by `sub_40F310` at `0x0040F38E`, writes the shared address `0x00F90D60` into the constructed object's `+0x4C`. This is the global registry address subsequently consumed through `loader+0x4C` in the resource parsing path. The table contents and handler vtable pointers at `0x00F90D60` are outside the captured `.text` dump, so the per-type entries cannot be enumerated from that dump alone.

The complete unpacked executable dump `NFS13_dump.exe` is present in `treizederfer-web/dumps-and-other-files` (blob SHA `730eb908cb730cde52ae6d102c2240b1e38d66b9`, 14,529,536 bytes). It is the next static source to inspect for the global registry at `0x00F90D60`; do not add diagnostic hooks or run the game to recover this static table.

**Updated next static action:** open the archived full `NFS13_dump.exe` in IDA and inspect `0x00F90D60`: enumerate the BNDL `type_id`→handler entries, then resolve handler vtable slots `+0x1C` for GenesysObject (`0x015`), Model (`0x051`), ConvexHull (`0x303`) and VehicleSound (`0x207`). Also record the registry's sequence allocator fields without assigning an unproven class name. Keep runtime code unchanged.


- `sub_AD2AC0` (`0x00AD2AC0`) iterates attached contexts and their resource records with state flag bit `2` set. Per-context import counts are read from `context+0x160[index]`.
- For each resource record, the import table begins at `record+0x28 + record+0x3C` (chunk-data buffer plus the BNDL `import_offset` copied into record `+0x3C`). Each serialized import entry is 16 bytes; ResourceID low/high are at `+0x00/+0x04`, `raw_offset` at `+0x08`.
- Each child is resolved by calling `sub_AD0FD0` with its full ResourceID low/high pair. If `raw_offset` has the high bit set, the routine patches an 8-byte handle slot in the parent chunk buffer; otherwise it writes the child record's chunk-data pointer (`childRecord+0x28`) into a 4-byte pointer slot.
- This proves that root loading is followed by explicit child import materialization. The lookup is made through the resource manager and its attached contexts; the inspected call shape does not yet prove whether a child must resolve from the same package/variant as its parent or may resolve from another attached context. That is a key donorless isolation question.
