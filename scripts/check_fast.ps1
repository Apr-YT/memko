# check_fast.ps1 - 秒级结构预检：只跑 run_tests.bat 末尾那批 Python 护栏，不编译任何 C 代码
#
# 背景（2026-12-06）：run_tests.bat 先逐个 gcc 编译 ~20 个 PC 单测，最后才跑 17 道
# Python 护栏。改完一行代码想知道「PROJECT_MAP 数字漂没漂 / 格式过不过」必须等整轮
# 编译结束，一次白跑两分钟；本轮排查里因为这一点反复返工。文本类护栏本身是纯 Python，
# 单跑合计只要几秒，所以把它前移成独立入口：日常小循环用它，全量回归仍然只认
# run_tests.bat（它才是权威，本脚本不替代它）。
#
# 用法:
#   pwsh -NoProfile -File scripts\check_fast.ps1             # 全部预检
#   pwsh -NoProfile -File scripts\check_fast.ps1 -Only doc   # 只跑名字含 doc 的项
#   pwsh -NoProfile -File scripts\check_fast.ps1 -List       # 只列清单不执行
#
# 清单一致性：脚本启动时从 run_tests.bat 里抓 check_*.py 与 ruff，和本文件的清单
# 做集合比对，不一致直接 FAIL。否则 bat 新增一道护栏而这里漏跑，就会给出假绿灯。

