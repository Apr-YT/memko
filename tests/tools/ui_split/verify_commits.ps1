# verify_commits.ps1 - per-commit standalone build + function-body equivalence check.
#
# For every commit between -BaseSha and -HeadSha: export the tree to a temp
# directory, run scripts\build_ui.bat there on its own, then diff the function
# bodies against the baseline `5dac5d1:ui/main.cpp` with func_hash.py.
#
# Nothing is written inside the repo; trees and summaries go to -OutDir
# (default: $env:TEMP\ui_split_verify).
#
# Usage (from repo root):
#   pwsh tests/tools/ui_split/verify_commits.ps1
#   pwsh tests/tools/ui_split/verify_commits.ps1 -BaseSha 5dac5d1 -HeadSha HEAD
#
# Exit code: 0 = all commits build and match, 1 = any failure.

[CmdletBinding()]
param(
    [string]$RepoRoot = "",
    [string]$BaseSha = "5dac5d1",
    [string]$HeadSha = "HEAD",
    [string]$OutDir = "",
    [string]$Python = "python",
    [string]$MingwBin = "D:\Kiln\mingw64\bin",
    [switch]$KeepTrees
)

$ErrorActionPreference = "Stop"

if (-not $RepoRoot) {
    $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
}
if (-not $OutDir) {
    $OutDir = Join-Path $env:TEMP "ui_split_verify"
}
$ToolDir = $PSScriptRoot

if (Test-Path $MingwBin) {
    $env:PATH = "$MingwBin;$env:PATH"
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$treeRoot = Join-Path $OutDir "trees"
$artDir = Join-Path $OutDir "commits"
New-Item -ItemType Directory -Force -Path $treeRoot | Out-Null
New-Item -ItemType Directory -Force -Path $artDir | Out-Null

$log = git -C $RepoRoot log --format="%h%x09%s" "$BaseSha..$HeadSha"
if (-not $log) {
    Write-Host "no commits in $BaseSha..$HeadSha"
    exit 2
}

$results = @()
$failures = 0

foreach ($entry in $log) {
    $parts = $entry -split "`t", 2
    $sha = $parts[0]
    $msg = if ($parts.Count -gt 1) { $parts[1] } else { "" }
    $tree = Join-Path $treeRoot $sha
    New-Item -ItemType Directory -Force -Path $tree | Out-Null

    $zip = Join-Path $artDir "$sha.zip"
    git -C $RepoRoot archive --format=zip -o $zip $sha
    Expand-Archive -LiteralPath $zip -DestinationPath $tree -Force

    $buildLog = Join-Path $artDir "$sha-build.log"
    $buildRc = 0
    cmd /c "`"$tree\scripts\build_ui.bat`" 2>&1" | Tee-Object $buildLog
    $buildRc = $LASTEXITCODE

    $diffJson = Join-Path $artDir "$sha-func-diff.json"
    & $Python (Join-Path $ToolDir "func_hash.py") diff --root $RepoRoot `
        --before "$BaseSha`:ui/main.cpp" --after (Join-Path $tree "ui") `
        --json $diffJson
    $funcRc = $LASTEXITCODE

    $diff = Get-Content $diffJson -Raw | ConvertFrom-Json
    $row = [ordered]@{
        sha            = $sha
        message        = $msg
        build_rc       = $buildRc
        func_before    = $diff.before_count
        func_after     = $diff.after_count
        missing        = @($diff.missing).Count
        extra          = @($diff.extra).Count
        hash_mismatch  = @($diff.mismatch).Count
        func_rc        = $funcRc
    }
    $results += $row
    if ($buildRc -ne 0 -or $funcRc -ne 0 -or $row.missing -ne 0 -or `
        $row.extra -ne 0 -or $row.hash_mismatch -ne 0) {
        $failures++
    }
    Write-Host ("DONE {0} build={1} func={2} missing={3} extra={4} mismatch={5}" -f `
        $sha, $buildRc, $funcRc, $row.missing, $row.extra, $row.hash_mismatch)

    if (-not $KeepTrees) {
        Remove-Item -Recurse -Force $tree -ErrorAction SilentlyContinue
    }
}

$summary = [ordered]@{
    base_sha    = $BaseSha
    head_sha    = $HeadSha
    total       = $results.Count
    failures    = $failures
    results     = $results
}
$summary | ConvertTo-Json -Depth 5 | Set-Content `
    (Join-Path $artDir "commits-summary.json")

Write-Host ""
Write-Host ("commits={0} failures={1}" -f $results.Count, $failures)
foreach ($r in $results) {
    Write-Host ("  {0} build={1} missing={2} extra={3} mismatch={4}" -f `
        $r.sha, $r.build_rc, $r.missing, $r.extra, $r.hash_mismatch)
}

if ($failures -gt 0) {
    exit 1
}
exit 0
