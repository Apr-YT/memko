<#
.SYNOPSIS
  把主工作区里"不入库但必需"的本地资产补进新的 worktree。

.DESCRIPTION
  git worktree 只带版本库里的文件。以下东西被 .gitignore 忽略，却是构建/运行的前提：
    - configs/server.json        （含 wire_key，deploy 生成）
    - configs/agentd.local.conf  （含驱动 key，check_key_plaintext.py 会读）
    - build/devmod               （指向厂商 .ko 的目录联接，KO 的 CRC 映射要用）
    - build/*.ttf / *.ttc        （UI 字体）
  缺了它们，新树能编过、跑起来却报"找不到配置"或 CRC missing，且报错位置离原因很远。

  只补缺失项，已存在就跳过，重复执行无副作用。

.PARAMETER Target
  目标 worktree 的根目录（绝对路径）。

.PARAMETER Main
  主工作区根目录，作为资产来源。默认 D:\compile\Memko。
#>
param(
    [Parameter(Mandatory = $true)][string]$Target,
    [string]$Main = "D:\compile\Memko"
)
$ErrorActionPreference = "Stop"

$Target = (Resolve-Path -LiteralPath $Target).Path
if (-not (Test-Path -LiteralPath (Join-Path $Target ".git"))) {
    # worktree 的 .git 是一个文件（gitdir: ...），目录则说明传错了根
    throw "$Target 不是 git worktree 根（找不到 .git）"
}
if (-not (Test-Path -LiteralPath $Main)) { throw "主工作区不存在: $Main" }

$copied = @()
$linked = @()
$skipped = @()

# 1) 配置文件
foreach ($rel in "configs\server.json", "configs\agentd.local.conf") {
    $src = Join-Path $Main $rel
    $dst = Join-Path $Target $rel
    if (-not (Test-Path -LiteralPath $src)) { $skipped += "$rel（源里也没有）"; continue }
    if (Test-Path -LiteralPath $dst) { $skipped += "$rel"; continue }
    New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
    Copy-Item -LiteralPath $src -Destination $dst
    $copied += $rel
}

# 2) 字体（UI 启动时读 build\msyh.ttc，找不到会退回内置字体并少一批字形）
$fonts = Get-ChildItem -LiteralPath (Join-Path $Main "build") -File -Include *.ttf, *.ttc -ErrorAction SilentlyContinue
foreach ($f in $fonts) {
    $dst = Join-Path (Join-Path $Target "build") $f.Name
    if (Test-Path -LiteralPath $dst) { $skipped += "build\$($f.Name)"; continue }
    New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
    Copy-Item -LiteralPath $f.FullName -Destination $dst
    $copied += "build\$($f.Name)"
}

# 3) 厂商 .ko 目录联接（可能指向仓库外的 assets，按原目标重建而不是复制几十 MB）
$devmod = Join-Path (Join-Path $Main "build") "devmod"
$devmodDst = Join-Path (Join-Path $Target "build") "devmod"
if (Test-Path -LiteralPath $devmod) {
    $linkTarget = (Get-Item -LiteralPath $devmod -Force).Target
    if ($linkTarget -is [array]) { $linkTarget = $linkTarget[0] }
    if (Test-Path -LiteralPath $devmodDst) {
        $skipped += "build\devmod"
    } elseif ($linkTarget) {
        New-Item -ItemType Junction -Path $devmodDst -Target $linkTarget | Out-Null
        $linked += "build\devmod -> $linkTarget"
    } else {
        $skipped += "build\devmod（源不是联接，跳过以免复制整份厂商 ko）"
    }
}

Write-Host "== worktree 初始化: $Target =="
if ($copied) { Write-Host ("  复制: " + ($copied -join ", ")) }
if ($linked) { Write-Host ("  联接: " + ($linked -join ", ")) }
if ($skipped) { Write-Host ("  跳过（已存在或无源）: " + ($skipped -join ", ")) }
if (-not ($copied + $linked)) { Write-Host "  无需改动" }