param(
    [string]$Only = "",
    [switch]$List,
    [switch]$FixDocs
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Bat = Join-Path $Root 'tests\unit\run_tests.bat'
if (-not (Test-Path -LiteralPath $Bat)) {
    Write-Host "[FAIL] 找不到 $Bat"
    exit 1
}

function Resolve-Python {
    # Mirror run_tests.bat probe logic: a full path is used as-is; a bare name is
    # resolved through PATH via where.exe. Python 3 check matches the bat probe.
    function Test-Py3($path) {
        if (-not $path -or -not (Test-Path -LiteralPath $path)) { return $false }
        & $path -c "import sys;sys.exit(0 if sys.version_info[0]==3 else 1)" >$null 2>$null
        return $LASTEXITCODE -eq 0
    }
    function Has-Ruff($path) {
        & $path -m ruff --version 2>$null | Out-Null
        return $LASTEXITCODE -eq 0
    }
    # Explicit GG_PYTHON wins: a valid interpreter is adopted as-is and must not be
    # swapped for another ruff-bearing install. If it lacks ruff, the ruff guard FAILs
    # naming this interpreter (same contract as run_tests.bat). Without an explicit
    # override, collect candidates and prefer one that already carries ruff.
    if ($env:GG_PYTHON) {
        $p = $env:GG_PYTHON
        if (-not (Test-Path -LiteralPath $p)) {
            $hit = (& where.exe $p 2>$null | Select-Object -First 1)
            if ($hit) { $p = $hit }
        }
        if (Test-Py3 $p) { return $p }
        return ''
    }
    $valid = @()
    foreach ($n in @('python', 'python3', 'py')) {
        $hit = (& where.exe $n 2>$null | Select-Object -First 1)
        if (-not $hit) { continue }
        if ($valid -contains $hit) { continue }
        if (Test-Py3 $hit) { $valid += $hit }
    }
    # 优先选带 ruff 的解释器：否则 ruff 那道会被当成「未安装」跳过，给出假绿灯
    foreach ($p in $valid) {
        if (Has-Ruff $p) { return $p }
    }
    if ($valid.Count -gt 0) { return $valid[0] }
    return ''
}

# 顺序与 run_tests.bat 保持一致，便于两边对照。Arg=$true 表示脚本接受 <root> 参数。
$Checks = @(
    @{ Name = 'dispatch';         Path = 'tests\unit\check_dispatch_consistency.py'; Arg = $true },
    @{ Name = 'kernel-only';      Path = 'tests\unit\check_kernel_only.py';          Arg = $true },
    @{ Name = 'rwproc-locking';   Path = 'tests\unit\check_rwproc_locking.py';       Arg = $true },
    @{ Name = 'kernel-lock';      Path = 'tests\unit\check_kernel_lock_balance.py';  Arg = $true },
    @{ Name = 'stderr-secrets';   Path = 'tests\unit\check_stderr_secrets.py';       Arg = $true },
    @{ Name = 'kmalloc-null';     Path = 'tests\unit\check_kmalloc_null.py';         Arg = $true },
    @{ Name = 'hwbp-detail';      Path = 'tests\unit\check_hwbp_detail.py';          Arg = $true },
    @{ Name = 'scalar-cmd';       Path = 'tests\unit\check_scalar_cmd.py';           Arg = $true },
    @{ Name = 'cmd-sync';         Path = 'tests\unit\check_kernel_cmd_sync.py';      Arg = $true },
    @{ Name = 'tool-params';      Path = 'tests\unit\check_tool_params.py';          Arg = $true },
    @{ Name = 'key-plaintext';    Path = 'tests\unit\check_key_plaintext.py';        Arg = $true },
    @{ Name = 'ko-src-sync';      Path = 'scripts\check_ko_src_sync.py';             Arg = $true },
    @{ Name = 'stale-refs';       Path = 'scripts\check_stale_refs.py';              Arg = $true },
    @{ Name = 'doc-numbers';      Path = 'tests\unit\check_doc_numbers.py';          Arg = $true },
    @{ Name = 'wire-dispatch';    Path = 'tests\unit\check_wire_dispatch.py';        Arg = $true },
    @{ Name = 'tool-refs';        Path = 'tests\unit\check_tool_refs.py';            Arg = $true },
    @{ Name = 'ui-exports';       Path = 'tests\unit\check_ui_exports.py';         Arg = $true },
    @{ Name = 'code-rules';       Path = 'scripts\check_code_rules.py';              Arg = $false },
    @{ Name = 'py-rules';         Path = 'scripts\check_py_rules.py';                Arg = $false }
)

$selected = $Checks
if ($Only) { $selected = $Checks | Where-Object { $_.Name -like "*$Only*" -or $_.Path -like "*$Only*" } }
if (-not $selected) {
    Write-Host "[FAIL] -Only '$Only' 没有匹配到任何检查项"
    exit 1
}

if ($List) {
    $selected | ForEach-Object { Write-Host ("  {0,-14} {1}" -f $_.Name, $_.Path) }
    exit 0
}

$PyExe = Resolve-Python
if (-not $PyExe) {
    Write-Host "[FAIL] 没找到 Python 3（可设 GG_PYTHON 指向 python.exe）"
    exit 1
}
$env:PYTHONUTF8 = '1'
$env:PYTHONIOENCODING = 'utf-8'
Write-Host "[check-fast] root = $Root"
Write-Host "[check-fast] python = $PyExe"

# ---- 清单一致性：run_tests.bat 里出现的 check_*.py 必须与上面完全一致 ----
$batNames = [regex]::Matches((Get-Content -LiteralPath $Bat -Raw), 'check_[a-z_]+\.py') |
    ForEach-Object { $_.Value } | Sort-Object -Unique
$mineNames = $Checks | ForEach-Object { Split-Path $_.Path -Leaf } | Sort-Object -Unique
$missing = @($batNames | Where-Object { $mineNames -notcontains $_ })
$extra = @($mineNames | Where-Object { $batNames -notcontains $_ })
if ($missing.Count -gt 0 -or $extra.Count -gt 0) {
    Write-Host "[FAIL] 清单与 run_tests.bat 失配（bat 是权威，本脚本必须跟随）"
    if ($missing.Count -gt 0) { Write-Host "  bat 有、这里没有: $($missing -join ', ')" }
    if ($extra.Count -gt 0) { Write-Host "  这里有、bat 没有: $($extra -join ', ')" }
    exit 1
}

# PROJECT_MAP 数字漂移的机械修复：只改 FAIL 报出的那一行里的那一个 token，
# 改完必须复核（71 处断言全对上才算数），复核不过整文件回滚。文档数字不是装饰，
# 所以这里不做「猜」：定位不到行号或同一 token 出现多次的，留给人工。
function Invoke-DocFix {
    param([string]$Py, [string]$Repo)

    # 前置：被统计的源码目录必须干净。
    # check_doc_numbers.py 数的是**工作区文件**的行数，不是 HEAD 的行数。带未提交的
    # 源码改动跑 -FixDocs，等于把别人的半成品行数写进文档：干净树随后读到 HEAD 的数字
    # 对不上，所有工作树的 doc-numbers 一起变红，而报错位置离原因很远。已实测两次
    # （ui/main.cpp 4064 行、4528 行各一次）。这里硬拦，不靠人记。
    $dirty = @()
    if (Test-Path -LiteralPath (Join-Path $Repo '.git')) {
        $dirty = @(
            & git -C $Repo status --porcelain -- ui agentd server ko shared 2>$null |
                Where-Object { $_ -match '\.(c|cc|cpp|cxx|h|hpp|hxx)$' }
        )
    }
    if ($dirty.Count -gt 0) {
        Write-Host "[fix] 拒绝改写 PROJECT_MAP：工作区有未提交的源码改动"
        foreach ($d in $dirty) { Write-Host "  $d" }
        Write-Host "  文档数的是工作区行数，不是 HEAD 行数；带在制改动改写会把这个数写进文档，"
        Write-Host "  让所有干净工作树的 doc-numbers 变红。提交这些改动后再跑 -FixDocs。"
        return $false
    }

    $checker = Join-Path $Repo 'tests\unit\check_doc_numbers.py'
    $docPath = Join-Path $Repo 'docs\engineering\PROJECT_MAP.md'
    $utf8 = New-Object System.Text.UTF8Encoding($false)
    $original = [IO.File]::ReadAllText($docPath)
    $text = $original
    $rounds = 0
    for ($round = 1; $round -le 3; $round++) {
        $out = @(& $Py $checker $Repo 2>&1) -join "`n"
        if ($LASTEXITCODE -eq 0) {
            if ($rounds -gt 0) { Write-Host "[fix] PROJECT_MAP 已对齐（$rounds 轮修改后复核 71 处全对）" }
            return $true
        }
        $lines = $text -split "`n"
        $changed = 0
        # 先按「行号 + token」精确替换。文档里的千分位写法（2,379）和报错里的裸数字
        # （2379）是同一个值的两种写法，两种都试；边界用 (?<![\d,]) 防止 2,380 命中 12,380。
        foreach ($m in [regex]::Matches($out, 'PROJECT_MAP:(\d+)[^\r\n]*?文档 ([\d,]+) / 实测 (\d+)')) {
            $idx = [int]$m.Groups[1].Value - 1
            $docVal = [int]($m.Groups[2].Value -replace ',', '')
            $real = [int]$m.Groups[3].Value
            if ($idx -lt 0 -or $idx -ge $lines.Count) { continue }
            $line = $lines[$idx]
            foreach ($cand in @("$docVal", $docVal.ToString('N0'))) {
                $pat = '(?<![\d,])' + [regex]::Escape($cand) + '(?![\d,])'
                if ($line -match $pat) {
                    $new = if ($cand.Contains(',')) { $real.ToString('N0') } else { "$real" }
                    $lines[$idx] = [regex]::Replace($line, $pat, $new)
                    $changed++
                    break
                }
            }
        }
        # 没有行号的（§2 标题、§6 小节）只在全文唯一时替换
        if ($changed -eq 0) {
            foreach ($m in [regex]::Matches($out, '文档 ([\d,]+) / 实测 (\d+)')) {
                $docVal = [int]($m.Groups[1].Value -replace ',', '')
                $real = [int]$m.Groups[2].Value
                foreach ($cand in @("$docVal", $docVal.ToString('N0'))) {
                    $pat = '(?<![\d,])' + [regex]::Escape($cand) + '(?![\d,])'
                    $n = ([regex]::Matches($text, $pat)).Count
                    if ($n -ne 1) { continue }
                    $new = if ($cand.Contains(',')) { $real.ToString('N0') } else { "$real" }
                    for ($i = 0; $i -lt $lines.Count; $i++) {
                        if ($lines[$i] -match $pat) {
                            $lines[$i] = [regex]::Replace($lines[$i], $pat, $new)
                            break
                        }
                    }
                    $changed++
                    break
                }
            }
        }
        if ($changed -eq 0) { break }
        $text = $lines -join "`n"
        [IO.File]::WriteAllText($docPath, $text, $utf8)
        $rounds++
    }
    [IO.File]::WriteAllText($docPath, $original, $utf8)
    Write-Host "[fix] 自动修复未收敛，已整文件回滚；剩下的是正则层面定位失败，需人工判断"
    return $false
}

$failed = @()
$total = [Diagnostics.Stopwatch]::StartNew()
foreach ($c in $selected) {
    $path = Join-Path $Root $c.Path
    if (-not (Test-Path -LiteralPath $path)) {
        Write-Host ("[FAIL] {0,-14} 文件不存在: {1}" -f $c.Name, $c.Path)
        $failed += $c.Name
        continue
    }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $argv = @($path)
    if ($c.Arg) { $argv += $Root }
    & $PyExe @argv
    $rc = $LASTEXITCODE
    $sw.Stop()
    $ms = [int]$sw.ElapsedMilliseconds
    if ($rc -eq 0) {
        Write-Host ("[OK]   {0,-14} {1,6} ms" -f $c.Name, $ms)
    } elseif ($c.Name -eq 'key-plaintext' -and $rc -eq 2) {
        Write-Host ("[SKIP] {0,-14} {1,6} ms  无可用密钥（env / configs\agentd.local.conf）" -f $c.Name, $ms)
    } else {
        Write-Host ("[FAIL] {0,-14} {1,6} ms  exit={2}" -f $c.Name, $ms, $rc)
        $failed += $c.Name
    }
}

# ruff：未安装时 FAIL（计入 $failed，exit 1），不再 [SKIP] 当通过
$ruff = & $PyExe -m ruff --version
if ($LASTEXITCODE -eq 0) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $PyExe -m ruff format --check (Join-Path $Root 'scripts') (Join-Path $Root 'tests\unit') (Join-Path $Root 'tests\bench') (Join-Path $Root 'tests\tools\ui_split')
    $rcFmt = $LASTEXITCODE
    if ($rcFmt -eq 0) {
        & $PyExe -m ruff check (Join-Path $Root 'scripts') (Join-Path $Root 'tests\unit') (Join-Path $Root 'tests\bench') (Join-Path $Root 'tests\tools\ui_split')
    }
    $rcLint = $LASTEXITCODE
    $sw.Stop()
    if ($rcFmt -eq 0 -and $rcLint -eq 0) {
        Write-Host ("[OK]   {0,-14} {1,6} ms" -f 'ruff', $sw.ElapsedMilliseconds)
    } else {
        Write-Host ("[FAIL] {0,-14} {1,6} ms  format={2} lint={3}" -f 'ruff', $sw.ElapsedMilliseconds, $rcFmt, $rcLint)
        $failed += 'ruff'
    }
} else {
    Write-Host "[FAIL] ruff 未安装（解释器 $PyExe 无 ruff 模块），Python 格式与 lint 未检查；安装: python -m pip install ruff==0.9.9"
    $failed += 'ruff'
}

$total.Stop()
if ($FixDocs -and ($failed -contains 'doc-numbers')) {
    if (Invoke-DocFix -Py $PyExe -Repo $Root) {
        $failed = @($failed | Where-Object { $_ -ne 'doc-numbers' })
    }
}
if ($failed.Count -gt 0) {
    Write-Host ("`n[FAIL] {0} 项未通过: {1}（总耗时 {2} ms）" -f @($failed).Count, ($failed -join ', '), $total.ElapsedMilliseconds)
    exit 1
}
Write-Host ("`n[OK] {0} 项 Python 护栏 + ruff 全通过，总耗时 {1} ms（未编译任何 C 代码）" -f @($selected).Count, $total.ElapsedMilliseconds)
exit 0
