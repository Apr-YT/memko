# run_one_test.ps1 - 单跑一个 PC 单测：按 run_tests.bat 里的同一条 gcc 命令编译并运行
#
# 背景（2026-12-06）：改一个测试只想看它过不过，却要整跑 run_tests.bat（~20 个编译
# 单元 + 全量执行），一轮两分钟；手工拼 gcc 又两次拼错（漏 -I . 找不到 cJSON.h、
# 漏 stdio.h），且崩溃时表现为「无输出 + 退出码看起来是 0」——那是 cmd 的
# %ERRORLEVEL% 判错，实际 0xC0000005。本脚本的编译命令直接从 run_tests.bat 解析，
# 不复制参数表，所以永不会和权威脚本漂移；退出码按 32 位无符号解码，失败给 gdb 回溯。
#
# 用法:
#   pwsh -NoProfile -File scripts\run_one_test.ps1 test_search          # 编译 + 运行
#   pwsh -NoProfile -File scripts\run_one_test.ps1 test_aob -NoBuild    # 只跑已有的 exe
#   pwsh -NoProfile -File scripts\run_one_test.ps1 test_search -Diagnose # -g -O0 + gdb bt
#
# 退出码: 0=通过, 1=编译失败/找不到构建命令, 2=测试失败

param(
    [Parameter(Mandatory = $true)][string]$Test,
    [switch]$NoBuild,
    [switch]$NoRun,
    [switch]$Diagnose
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bat = Join-Path $Root 'tests\unit\run_tests.bat'
$ExeRel = "build\pc\$Test.exe"
$Exe = Join-Path $Root $ExeRel

function Show-ExitCode([int]$code) {
    if ($code -lt 0) {
        $u = [uint32]($code + 4294967296)
        return ('0x{0:X8}' -f $u)
    }
    return ('0x{0:X}' -f $code)
}

# ---- 把 bat 里的 ^ 续行拼成逻辑行 ----
$logical = New-Object System.Collections.Generic.List[string]
$cur = ''
foreach ($ln in Get-Content -LiteralPath $Bat) {
    $t = $ln.Trim()
    if ($t -eq '' -or $t -match '^rem\b' -or $t -match '^@?echo\b') { continue }
    if ($t.EndsWith('^')) {
        $cur += $t.Substring(0, $t.Length - 1).TrimEnd() + ' '
        continue
    }
    if ($cur -ne '') {
        $logical.Add($cur + $t)
        $cur = ''
    } else {
        $logical.Add($t)
    }
}

$buildLine = $logical | Where-Object {
    $_ -match '^(gcc|g\+\+|clang)' -and $_ -match [regex]::Escape("%ROOT%\$ExeRel")
} | Select-Object -First 1

if (-not $buildLine) {
    Write-Host "[FAIL] run_tests.bat 里找不到 $Test 的构建命令（测试名写错了？）"
    exit 1
}

if ($NoBuild) {
    if (-not (Test-Path -LiteralPath $Exe)) {
        Write-Host "[FAIL] $ExeRel 不存在，先去掉 -NoBuild 编译一次"
        exit 1
    }
} else {
    $cmdText = $buildLine.Replace('%ROOT%', $Root)
    if ($Diagnose) { $cmdText = $cmdText -replace '-O2', '-g -O0' }
    $tokens = $cmdText -replace '"', '' -split '\s+' | Where-Object { $_ -ne '' }
    $compiler = $tokens[0]
    $gccArgs = $tokens[1..($tokens.Count - 1)]
    $cmd = Get-Command $compiler -ErrorAction SilentlyContinue
    if (-not $cmd) {
        Write-Host "[FAIL] PATH 里没有 $compiler（先按 AGENTS 补 D:\Kiln\mingw64\bin）"
        exit 1
    }
    $dir = Split-Path -Parent $Exe
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
    Write-Host "[build] $Test ..."
    $swBuild = [Diagnostics.Stopwatch]::StartNew()
    & $compiler @gccArgs
    $rcBuild = $LASTEXITCODE
    $swBuild.Stop()
    if ($rcBuild -ne 0) {
        Write-Host ("[FAIL] build exit={0}，{1} ms。以上是编译错误原文。" -f $rcBuild, $swBuild.ElapsedMilliseconds)
        exit 1
    }
    Write-Host ("[build] OK，{0} ms" -f $swBuild.ElapsedMilliseconds)
}

if ($NoRun) { exit 0 }
if (-not (Test-Path -LiteralPath $Exe)) {
    Write-Host "[FAIL] 没有产物 $ExeRel（这条命令可能是 -fsyntax-only 的纯语法检查）"
    exit 1
}

$log = Join-Path $env:TEMP "ggmcp_one_$Test.log"
$swRun = [Diagnostics.Stopwatch]::StartNew()
& $Exe *> $log
$rcRun = $LASTEXITCODE
$swRun.Stop()

$text = if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log -Raw } else { '' }
$lines = @($text -split "`r?`n")
if ($lines.Count -gt 1) { $lines[0..([Math]::Min($lines.Count - 1, 59))] | ForEach-Object { Write-Host $_ } }

if ($rcRun -eq 0) {
    Write-Host ("`n[PASS] {0}  {1} ms" -f $Test, $swRun.ElapsedMilliseconds)
    exit 0
}

Write-Host ("`n[FAIL] {0}  exit={1}（{2}），{3} ms" -f $Test, $rcRun, (Show-ExitCode $rcRun), $swRun.ElapsedMilliseconds)
if (($text -split "`r?`n" | Where-Object { $_.Trim() -ne '' }).Count -eq 0) {
    Write-Host "  输出为空 + 非零退出码：典型是崩溃（stdout 缓冲没来得及刷），不是「什么都没跑」。"
}
if (-not $Diagnose) {
    Write-Host "  下一步：加 -Diagnose 重编译（-g -O0）并在 gdb 里取回溯。"
    exit 2
}
$gdb = Get-Command gdb -ErrorAction SilentlyContinue
if (-not $gdb) {
    Write-Host "  [WARN] PATH 里没有 gdb，无法取回溯（D:\Kiln\mingw64\bin\gdb.exe）"
    exit 2
}
Write-Host "`n[gdb] run + bt："
& $gdb.Source -batch -ex run -ex bt --args $Exe
exit 2
