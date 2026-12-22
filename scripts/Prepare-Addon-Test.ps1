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

Write-Host ''
Write-Host "ADDON test bundle pair prepared for ID $AddonId."
Write-Host "This is a cloned model proof: the in-game name/icon/metadata will still match donor $DonorId."
