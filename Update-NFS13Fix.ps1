[CmdletBinding()]
param(
    [string]$RepoPath = 'D:\EA\mw2012-decomp\NFS13Fix',
    [string]$Branch = 'main'
)

$ErrorActionPreference = 'Stop'

function Invoke-Git {
    param([Parameter(Mandatory = $true)][string[]]$GitArgs)

    # Git writes normal fetch/push-style status messages to stderr even when it
    # succeeds. Capture stderr separately so PowerShell does not turn it into a
    # NativeCommandError when ErrorActionPreference is Stop.
    $stderrFile = [System.IO.Path]::GetTempFileName()
    try {
        $output = & git -C $RepoPath @GitArgs 2> $stderrFile
        $exitCode = $LASTEXITCODE
        $stderr = ''
        if (Test-Path -LiteralPath $stderrFile) {
            $stderr = [System.IO.File]::ReadAllText($stderrFile).Trim()
        }

        if ($exitCode -ne 0) {
            $rendered = $GitArgs -join ' '
            $details = (@($output) + @($stderr) | Where-Object { -not [string]::IsNullOrWhiteSpace([string]$_) }) -join ' | '
            throw ('git {0} failed (exit {1}): {2}' -f $rendered, $exitCode, $details)
        }

        if ($stderr) {
            Write-Verbose $stderr
        }
        return (($output | Out-String).Trim())
    }
    finally {
        Remove-Item -LiteralPath $stderrFile -Force -ErrorAction SilentlyContinue
    }
}

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    throw 'Git was not found. Install Git for Windows and reopen PowerShell.'
}
if (-not (Test-Path -LiteralPath $RepoPath -PathType Container)) {
    throw ('Repository directory not found: {0}' -f $RepoPath)
}

$repoRoot = Invoke-Git -GitArgs @('rev-parse', '--show-toplevel')
$origin = Invoke-Git -GitArgs @('remote', 'get-url', 'origin')
if ($origin -notmatch 'github\.com[:/]treizederfer-web/nfs13fix_plus(?:\.git)?$') {
    throw ('The origin remote does not point to treizederfer-web/nfs13fix_plus: {0}' -f $origin)
}

# Refuse changes to tracked files, but allow unrelated untracked research scripts,
# dumps and archives to remain in the working tree.
$trackedDiff = & git -C $RepoPath diff --quiet HEAD --
$trackedDiffExit = $LASTEXITCODE
if ($trackedDiffExit -eq 1) {
    $trackedStatus = Invoke-Git -GitArgs @('status', '--short', '--untracked-files=no')
    Write-Host $trackedStatus -ForegroundColor Yellow
    throw 'Tracked local changes detected. Commit or stash them before updating; tracked work will not be overwritten.'
}
if ($trackedDiffExit -ne 0) {
    throw ('git diff failed with exit code {0}.' -f $trackedDiffExit)
}

$untrackedText = Invoke-Git -GitArgs @('ls-files', '--others', '--exclude-standard')
$untrackedPaths = @($untrackedText -split "\r?\n" | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })

Write-Host ('Repository: {0}' -f $repoRoot) -ForegroundColor Cyan
Write-Host ('Remote:     {0}' -f $origin) -ForegroundColor Cyan
Write-Host ('Branch:     {0}' -f $Branch) -ForegroundColor Cyan

Invoke-Git -GitArgs @('fetch', '--prune', 'origin') | Out-Null

$localBranch = Invoke-Git -GitArgs @('branch', '--show-current')
if ($localBranch -ne $Branch) {
    throw ('You are on branch "{0}", not "{1}". Switch to the target branch first or pass -Branch.' -f $localBranch, $Branch)
}

$remoteName = 'origin/' + $Branch
$head = Invoke-Git -GitArgs @('rev-parse', 'HEAD')
$base = Invoke-Git -GitArgs @('merge-base', 'HEAD', $remoteName)
if ($base -ne $head) {
    throw 'Local branch has commits not present on origin or has diverged. This updater only performs safe fast-forward updates.'
}

# Only stop for an untracked path if an incoming tracked path would occupy the
# same path, or a parent/child path that cannot coexist in the filesystem.
$incomingText = Invoke-Git -GitArgs @('diff', '--name-only', 'HEAD', $remoteName)
$incomingPaths = @($incomingText -split "\r?\n" | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
$conflicts = @()

foreach ($localPath in $untrackedPaths) {
    $localNormalized = $localPath.Replace('\', '/').TrimEnd('/')
    foreach ($incomingPath in $incomingPaths) {
        $incomingNormalized = $incomingPath.Replace('\', '/').TrimEnd('/')
        if (
            [string]::Equals($localNormalized, $incomingNormalized, [StringComparison]::OrdinalIgnoreCase) -or
            $incomingNormalized.StartsWith($localNormalized + '/', [StringComparison]::OrdinalIgnoreCase) -or
            $localNormalized.StartsWith($incomingNormalized + '/', [StringComparison]::OrdinalIgnoreCase)
        ) {
            $conflicts += $localPath
            break
        }
    }
}

if ($conflicts.Count -gt 0) {
    Write-Host 'These untracked files conflict with incoming repository paths:' -ForegroundColor Yellow
    $conflicts | Sort-Object -Unique | ForEach-Object { Write-Host ('  ' + $_) -ForegroundColor Yellow }
    throw 'Move or rename only the conflicting files above, then run the updater again. No local files were deleted.'
}

if ($untrackedPaths.Count -gt 0) {
    Write-Host ('Preserving {0} unrelated untracked file(s).' -f $untrackedPaths.Count) -ForegroundColor DarkCyan
}

Invoke-Git -GitArgs @('merge', '--ff-only', $remoteName) | Out-Null
Invoke-Git -GitArgs @('submodule', 'update', '--init', '--recursive') | Out-Null

$commit = Invoke-Git -GitArgs @('log', '-1', '--format=%h %s')
Write-Host ('Updated successfully: {0}' -f $commit) -ForegroundColor Green
Write-Host 'No build or deployment was performed. Build and deploy separately when you are ready.' -ForegroundColor Cyan
