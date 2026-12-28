# Dynamic ADDON definitions (`addon.json`)

NFS13Fix reads one definition from each immediate child folder of
`<game>\mods` that contains an `addon.json`. The loader reads files at
startup; restart the game after adding or editing a definition.

## Schema version 1

```json
{
  "schemaVersion": 1,
  "vehicleId": 2000000003,
  "donorVehicleId": 435169,
  "manufacturerId": 126418,
  "model": "Skyline 2027",
  "description": "Optional menu description",
  "year": 2027,
  "displayStats": {
    "powerHp": 480,
    "topSpeedKmh": 290,
    "acceleration0to100": 4.1,
    "rollout": {
      "acceleration": 5.8,
      "topSpeed": 5.2,
      "control": 5.6,
      "strength": 4.2,
      "offroad": 4.0,
      "drift": 5.0,
      "nitrous": 5.0
    }
  }
}
```

Required fields: `vehicleId`, `donorVehicleId`, `manufacturerId`, and
`model`. Vehicle IDs must be positive signed 32-bit integers and, in the
current VehicleList implementation, must be greater than the final vanilla
vehicle ID. `donorVehicleId` must identify a playable donor entry in the
vanilla VehicleList.

`manufacturerName` is optional and is intended for a custom manufacturer
that does not already exist in the game's native ManufacturerList. For a
native manufacturer such as Nissan, provide its native `manufacturerId` and
omit `manufacturerName`. Multiple ADDONs sharing a custom manufacturer ID
must use exactly the same `manufacturerName`.

`displayStats` changes the VehicleList/EasyDrive display data only; it does
not change engine power, torque, gearing, mass, tyres, brakes, or aerodynamic
physics in the BNDL. Top speed is converted from km/h to the game's mph field.
The game's acceleration field is one scalar value; `acceleration0to100` is
currently copied as display metadata and is not converted into a physically
measured 0–60 mph time. Rollout values are each in the range 0–10.

The current parser accepts up to 256 definitions. The game's EasyDrive
candidate table has a separate finite capacity, so the number that can be
offered for direct CarSwap can be lower depending on native candidates.

## Migrating the two in-game test ADDONs

Run from the NFS13Fix repository after the dynamic-loader build is deployed:

```powershell
.\scripts\Migrate-TestAddons-To-Json.ps1 -GameDir "D:\EA\Need for Speed(TM) Most Wanted"
```

The migration script only adds the two `addon.json` files after verifying
that both existing HI and LO bundles are present. It does not modify any BNDL
or language bundle and makes a timestamped backup if `-Force` replaces an
existing JSON file.

## Localization status

The loader assigns deterministic StringIds and creates stable UTF-16 resolver
records for manufacturer, model, and description text. The source now hooks
the native EasyDrive name-sort comparators; when the game's text-resolver
singleton has been published, the hook reads its vtable slot +4 and overrides
only IDs owned by ADDON JSON definitions. Native StringIds continue through
the original resolver.

The hook is implemented in source but has **not yet been compiled or verified
in-game**. Keep the existing language-bundle overrides until both test cars
display their custom manufacturer/model names correctly in Solo EasyDrive.

## Build and runtime validation status

The Windows x86 GitHub Actions build completed successfully for commit
`09b22fd4f1e1038d444e02cd5065fd18f5fab4ed` (workflow run #3). The produced
artifact is `NFS13Fix.asi`, a PE32 Intel i386 ASI.

SHA-256 of the extracted ASI:
`746a5ec5fe606540a8be7676e4a01e0c39920f3ab5ce21f10de05cc5537406d0`.

The dynamic loader and LocalisedText resolver have not yet been validated
in-game. Keep the existing language-bundle overrides until both test cars
display their intended manufacturer/model labels and can be selected in Solo
Free Roam. Validate TEST CAR 1 and TEST CAR 2 before migrating the Skyline
2027.

## Architectural direction: standalone package contract

This file documents the **current legacy schema v1**, not the final universal ADDON package format.

The agreed target is a declarative, versioned package consumed by a generic Package Registry and Resource Resolver. New packages must eventually contain their own mandatory vehicle resources and HI/LO bundles, with only explicitly documented game-shared dependencies. A native donor must not be required to provide physics, model, collision, audio or other vehicle-owned resources.

**Do not treat donorVehicleId as optional in the current parser yet.** The current runtime still copies native VehicleList row data from a playable donor and contains resource-key retry paths that query donor resources after an ADDON lookup misses. Making the field optional before those paths are replaced would create a manifest that parses but is not truly standalone.

The next manifest version is intentionally not frozen here. Its fields depend on the completed runtime lookup audit, especially the mapping between vehicle/package context, 32-bit native lookup keys, typed 64-bit BNDL ResourceIDs, streams and HI/LO variants. Any example schema v2 in the architecture document is illustrative only.

See [Generic ADDON Runtime Architecture](GENERIC_ADDON_RUNTIME_ARCHITECTURE.md) for the accepted target, current code audit, migration sequence and donorless acceptance criteria.


## Migration target — addon.json v2 (not yet implemented)

The JSON example and required fields above describe the current **legacy schema v1**. The production parser currently accepts only schemaVersion 1 and requires `donorVehicleId`; this remains necessary while the runtime clones a native VehicleList row and contains donor resource/metadata/CarSwap paths.

The target v2 manifest is a standalone package contract and must **not** require or use `donorVehicleId`. It will describe package identity, vehicle/manufacturer metadata, relative HI/LO bundle paths, resource catalog, explicitly approved shared dependencies, runtime capabilities and SHA-256 integrity records. ResourceID values use 16-character hexadecimal strings to preserve all 64 bits.

Do not treat this target as a released format and do not merely make `donorVehicleId` optional in v1. NFS13Fix Plus must first resolve all mandatory resources and native metadata from the package or documented shared resources, and create its native list records without copying vehicle-specific data from a donor. The v1 parser remains a migration/compatibility path until that complete runtime is validated.

Canonical roadmap and acceptance criteria: [MASTER_SPEC_NFS13_ADDON_PLATFORM.md](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/MASTER_SPEC_NFS13_ADDON_PLATFORM.md).
