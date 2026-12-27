param(
    [string]$GameDir = 'D:\EA\Need for Speed(TM) Most Wanted',
    [uint32]$DonorId = 435169,
    [uint32]$AddonId = 2000000001
)

$ErrorActionPreference = 'Stop'
$ModsDir = Join-Path $GameDir 'mods'
if (-not (Test-Path -LiteralPath $ModsDir -PathType Container)) {
    throw "Dossier mods introuvable : $ModsDir"
}

$TargetDir = Join-Path $ModsDir ("ADDON_TEST_{0}" -f $AddonId)
New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null

foreach ($kind in @('HI', 'LO')) {
    $sourceName = "VEH_{0}_{1}.BNDL" -f $DonorId, $kind
    $matches = @(Get-ChildItem -LiteralPath $ModsDir -File -Recurse -Filter $sourceName)
    if ($matches.Count -eq 0) {
        $gameVehicles = Join-Path $GameDir ("VEHICLES\{0}" -f $sourceName)
        if (Test-Path -LiteralPath $gameVehicles -PathType Leaf) {
            $source = Get-Item -LiteralPath $gameVehicles
        } else {
            throw "Bundle source introuvable : $sourceName (recherche récursive dans mods et VEHICLES)."
        }
    } else {
        $source = $matches[0]
    }

    $destination = Join-Path $TargetDir ("VEH_{0}_{1}.BNDL" -f $AddonId, $kind)
    Copy-Item -LiteralPath $source.FullName -Destination $destination -Force
    Write-Host ("{0} -> {1}" -f $source.FullName, $destination)
}

# Add localized labels for TEST MANUFACTURER, TEST CAR, and the SWAP CAR child.
# The patcher writes only below mods; original UI\LANGUAGE bundles stay untouched.
$LanguagePatcher = Join-Path $PSScriptRoot 'Patch-AddonLanguage.py'
if (-not (Test-Path -LiteralPath $LanguagePatcher -PathType Leaf)) {
    throw "Patcher de langue introuvable : $LanguagePatcher"
}
$Python = Get-Command python -ErrorAction SilentlyContinue
if (-not $Python) {
    throw 'Python 3 est requis pour modifier les bundles LocalisedText.'
}

& $Python.Source $LanguagePatcher --game-dir $GameDir --mods-dir $ModsDir --addon-folder (Split-Path -Leaf $TargetDir)
if ($LASTEXITCODE -ne 0) {
    throw "Échec de préparation des chaînes de langue (exit code $LASTEXITCODE)."
}

Write-Host ''
Write-Host "ADDON test bundle pair and language overrides prepared for ID $AddonId."
Write-Host "Vehicle model donor: $DonorId"
$VehicleLabel = if ($AddonId -eq 2000000002) { 'TEST CAR 2' } else { 'TEST CAR' }
Write-Host "Vehicle label: $VehicleLabel"
Write-Host "Manufacturer label: TEST MANUFACTURER"
Write-Host "EasyDrive child action: SWAP CAR"
Write-Host 'Original game bundles were not modified.'
