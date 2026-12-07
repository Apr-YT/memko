<#
.SYNOPSIS
  设备租约：同一时间只允许一个工作流占用真机。

.DESCRIPTION
  deploy.ps1 会停 agentd、rmmod 驱动、必要时让设备重启；run_itest 会改设备上的
  状态。两个会话同时做，设备会坏在没人认领的时刻，而且事后查不出是谁。

  租约文件：主工作树根目录的 .device.lease（不入库，全仓库只有这一份，
  在任何工作树里执行都读写同一个文件）。acquire 时写入持有者、用途、时间；
  release 删除；status 打印。已占用时拒绝，超过 StaleHours 视为过期可抢占。

.EXAMPLE
  pwsh scripts/device_lease.ps1 -Action acquire -Serial T855IJ8P5TAQ4H69 -Purpose "验地址簿链"
  pwsh scripts/device_lease.ps1 -Action status
  pwsh scripts/device_lease.ps1 -Action release
#>
param(
    [ValidateSet("acquire", "release", "status")]
    [string]$Action = "status",
    [string]$Serial = "",
    [string]$Purpose = "",
    [string]$Owner = "",
    [double]$StaleHours = 2,
    [switch]$Force
)
$ErrorActionPreference = "Stop"

$Root = Split-Path $PSScriptRoot -Parent
# 租约必须全仓库只有一份。工作树里跑本脚本时，$Root 是那棵树自己的根，
# 每棵树各写一份租约，就等于两条流互相看不见、同时占用同一台设备。
# 所以一律定位到主工作树（.git 所在目录）去读写。
$MainRoot = $Root
$commonDir = git -C $Root rev-parse --path-format=absolute --git-common-dir 2>$null
if ($LASTEXITCODE -eq 0 -and $commonDir) {
    if (-not [System.IO.Path]::IsPathRooted($commonDir)) { $commonDir = Join-Path $Root $commonDir }
    $MainRoot = Split-Path $commonDir -Parent
}
$LeasePath = Join-Path $MainRoot ".device.lease"
if (-not $Owner) { $Owner = "$env:COMPUTERNAME\$env:USERNAME" }

function Read-Lease {
    if (-not (Test-Path -LiteralPath $LeasePath)) { return $null }
    try { return Get-Content -LiteralPath $LeasePath -Raw | ConvertFrom-Json } catch { return $null }
}

function Format-Lease($l) {
    $since = [datetime]$l.since
    $age = (Get-Date) - $since
    "  持有者: $($l.owner)"
    "  序列号: $($l.serial)"
    "  用途  : $($l.purpose)"
    "  自    : $($since.ToString('yyyy-MM-dd HH:mm:ss'))（$([int]$age.TotalMinutes) 分钟前）"
}

switch ($Action) {
    "status" {
        $l = Read-Lease
        if (-not $l) { "设备空闲（无租约）"; exit 0 }
        "设备已租出："
        Format-Lease $l
        if (((Get-Date) - [datetime]$l.since).TotalHours -gt $StaleHours) {
            "  [WARN] 已超过 $StaleHours 小时，可能是残留租约，可用 -Force 抢占"
        }
        exit 0
    }
    "acquire" {
        if (-not $Serial) { throw "acquire 需要 -Serial" }
        $l = Read-Lease
        if ($l) {
            $mine = ($l.owner -eq $Owner)
            $stale = ((Get-Date) - [datetime]$l.since).TotalHours -gt $StaleHours
            if (-not $mine -and -not $stale -and -not $Force) {
                "设备已被占用（如需抢占加 -Force）："
                Format-Lease $l
                exit 1
            }
            if (-not $mine) {
                "覆盖他人租约：$($l.owner) · $($l.purpose)（$(if ($stale) { '已过期' } else { '-Force' })）"
            }
        }
        $lease = [ordered]@{
            owner   = $Owner
            serial  = $Serial
            purpose = $Purpose
            since   = (Get-Date).ToString("o")
            pid     = $PID
        }
        $lease | ConvertTo-Json | Set-Content -LiteralPath $LeasePath -Encoding utf8
        "已取得设备租约：$Serial（$Purpose）"
        exit 0
    }
    "release" {
        $l = Read-Lease
        if (-not $l) { "没有租约可释放"; exit 0 }
        if ($l.owner -ne $Owner -and -not $Force) {
            "租约不属于你，不能释放（加 -Force 可强制）："
            Format-Lease $l
            exit 1
        }
        Remove-Item -LiteralPath $LeasePath -Force
        "已释放设备租约"
        exit 0
    }
}
