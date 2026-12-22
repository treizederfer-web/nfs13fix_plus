[CmdletBinding()]
param(
    [string]$RepoPath = 'D:\EA\mw2012-decomp\NFS13Fix',
    [string]$Branch = 'main'
)

$ErrorActionPreference = 'Stop'

function ConvertTo-WindowsCommandLineArgument {
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Argument)

    # Quote one argument using the Windows CRT command-line escaping rules.
    if ($Argument.Length -gt 0 -and $Argument -notmatch '[\s"]') {
        return $Argument
    }

    $builder = New-Object System.Text.StringBuilder
    [void]$builder.Append('"')
    $backslashes = 0

    foreach ($character in $Argument.ToCharArray()) {
        if ($character -eq [char]92) {
            $backslashes++
            continue
        }

        if ($character -eq '"') {
            if ($backslashes -gt 0) {
                [void]$builder.Append([string]::new([char]92, (2 * $backslashes + 1)))
            }
            else {
                [void]$builder.Append([char]92)
            }
            [void]$builder.Append('"')
        }
        else {
            if ($backslashes -gt 0) {
                [void]$builder.Append([string]::new([char]92, $backslashes))
            }
            [void]$builder.Append($character)
        }
        $backslashes = 0
    }

    if ($backslashes -gt 0) {
        [void]$builder.Append([string]::new([char]92, (2 * $backslashes)))
    }
    [void]$builder.Append('"')
    return $builder.ToString()
}

function Invoke-GitProcess {
    param([Parameter(Mandatory = $true)][string[]]$GitArgs)

    # Do not invoke git with PowerShell's native-command pipeline: depending on
    # the PowerShell version, stderr records can become terminating errors under
    # ErrorActionPreference=Stop even when git exits successfully.
    $gitCommand = Get-Command git -CommandType Application -ErrorAction Stop |
        Select-Object -First 1
    $startInfo = New-Object System.Diagnostics.ProcessStartInfo
    $startInfo.FileName = $gitCommand.Source
    $startInfo.WorkingDirectory = $RepoPath
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    $quotedArgs = foreach ($argument in $GitArgs) {
        ConvertTo-WindowsCommandLineArgument -Argument ([string]$argument)
    }
    $startInfo.Arguments = $quotedArgs -join ' '

    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $startInfo
    try {
        if (-not $process.Start()) {
            throw 'Could not start git.exe.'
        }

        # Read both redirected streams asynchronously to avoid pipe deadlocks.
        $stdoutTask = $process.StandardOutput.ReadToEndAsync()
        $stderrTask = $process.StandardError.ReadToEndAsync()
        $process.WaitForExit()
        $stdout = $stdoutTask.GetAwaiter().GetResult()
        $stderr = $stderrTask.GetAwaiter().GetResult()

        return [pscustomobject]@{
            ExitCode = $process.ExitCode
            Output = $stdout.Trim()
            Error = $stderr.Trim()
        }
    }
    finally {
        $process.Dispose()
    }
}

function Invoke-Git {
    param([Parameter(Mandatory = $true)][string[]]$GitArgs)

    $result = Invoke-GitProcess -GitArgs $GitArgs
    if ($result.ExitCode -ne 0) {
        $rendered = $GitArgs -join ' '
        $details = (@($result.Output, $result.Error) |
            Where-Object { -not [string]::IsNullOrWhiteSpace([string]$_) }) -join ' | '
        throw ('git {0} failed (exit {1}): {2}' -f $rendered, $result.ExitCode, $details)
    }

    if ($result.Error) {
        Write-Verbose $result.Error
    }
    return $result.Output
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
$trackedDiff = Invoke-GitProcess -GitArgs @('diff', '--quiet', 'HEAD', '--')
$trackedDiffExit = $trackedDiff.ExitCode
if ($trackedDiffExit -eq 1) {
    $trackedStatus = Invoke-Git -GitArgs @('status', '--short', '--untracked-files=no')
    Write-Host $trackedStatus -ForegroundColor Yellow
    throw 'Tracked local changes detected. Commit or stash them before updating; tracked work will not be overwritten.'
}
if ($trackedDiffExit -ne 0) {
    $details = $trackedDiff.Error
    throw ('git diff failed with exit code {0}: {1}' -f $trackedDiffExit, $details)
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
