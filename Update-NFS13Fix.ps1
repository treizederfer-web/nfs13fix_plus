[CmdletBinding()]
param(
    [string]$RepoPath = 'D:\EA\mw2012-decomp\NFS13Fix',
    [string]$Branch = 'main'
)

$ErrorActionPreference = 'Stop'

function Invoke-Git {
    param([Parameter(Mandatory = $true)][string[]]$GitArgs)

    $output = & git -C $RepoPath @GitArgs 2>&1
    $exitCode = $LASTEXITCODE
    if ($exitCode -ne 0) {
        $rendered = $GitArgs -join ' '
        throw ('git {0} failed (exit {1}): {2}' -f $rendered, $exitCode, ($output -join ' | '))
    }
    return (($output | Out-String).Trim())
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

$status = Invoke-Git -GitArgs @('status', '--porcelain')
if ($status) {
    Write-Host $status -ForegroundColor Yellow
    throw 'Local changes detected. Commit or stash them before updating; this script will not overwrite local work.'
}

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

Invoke-Git -GitArgs @('merge', '--ff-only', $remoteName) | Out-Null
Invoke-Git -GitArgs @('submodule', 'update', '--init', '--recursive') | Out-Null

$commit = Invoke-Git -GitArgs @('log', '-1', '--format=%h %s')
Write-Host ('Updated successfully: {0}' -f $commit) -ForegroundColor Green
Write-Host 'No build or deployment was performed. Build and deploy separately when you are ready.' -ForegroundColor Cyan
