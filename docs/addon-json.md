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

## Runtime validation status

The source changes are committed, but this refactor has not yet been compiled
or tested in-game. Validate both test vehicles before using this format for
the Skyline 2027.