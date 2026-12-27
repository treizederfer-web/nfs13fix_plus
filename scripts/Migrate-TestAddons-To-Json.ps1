[CmdletBinding()]
param(
    [string]$GameDir = "D:\EA\Need for Speed(TM) Most Wanted",
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$utf8NoBom = [System.Text.UTF8Encoding]::new($false)

$profiles = @(
    @{
        Folder = "ADDON_TEST_2000000001"
        VehicleId = 2000000001
        Hi = "VEH_2000000001_HI.BNDL"
        Lo = "VEH_2000000001_LO.BNDL"
        Json = @'
{
  "schemaVersion": 1,
  "vehicleId": 2000000001,
  "donorVehicleId": 435169,
  "manufacturerId": 2130706433,
  "manufacturerName": "TEST MANUFACTURER",
  "model": "TEST CAR",
  "description": "NFS13Fix add-on vehicle test"
}
'@
    },
    @{
        Folder = "ADDON_TEST_2000000002"
        VehicleId = 2000000002
        Hi = "VEH_2000000002_HI.BNDL"
        Lo = "VEH_2000000002_LO.BNDL"
        Json = @'
{
  "schemaVersion": 1,
  "vehicleId": 2000000002,
  "donorVehicleId": 435169,
  "manufacturerId": 126418,
  "model": "TEST CAR 2",
  "description": "NFS13Fix second add-on vehicle test",
  "displayStats": {
    "powerHp": 2978,
    "topSpeedKmh": 503.17,
    "rollout": {
      "acceleration": 10,
      "topSpeed": 10,
      "control": 9.5,
      "strength": 9,
      "offroad": 1,
      "drift": 8,
      "nitrous": 0
    }
  }
}
'@
    }
)

if (-not (Test-Path -LiteralPath $GameDir -PathType Container)) {
    throw "Game directory not found: $GameDir"
}
$modsDir = Join-Path $GameDir "mods"
if (-not (Test-Path -LiteralPath $modsDir -PathType Container)) {
    throw "mods directory not found: $modsDir. This migration will not create empty test folders."
}

foreach ($profile in $profiles) {
    $folder = Join-Path $modsDir $profile.Folder
    if (-not (Test-Path -LiteralPath $folder -PathType Container)) {
        throw "Expected existing ADDON bundle folder not found: $folder"
    }

    foreach ($bundle in @($profile.Hi, $profile.Lo)) {
        $bundlePath = Join-Path $folder $bundle
        if (-not (Test-Path -LiteralPath $bundlePath -PathType Leaf)) {
            throw "Required BNDL missing; refusing partial migration: $bundlePath"
        }
    }

    $jsonPath = Join-Path $folder "addon.json"
    if ((Test-Path -LiteralPath $jsonPath -PathType Leaf) -and -not $Force) {
        $existing = [System.IO.File]::ReadAllText($jsonPath)
        if ($existing.Trim() -ne $profile.Json.Trim()) {
            throw "An existing addon.json differs from the migration profile. Review it or rerun with -Force: $jsonPath"
        }
        Write-Host "[OK] $($profile.Folder): addon.json already matches."
        continue
    }

    if (Test-Path -LiteralPath $jsonPath -PathType Leaf) {
        $stamp = Get-Date -Format "yyyyMMdd_HHmmss"
        $backup = "$jsonPath.bak_$stamp"
        Copy-Item -LiteralPath $jsonPath -Destination $backup
        Write-Host "[BACKUP] $backup"
    }

    [System.IO.File]::WriteAllText($jsonPath, $profile.Json.Trim() + [Environment]::NewLine, $utf8NoBom)
    Write-Host "[OK] $($profile.Folder): wrote addon.json for vehicle $($profile.VehicleId)"
}

Write-Host ""
Write-Host "Migration complete. No BNDL or UI\LANGUAGE files were modified."
Write-Host "Restart the game after installing a build that supports the runtime addon.json registry."
