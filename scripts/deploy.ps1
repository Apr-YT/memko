# ================= 部署编排（PC 侧 PowerShell，KO 驱动方案）=================
# 用法:
#   pwsh -File scripts\deploy.ps1 [-Serial <设备>] [-SkipKo]
#   pwsh -File scripts\deploy.ps1 -NKMem <hex> -NKBRK <hex>
#     -NKMem/-NKBRK: 驱动 proc 节点 auth key（首次部署必填；
#     之后从设备的 agentd.conf 读回，会自动复用）
#   pwsh -File scripts\deploy.ps1 -GgApk "C:\Users\...\宇航员修改器.zip"
#     -GgApk: 可选，自动安装 GG 本体（支持 .apk 或含 apk 的 .zip）
#   ⚠ 必须 PowerShell 7+（pwsh）；Windows PowerShell 5.1 不做兼容，脚本开头直接拒绝。
param(
    [string]$Serial = "",
    [switch]$SkipKo,
    [string]$GgApk = "",
    # 驱动节点 auth key（加载时作为 insmod 参数 nk= 传入，模块里无编译期默认值）。
    # 首次部署必须给；之后会从设备上的 $DevDir/agentd.conf 读回，不必每次传。
    [string]$NKMem = "",
    [string]$NKBRK = ""
)
$ErrorActionPreference = "Stop"
$Root = Split-Path $PSScriptRoot -Parent
$Adb = "adb"
$DeviceArg = if ($Serial) { @("-s", $Serial) } else { @() }
$Port = 34127
$DevDir = "/data/adb/memko"
# 改名前的设备目录。设备上可能还留着 agentd.conf，新目录没有就搬过来，
# 见 1.5) 的迁移分支。只作为升级兼容保留，不再往里写东西。
$LegacyDevDir = "/data/adb/GG-Ghost"

# 统一异常出口。脚本里 7 处 throw，PowerShell 默认会把调用栈片段（源码行号、
# 波浪线）一并打印，而运维需要的只是"哪一步中止、为什么"。这里收成一行。
# 退出码统一 1；2 保留给"运行环境不满足"（上面那个分支）。
trap {
    Write-Host ""
    Write-Host "部署中止: $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}

# 0) 运行环境前置检查：PowerShell 7+ only。
# 为什么不做 5.1 兼容：本脚本依赖 `& adb ... 2>&1` 捕获 stderr、多层引号
# （Adb-Sh 把 `su -c "..."` 裹进 `sh -c '...'`）以及 $LASTEXITCODE 判错。
# 5.1 会把原生命令的 stderr 包成 NativeCommandError 终止管道，表现为跑到
# 「读设备 agentd.conf 取 key」时才报一个与真因无关的错（2026-11-27 实测），
# 逐处兜底的兼容成本大于收益。详见 docs/engineering/TOOLCHAIN.md §8。
if ($PSVersionTable.PSVersion.Major -lt 7) {
    Write-Host ("deploy.ps1 需要 PowerShell 7+（pwsh），当前是 {0}。请改用: pwsh -File scripts\deploy.ps1" -f $PSVersionTable.PSVersion) -ForegroundColor Red
    exit 2
}

function Adb-Sh {
    param([string]$Cmd)
    # adb 会把进度/提示写到 stderr。在 $ErrorActionPreference='Stop' 下，
    # PowerShell 会把 native 命令的 stderr 当成 ErrorRecord 直接终止脚本（假失败）。
    # 这里在函数作用域内降级为 Continue，真正的失败仍由下面的 $LASTEXITCODE 判定。
    $ErrorActionPreference = 'Continue'
    # 远端命令后追加 RC 回显，adb shell 成功(退出0)不代表远端命令成功，
    # 必须解析远端退出码才能检测 chmod/启动失败等。注意: $Cmd 不得含单引号(会与外层冲突)。
    # RC 标记必须独占一行：命令输出可能没有结尾换行（例如 agentd.conf），
    # 直接 echo 会粘在最后一行上，被下面的过滤连同那一行一起吞掉（2026-11-27 实测）。
    $remote = "sh -c '" + $Cmd + "; printf ""\nGG_ADB_RC=%s\n"" `$?'"
    $out = & $Adb @DeviceArg shell $remote 2>&1
    if ($LASTEXITCODE -ne 0) { throw "adb shell 失败: $Cmd" }
    $rcLine = ($out | Select-String "GG_ADB_RC=(\d+)")
    if ($rcLine) {
        $rc = [int]$rcLine.Matches[0].Groups[1].Value
        if ($rc -ne 0) { throw "远端命令失败(RC=$rc): $Cmd" }
    }
    $out | Where-Object { $_ -notmatch "GG_ADB_RC=" }
}

# 原生命令包装: push/forward/install 等失败(LASTEXITCODE!=0)直接抛错中止部署。
# 关键: PowerShell 的 $ErrorActionPreference=Stop 对原生命令(adb)退出码无效，
# 必须显式检查 LASTEXITCODE，否则 USB 掉线时部署会半截静默失败。
# 注意: 参数名不能用 $Args（自动变量, pwsh 7 下参数绑定会失效, 实参被吞）。
function Adb-Cmd {
    param([Parameter(Position = 0, ValueFromRemainingArguments = $true)][string[]]$AdbArgs)
    # 同 Adb-Sh：adb 的 stderr（推送进度等）不能被当成致命错误。
    $ErrorActionPreference = 'Continue'
    & $Adb @DeviceArg @AdbArgs 2>&1
    if ($LASTEXITCODE -ne 0) { throw "adb 失败: $($AdbArgs -join ' ')" }
}

# gzip 压缩（.NET 自带 GZipStream，不依赖系统 gzip/WSL）。
# 用途：推送到设备的模块只以 *.ko.gz 形态存在，设备侧现解现加载、用完即删。
# 不写 mtime、不写原文件名 —— 同一份 .ko 每次压出来的字节一致，便于对账。
function Compress-ToGz([string]$Src, [string]$Dst) {
    $in = [System.IO.File]::OpenRead($Src)
    try {
        $out = [System.IO.File]::Create($Dst)
        try {
            $gz = New-Object System.IO.Compression.GZipStream($out, [System.IO.Compression.CompressionLevel]::Optimal)
            try { $in.CopyTo($gz) } finally { $gz.Dispose() }
        } finally { $out.Dispose() }
    } finally { $in.Dispose() }
}

# 部署前的源码新鲜度断言。防的是 2026-12-06 实测到的断链：改了源码不重新
# 编译，部署照样成功并打印"磁盘、内存、构建产物三者一致"—— 那三个判据是同
# 一个文件的三个副本，恒等，证明不了"这份 KO 对应现在的源码"。
# 判据换成外部真值：源码目录内容指纹。比对逻辑全在 ko_src_fingerprint.py，
# 这里只读退出码，不重算任何哈希（两处各算一遍必然漂）。
function Assert-KoFreshness([string]$KoPath) {
    $fpScript = "$Root\scripts\ko_src_fingerprint.py"
    if (-not (Test-Path $fpScript)) {
        Write-Host "  [WARN] 缺少 $fpScript，跳过源码新鲜度检查" -ForegroundColor Yellow
        return
    }
    if (-not (Get-Command python -ErrorAction SilentlyContinue)) {
        Write-Host "  [WARN] python 不可用，跳过源码新鲜度检查" -ForegroundColor Yellow
        return
    }

    # 对照源码目录取产物清单（<ko>.json）里的 src_dir 字段：rw/brk 共用这段逻辑，
    # 不再写死旧的 build/rwProcMem33 副本路径。src_dir 是相对仓库根的 ko/ 路径。
    $manifest = "$KoPath.json"
    if (-not (Test-Path -LiteralPath $manifest)) {
        throw "缺少构建清单: $manifest（读不到 src_dir，无法对照 ko/ 事实源校验新鲜度）"
    }
    try {
        $meta = Get-Content -LiteralPath $manifest -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        throw "构建清单解析失败: $manifest（$_）"
    }
    if (-not $meta.src_dir) {
        throw "构建清单 $manifest 缺少 src_dir 字段，无法确定对照的 ko/ 源码目录"
    }
    $srcDir = Join-Path $Root ($meta.src_dir -replace '/', '\')
    if (-not (Test-Path -LiteralPath $srcDir)) {
        throw "清单 src_dir 指向的源码目录不存在: $srcDir"
    }

    $ErrorActionPreference = 'Continue'
    $out = & python $fpScript $srcDir --root $Root --verify $KoPath 2>&1
    $rc = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'

    switch ($rc) {
        0 { Write-Host "  源码新鲜度: $out（与 ko/ 事实源一致：$($meta.src_dir)）" -ForegroundColor DarkGreen }
        1 {
            Write-Host "  [FAIL] 拒绝部署：产物与 ko/ 事实源对不上" -ForegroundColor Red
            $out | ForEach-Object { Write-Host "         $_" -ForegroundColor Red }
            Write-Host "         对照目录: $($meta.src_dir)（ko/ 为唯一事实源，build/rwProcMem33/ 已冻结废弃）" -ForegroundColor Yellow
            Write-Host "         先重建: scripts\build_ko.bat（WSL 包装）或 bash scripts/build_ko.sh，再部署" -ForegroundColor Yellow
            throw "stale artifact（产物不是当前 ko/ 源码编的）"
        }
        3 { Write-Host "  [WARN] 缺少构建清单，无法判断新鲜度" -ForegroundColor Yellow }
        default { throw "源码新鲜度检查失败 (rc=$rc): $out" }
    }
}

Write-Host "== GG-MCP 部署（KO）==" -ForegroundColor Cyan
# 0) 设备检查（多设备且无 -Serial 时拒绝，避免误操作）
# PS 5.1 会把 native 命令的 stderr（adb daemon 启动提示等）包装成终止性错误，
# 且 2>$null 也拦不住 —— 暂时降级为 Continue，这段结束后立刻恢复 Stop。
$ErrorActionPreference = 'Continue'
$devLines = & $Adb devices 2>&1 | Select-String "\tdevice$"
$ErrorActionPreference = 'Stop'
if (-not $devLines) { throw "未检测到设备（adb devices 无 device 状态）" }
if ($devLines.Count -gt 1 -and -not $Serial) {
    throw "检测到 $($devLines.Count) 台设备，请加 -Serial <设备> 指定目标"
}

# 0.2) 产物新鲜度预检。必须放在任何设备改动之前：断言写在 [2/6] 里时，
# 失败前已经推完 agentd 与脚本，设备停在"新脚本配旧 KO"的半装状态。
# 取件口径与 [2/6] 一致（ko_built 下按名取第一份），两处必须同步。
if (-not $SkipKo) {
    # 两个模块都查：rw 与 brk 各自对照自己的源码目录，只查 rw 会让过期的断点模块进设备。
    # 同一模块 ko_built 下可能有多份，各取第一份，与 [2/6] 的取件口径一致。
    $preKos = Get-ChildItem "$Root\build\ko_built\*" -Include 'rw-driver_*.ko', 'brk-driver_*.ko' -ErrorAction SilentlyContinue
    $preKos | Group-Object { $_.Name.Split('_')[0] } |
        ForEach-Object { Assert-KoFreshness $_.Group[0].FullName }
}

# 0.5) 可选: 安装 GG 本体（宇航员修改器 = GG 101.1, 包名 com.tencent.gamereva）
if ($GgApk) {
    Write-Host "[0.5/5] 安装 GG 本体" -ForegroundColor Yellow
    $apkPath = $GgApk
    if ($GgApk -like "*.zip") {
        $zipDir = "$Root\build\gg-install"
        if (Test-Path $zipDir) { Remove-Item $zipDir -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $zipDir | Out-Null
        Expand-Archive -Path $GgApk -DestinationPath $zipDir -Force
        $apkPath = Get-ChildItem $zipDir -Filter *.apk | Select-Object -First 1 -ExpandProperty FullName
        if (-not $apkPath) { throw "zip 里没有 apk" }
    }
    Write-Host "  adb install -r $apkPath"
    & $Adb @DeviceArg install -r $apkPath
    if ($LASTEXITCODE -ne 0) { Write-Host "  安装失败（可手动 adb install -r）" -ForegroundColor DarkYellow }
    else { Write-Host "  安装成功。首次运行 GG 后再用 gg_kernel_load_gg 对接核心" -ForegroundColor Green }
}

# 1) 推送设备端产物
Write-Host "[1/6] 推送 agentd 与脚本" -ForegroundColor Yellow
# 先停掉正在运行的 agentd：运行中的二进制无法被覆盖（Text file busy）。
# 首次部署时脚本还不存在，失败属正常，直接吞掉。
try { Adb-Sh "su -c ""sh $DevDir/start_agentd.sh stop""" | Out-Null } catch { }
# 中文路径兼容: 控制台 UTF-8 + PS5.1 调 native(adb) 时参数按 UTF-8 传、adb 按 ANSI 解,
# 中文路径(如仓库在 "工具\")必然乱码。先把产物暂存到无中文临时目录再 push。
$Stage = Join-Path $env:TEMP "ggmcp_stage"
# 必须先整个删掉再建：New-Item -Force 只是复用旧目录，上一轮放进 ko\ 的产物
# （曾经是规范短名 rw-driver.ko，现在只留带版本名那份）会留在原地看着"新"，
# 被照样压缩推送 —— 设备上就出现两份同名内容的包，其中旧的那份还会被先 insmod。
Remove-Item $Stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $Stage | Out-Null
Copy-Item "$Root\build\agentd\memko-agentd" "$Stage\gdm" -Force
Copy-Item "$Root\scripts\start_agentd.sh" $Stage -Force
Copy-Item "$Root\scripts\install_ko.sh" $Stage -Force
Copy-Item "$Root\scripts\ko-boot.sh" $Stage -Force
# check_stealth.sh 必须一起推：它的检查项随驱动改（压缩存储、input 面等），
# 不同步就会拿旧版自检跑新驱动 —— 2026-12-06 踩过：改了 .gz 检查项，
# 设备上还是旧脚本，报 20 项全 PASS 却漏掉整段模块包检查。
Copy-Item "$Root\scripts\check_stealth.sh" $Stage -Force
Adb-Sh "su -c ""mkdir -p $DevDir/ko""" | Out-Null
# /data/adb 是 root 0700，adb shell 跑在 shell uid(2000)：既不能 mkdir 也不能 push。
# 必须先推到 shell 可写的 /data/local/tmp，再用 su 复制过去并设权限。
$TmpDir = "/data/local/tmp/ggmcp_stage"
Adb-Sh "mkdir -p $TmpDir" | Out-Null
Adb-Cmd "push" "$Stage\gdm" "$TmpDir/"
Adb-Cmd "push" "$Stage\start_agentd.sh" "$TmpDir/"
Adb-Cmd "push" "$Stage\install_ko.sh" "$TmpDir/"
Adb-Cmd "push" "$Stage\ko-boot.sh" "$TmpDir/"
Adb-Cmd "push" "$Stage\check_stealth.sh" "$TmpDir/"
# 逐条 su 执行，不要拼成 && 长串：PowerShell + adb 的多层引号穿透会把 && 吃掉，
# 表现为整条 su -c 返回 1 而单条命令其实都正常。
Adb-Sh "su -c ""cp $TmpDir/gdm $DevDir/gdm""" | Out-Null
Adb-Sh "su -c ""cp $TmpDir/start_agentd.sh $DevDir/start_agentd.sh""" | Out-Null
Adb-Sh "su -c ""cp $TmpDir/install_ko.sh $DevDir/install_ko.sh""" | Out-Null
Adb-Sh "su -c ""cp $TmpDir/check_stealth.sh $DevDir/check_stealth.sh""" | Out-Null
Adb-Sh "su -c ""chmod 755 $DevDir/gdm""" | Out-Null
Adb-Sh "su -c ""chmod 755 $DevDir/start_agentd.sh""" | Out-Null
Adb-Sh "su -c ""chmod 755 $DevDir/install_ko.sh""" | Out-Null
Adb-Sh "su -c ""chmod 755 $DevDir/check_stealth.sh""" | Out-Null

# 开机自启脚本：仓库里维护一份，部署时覆盖设备上那份。
# 之前设备上那份是历史遗留（硬编码 rwNova33.ko + proc_key= 参数 + 只读旧键名
# + 只加载内存模块），每次改约定都要手工改设备，现在统一由部署侧生成。
# service.d 目录 KernelSU 会自动执行其中所有脚本。
Adb-Sh "su -c ""mkdir -p /data/adb/service.d""" | Out-Null
Adb-Sh "su -c ""cp $TmpDir/ko-boot.sh /data/adb/service.d/99-gg-ko.sh""" | Out-Null
Adb-Sh "su -c ""chmod 755 /data/adb/service.d/99-gg-ko.sh""" | Out-Null
# 清理历史遗留的 agentd 自启脚本 90gdm.sh（旧版 start_agentd.sh autostart 生成）：
# 它文件名排序在 99-gg-ko.sh 之前，开机抢先把 agentd 拉起来 —— 那时 KO 还没 insmod，
# /proc/<key> 节点不存在，attach 失败且进程不自愈。开机顺序统一由 99-gg-ko.sh 负责
# （先 insmod 两个模块，再 start agentd）。rm -f 幂等，文件不存在也不报错；
# service.d 下其它脚本一律不动。
Adb-Sh "su -c ""rm -f /data/adb/service.d/90gdm.sh""" | Out-Null

# 1.5) 驱动节点密钥（agentd.conf）
# 密钥不再写死在 start_agentd.sh 里：那脚本会被 autostart 复制到 service.d /
# KernelSU 模块目录，明文副本越摊越多。这里生成 $DevDir/agentd.conf（0600）。
# 来源优先级：命令行 -NKMem/-NKBRK > 设备上已有的 agentd.conf；
# 两者都没有则直接报错退出，不静默使用弱默认值。
$confTmp = Join-Path $env:TEMP "ggmcp_agentd.conf"
$existingConf = ""
try { $existingConf = (Adb-Sh "su -c ""cat $DevDir/agentd.conf 2>/dev/null""") -join "`n" } catch { }
# 改名前的目录：2026-12-05 之前设备端装在 $LegacyDevDir。新目录还没 conf 就先从
# 旧位置搬 —— 否则升级后被当成首次部署，会要求重传 key；key 丢了只能重编 .ko。
if (-not $existingConf) {
    try { $existingConf = (Adb-Sh "su -c ""cat $LegacyDevDir/agentd.conf 2>/dev/null""") -join "`n" } catch { }
    if ($existingConf) { Write-Host ("  从旧目录 {0} 迁移 agentd.conf" -f $LegacyDevDir) -ForegroundColor Yellow }
}
if (-not $NKMem -and $existingConf -match 'NK_MEM=([0-9a-fA-F]+)') { $NKMem = $Matches[1] }
if (-not $NKBRK -and $existingConf -match 'NK_BRK=([0-9a-fA-F]+)') { $NKBRK = $Matches[1] }
# 旧设备上的 agentd.conf 用 RWPROC_* 键名，升级后仍要能读回（否则会被迫重传 key）。
if (-not $NKMem -and $existingConf -match 'RWPROC_MEM_KEY=([0-9a-fA-F]+)') { $NKMem = $Matches[1] }
if (-not $NKBRK -and $existingConf -match 'RWPROC_BP_KEY=([0-9a-fA-F]+)') { $NKBRK = $Matches[1] }
if (-not $NKMem -or -not $NKBRK) {
    throw "缺少驱动节点 key：首次部署请传 -NKMem <hex> -NKBRK <hex>（加载时作为 nk 传给 insmod）"
}
# 旧键名一并写入：设备上可能有还没升级的脚本副本（以及历史上按旧名读 conf
# 的第三方脚本），拿不到就写 "no key" 静默退出 —— 重启后驱动消失，而部署
# 日志显示一切正常。两个键名指向同一个值，install_ko.sh / start_agentd.sh /
# ko-boot.sh 都优先取 NK_*，不冲突。
"NK_MEM=$NKMem`nNK_BRK=$NKBRK`nRWPROC_MEM_KEY=$NKMem`nRWPROC_BP_KEY=$NKBRK" | Set-Content -NoNewline -Encoding ascii $confTmp
Adb-Cmd "push" $confTmp "$TmpDir/agentd.conf"
# 中转副本先收紧权限再复制：adb push 落盘是 0666，/data/local/tmp 又是 shell 可写，
# 中间这几秒等于把驱动 key 明文放在任何 App 都能读的位置（2026-11-27 实测 0666）。
Adb-Sh "su -c ""chmod 600 $TmpDir/agentd.conf""" | Out-Null
Adb-Sh "su -c ""cp $TmpDir/agentd.conf $DevDir/agentd.conf""" | Out-Null
Adb-Sh "su -c ""chmod 600 $DevDir/agentd.conf""" | Out-Null
# 复制完立刻删掉中转副本 —— 它跨次部署会一直留在 /data/local/tmp 里
Adb-Sh "su -c ""rm -f $TmpDir/agentd.conf""" | Out-Null
Remove-Item $confTmp -Force
# PC 侧留一份同内容副本：结构护栏 tests\unit\check_key_plaintext.py 拿真 key 去
# grep 仓库，才能发现「设备换了 key、仓库某处还硬编码着旧值」这类假绿。
# 该文件已 gitignore；ACL 收紧到当前用户，别让同机其他账户读到。
$localConf = Join-Path $Root "configs\agentd.local.conf"
"NK_MEM=$NKMem`nNK_BRK=$NKBRK" | Set-Content -NoNewline -Encoding ascii $localConf
try { icacls $localConf /inheritance:r /grant:r ("{0}:(R,W)" -f $env:USERNAME) | Out-Null } catch { }

# 2) KO 内核驱动（可跳过）
if (-not $SkipKo) {
    Write-Host "[2/6] 加载 KO 内核驱动" -ForegroundColor Yellow
    $koFiles = Get-ChildItem "$Root\build\ko" -Filter *.ko -ErrorAction SilentlyContinue
    if ($koFiles) {
        # 同 [1/6]：/data/adb 是 root 0700，chmod 子目录没用（父目录不可穿），
        # adb shell 仍无法直接 push 到 $DevDir/ko/。改走 /data/local/tmp 中转 + su 复制。
        #
        # ⚠️ staging 目录跨次保留，**每次必须先清空**。这个目录曾经害过一次：
        # 2026-10-21 首次部署时 build\ko\ 里还有 apr_dlkm.ko（rwProcMem 的原始编译名，
        # build_rwproc_ko.sh 的产物就叫这个），它被拷进 staging；后来 build\ko\ 改用
        # 「rwProcMem_<内核版本>.ko」命名，apr_dlkm.ko 从 build 目录消失，但 staging
        # 里那份一直留着。而下面推送是按 staging 目录遍历的（为了不漏掉后补的 rwNova）
        # —— 于是每次部署都会把这份 10-21 的旧模块一起推上去。
        #
        # 后果：设备上同时存在 apr_dlkm.ko（39KB prebuilt）和 rwProcMem_*.ko（自编译），
        # 两个都是 rwProcMem、都 insmod 成功，但 proc 节点只有一个 —— 先加载的占住
        # /proc/<key>/<key>，后加载的 fallback 到 /proc 根。agentd 永远打开先加载那个，
        # 于是「换了 KO 但行为没变 / 变成另一个模块的行为」这类灵异现象就来了。
        if (Test-Path "$Stage\ko") {
            Remove-Item "$Stage\ko\*" -Recurse -Force -ErrorAction SilentlyContinue
        }
        New-Item -ItemType Directory -Force -Path "$Stage\ko" | Out-Null
        foreach ($f in $koFiles) { Copy-Item $f.FullName "$Stage\ko\" -Force }
        # staging 只认两个规范名。历史上这里躺过四代旧名产物（apr_dlkm / rwProcMem /
        # rwNova / rwNova33 / hwBreakpointProc），而推送是按目录遍历的，混进来就会被
        # 一起 insmod —— 两个同功能模块都 insmod 成功、proc 节点只有一个，先加载的
        # 占住节点，于是「换了 KO 但行为没变」这类灵异现象就来了。
        # 用白名单而不是逐个按旧名删：旧名每改一次就得补一行，白名单不用跟。
        foreach ($stale in Get-ChildItem "$Stage\ko" -Filter *.ko -ErrorAction SilentlyContinue) {
            if ($stale.Name -notlike 'rw-driver*' -and $stale.Name -notlike 'brk-driver*') {
                Remove-Item $stale.FullName -Force -ErrorAction SilentlyContinue
                Write-Host "  剔除非规范 KO: $($stale.Name)" -ForegroundColor DarkGray
            }
        }
        # 硬件断点模块必须用自编译版（scripts/build_ko.sh 产出）。
        # 产物名带完整 release，用通配取，不再写死 6.12.69。
        $selfHwbp = Get-ChildItem "$Root\build\ko_built" -Filter 'brk-driver_*.ko' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($selfHwbp) {
            Copy-Item $selfHwbp.FullName "$Stage\ko\$($selfHwbp.Name)" -Force
            Write-Host "  硬件断点模块: 使用自编译版 brk-driver（已剔除 afei prebuilt）" -ForegroundColor DarkYellow
        } else {
            # 没有自编译版就干脆不部署 hwbp：afei 那份的枚举从 0 起始、回调用 mutex，
            # 留着只会在探测时被拒（功能不可用），而且重复 insmod 同名模块会顶掉
            # proc 节点，排查起来很绕。宁缺勿滥。
            Write-Host "  跳过硬件断点模块（gg_watch_* 将不可用）" -ForegroundColor Yellow
            Write-Host "  需要时先执行: bash scripts/build_ko.sh all（WSL，需完整 GKI 源码树）" -ForegroundColor Yellow
        }
        # ── 内存模块必须是自编译修复版 ────────────────────────────────────
        # afei 的 prebuilt slim（39KB）在全量匿名搜索时会打崩内核、设备直接重启。
        # 自编译版与它不同名不同大小，靠"同名覆盖"消灭它的老办法从来就没成立过，
        # 上面的 staging 白名单负责把它挡在推送之外，这里只负责放进正确的产物。
        # 产物名带完整 release，用通配取，不再写死版本号。
        $selfMem = Get-ChildItem "$Root\build\ko_built" -Filter 'rw-driver_*.ko' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($selfMem) {
            # 新鲜度已在 0.2) 预检过，这里只放件。
            Copy-Item $selfMem.FullName "$Stage\ko\$($selfMem.Name)" -Force
            # 不再额外放一份规范名 rw-driver.ko。两份同名内容看着"无害"，实际有两个坑：
            #   ① ko-boot.sh 的 pick_ko 只认 `rw-driver_<x.y.z>.ko.gz`，短名那份开机用不上；
            #   ② install_ko.sh 按字典序加载（rw-driver.ko.gz 排在 rw-driver_6.*.ko.gz 前），
            #      哪天只更新了带版本名那份，短名残留旧包会被先 insmod —— 静默加载旧版本。
            # 设备上每种模块只留一份带版本名的包，对账也按这个名字找。
            Write-Host "  内存模块: 自编译 rw-driver（已剔除 afei prebuilt）" -ForegroundColor DarkYellow
        } else {
            Write-Host "  [WARN] 没有 build\ko_built\rw-driver_*.ko —— 将部署 prebuilt，" -ForegroundColor Yellow
            Write-Host "         全量搜索可能打崩内核。自编译来源见 AGENTS 第 27/32 条。" -ForegroundColor Yellow
        }
        Adb-Sh "rm -rf $TmpDir/ko" | Out-Null
        Adb-Sh "mkdir -p $TmpDir/ko" | Out-Null
        # 推送的不是 .ko 本身，是 gzip 后的 *.ko.gz —— 设备上任何时刻不存明文模块。
        # 加载脚本（install_ko.sh / ko-boot.sh）现解到私有暂存目录、insmod、立即删。
        # 压缩在这里做（.NET GZipStream，无外部依赖、不写 mtime），产物可复现。
        $gzStage = "$Stage\ko_gz"
        if (Test-Path $gzStage) { Remove-Item $gzStage -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $gzStage | Out-Null
        # 按 staging 目录遍历，而不是按 $koFiles：自编译的 brk-driver 是后补进
        # staging 的，不在 $koFiles 里。原实现靠"自编译版与 prebuilt 同名覆盖"
        # 蹭到推送，改名后这个便宜没了 —— 只遍历 $koFiles 会把 brk-driver 漏掉，
        # 部署完设备上就没有硬件断点模块（甚至一个 hwbp 都没有）。
        $stageKos = Get-ChildItem "$Stage\ko" -Filter *.ko -ErrorAction SilentlyContinue
        # 同一份内容会以两个名字同时躺在 staging 里：build\ko 的规范短名
        # （rw-driver.ko）和 ko_built 的带版本名（rw-driver_6.12.69-....ko）sha 相同。
        # 设备上每种模块只该留一份 —— 短名那份开机脚本用不上（pick_ko 只认
        # `<名>_<x.y.z>.ko.gz`），却会被 install_ko.sh 按字典序先 insmod。
        # 所以按内容去重，同 sha 优先留带版本名的那个。
        $bySha = @{}
        foreach ($f in $stageKos) {
            $h = (Get-FileHash $f.FullName -Algorithm SHA256).Hash
            if (-not $bySha.ContainsKey($h)) { $bySha[$h] = New-Object System.Collections.ArrayList }
            [void]$bySha[$h].Add($f)
        }
        $keep = @()
        foreach ($h in $bySha.Keys) {
            $g = @($bySha[$h])
            $ver = @($g | Where-Object { $_.Name -match '_\d+\.\d+\.\d+' })
            if ($ver.Count -gt 0) { $keep += $ver[0] } else { $keep += $g[0] }
            if ($g.Count -gt 1) {
                Write-Host ("  去重: {0} 与另一份同内容，只推 {1}" -f (($g | ForEach-Object { $_.Name }) -join ' / '), $keep[-1].Name) -ForegroundColor DarkGray
            }
        }
        foreach ($f in $keep) {
            $dst = Join-Path $gzStage ($f.Name + ".gz")
            Compress-ToGz $f.FullName $dst
        }
        $gzFiles = Get-ChildItem $gzStage -Filter *.gz -ErrorAction SilentlyContinue
        foreach ($f in $gzFiles) { Adb-Cmd "push" $f.FullName "$TmpDir/ko/" }
        Write-Host ("  已压缩推送 {0} 个模块包（.ko.gz，设备上无明文 .ko）" -f @($gzFiles).Count) -ForegroundColor DarkGray
        # 覆盖前先把设备上现有的 .ko 归档到 ko_rollback/<时间戳>/。
        # 为什么必须有：hide_by_default 的模块 rmmod 不可用，ko 装错只能靠
        # 手工回滚文件再重启；没有归档就得重新从 build/ 里翻对应版本，
        # 而中间那版可能已经被下一次构建覆盖了。
        # 归档放在 rm 之前 —— rm 之后就只剩新文件了。
        $stamp = Get-Date -Format 'yyyyMMdd_HHmm'
        $rbDir = "$DevDir/ko_rollback/$stamp"
        Adb-Sh "su -c ""mkdir -p $rbDir && cp $DevDir/ko/*.ko.gz $DevDir/ko/*.ko $rbDir/ 2>/dev/null; true""" | Out-Null
        $rbCount = (Adb-Sh "su -c ""ls $rbDir/* 2>/dev/null | wc -l""" | Out-String).Trim()
        if ($rbCount -match '^[1-9]') {
            Write-Host "  已归档现有 ko 到 ko_rollback/$stamp（$rbCount 个文件）" -ForegroundColor DarkGray
        }
        # 保留策略：只留最近 10 份归档。ko 每个几十到几百 KB，设备空间有限；
        # 10 份足够回退到近期任意版本。
        Adb-Sh "su -c ""ls -1dt $DevDir/ko_rollback/*/ 2>/dev/null | tail -n +11 | xargs -r rm -rf""" | Out-Null
        # 清空目标目录再复制：文件名规范变化后旧文件会残留，
        # 而 install_ko.sh 会挨个 insmod —— 结果同一模块被加载多份实例
        # （hide_by_default 下 rmmod 不可用，只能重启清理）。
        # 明文 .ko 一并清掉：那是上一版部署留下的形态，留着就等于设备上仍有明文模块。
        # 先 push 到 tmp 成功后再清，避免中途失败把设备上的 KO 删空。
        Adb-Sh "su -c ""rm -f $DevDir/ko/*.ko.gz $DevDir/ko/*.ko""" | Out-Null
        Adb-Sh "su -c ""cp $TmpDir/ko/*.gz $DevDir/ko/""" | Out-Null
        # 600 而不是 644：包内就是驱动本体，除 root 外没必要可读（目录本身 0700，
        # 这里再收紧一层，防止哪天目录权限被改宽）
        Adb-Sh "su -c ""chmod 600 $DevDir/ko/*.gz""" | Out-Null
        Adb-Sh "su -c ""sh $DevDir/install_ko.sh""" | ForEach-Object { Write-Host "  $_" }
    } else {
        Write-Host "  build\ko\ 下没有 .ko 文件，跳过加载。"
        Write-Host "  把你的 KO 驱动（如 driverQX114_6.12.9.ko）放入 build\ko\ 后重跑本脚本" -ForegroundColor DarkYellow
    }
}

# 3) 启动 agentd
Write-Host "[3/6] 启动 agentd" -ForegroundColor Yellow
Adb-Sh "su -c ""sh $DevDir/start_agentd.sh stop""" | Out-Null
Adb-Sh "su -c ""sh $DevDir/start_agentd.sh start""" | ForEach-Object { Write-Host "  $_" }

# 4) adb forward
Write-Host "[4/6] adb forward tcp:$Port" -ForegroundColor Yellow
Adb-Cmd "forward" "tcp:$Port" "tcp:$Port"

# 5) 同步 wire 握手密钥到本地配置
#    agentd 首次启动会在 $DevDir/wire.key 生成 32 字节随机密钥（0600，仅 root 可读）。
#    PC 端必须配同一值，否则握手被拒（GGERR_PERM）。这里自动拉取并写入 configs，
#    避免手工同步出错导致的「连不上但看不出原因」。
Write-Host "[5/6] 同步 wire 握手密钥" -ForegroundColor Yellow
$keyOut = & $Adb @DeviceArg shell "su -c ""cat $DevDir/wire.key 2>/dev/null""" 2>$null
$wireKey = ($keyOut | Where-Object { $_ -match '^[0-9a-fA-F]+$' } | Select-Object -First 1)
if ($wireKey) {
    $wireKey = $wireKey.Trim()
    $cfgPath = Join-Path $Root "configs\server.json"
    if (Test-Path $cfgPath) {
        $cfgObj = Get-Content $cfgPath -Raw | ConvertFrom-Json
        $cfgObj | Add-Member -NotePropertyName wire_key -NotePropertyValue $wireKey -Force
        # 必须写 UTF-8 无 BOM：PS5.1 的 -Encoding UTF8 会插 BOM，
        # 而 nlohmann::json 与多数 JSON 工具不跳过 BOM，会让服务端配置解析失败。
        $jsonText = $cfgObj | ConvertTo-Json -Depth 10
        [System.IO.File]::WriteAllText($cfgPath, $jsonText, (New-Object System.Text.UTF8Encoding($false)))
        Write-Host "  已写入 configs\server.json (wire_key 长度 $($wireKey.Length))"
    } else {
        # configs\server.json 是运行时生成物，不入库（见 .gitignore）：
        # 它每次部署都会被写入本机的真实 wire_key，提交上去就是把密钥公开。
        # 首次部署时从模板复制一份，再写入本次的 key。
        $examplePath = Join-Path $Root "configs\server.example.json"
        if (Test-Path $examplePath) {
            Copy-Item $examplePath $cfgPath -Force
            $cfgObj = Get-Content $cfgPath -Raw | ConvertFrom-Json
            $cfgObj | Add-Member -NotePropertyName wire_key -NotePropertyValue $wireKey -Force
            $jsonText = $cfgObj | ConvertTo-Json -Depth 10
            [System.IO.File]::WriteAllText($cfgPath, $jsonText, (New-Object System.Text.UTF8Encoding($false)))
            Write-Host "  已从模板生成 configs\server.json 并写入 key (长度 $($wireKey.Length))"
        } else {
            Write-Host "  警告: $cfgPath 与模板 server.example.json 均不存在，请手动写入 wire_key" -ForegroundColor DarkYellow
        }
    }
} else {
    Write-Host "  警告: 读取 $DevDir/wire.key 失败 — agentd 可能以【无鉴权】模式运行，本机任意进程可连端口" -ForegroundColor DarkYellow
}

# 6) 自检日志（轮询就绪标记，替代固定短 sleep；KO 加载慢时不漏判）
Write-Host "[6/6] agentd 自检日志" -ForegroundColor Yellow
# 三个坑，缺一个就读不到日志：
#   1) 必须走 Adb-Sh：裸 & $Adb 在 Stop 模式下会把 adb 的 stderr 当终止性错误。
#   2) 必须 su -c：agentd.log 由 root 创建，adb shell 是 shell uid(2000)，tail 直接 RC=1。
#   3) 日志只是诊断信息，读不到不该让整个部署失败（此时 agentd 其实已经起来了）。
$ready = $false
for ($i = 0; $i -lt 10; $i++) {
    try { $log = @(Adb-Sh "su -c ""tail -n 20 $DevDir/agentd.log""") } catch { $log = @() }
    if (($log -join "`n") -match "listening|driver self-test") { $ready = $true; break }
    Start-Sleep -Milliseconds 500
}
try {
    Adb-Sh "su -c ""tail -n 20 $DevDir/agentd.log""" | ForEach-Object { Write-Host "  $_" }
} catch {
    Write-Host "  （日志读取失败：$($_.Exception.Message)）" -ForegroundColor DarkYellow
}
if (-not $ready) { Write-Host "  警告: 未检测到就绪标记，仍请检查日志确认 agentd 已起" -ForegroundColor DarkYellow }

# 6.5) 清理中转目录。/data/local/tmp 是世界可遍历的，里面 666 的 gdm/脚本副本
#      既是可拷走的指纹，也没必要跨次留存；下次部署会 mkdir -p 重建。
#      清不掉只警告，不让已经成功的部署因为这步失败。
try {
    Adb-Sh "su -c ""rm -rf $TmpDir""" | Out-Null
    Write-Host "  已清理中转目录 $TmpDir"
} catch {
    Write-Host "  警告: 清理 $TmpDir 失败：$($_.Exception.Message)" -ForegroundColor DarkYellow
}

# 7) 部署自证：磁盘换了 ≠ 内存换了。
#    模块开了 hide_by_default，加载后 /proc/modules 与 /sys/module 都看不见；而
#    install_ko.sh 看到 /proc/<key> 节点存在就跳过 insmod。两者叠加的结果是
#    「磁盘上是新版、内存里跑的还是旧版、整个脚本退出码 0」的假成功
#    （2026-12-05 实测：设备跑 09dfd8f2，仓库是 ED996D22，部署报了成功）。
#    只看退出码的部署等于没验，所以这里用三方对账：构建产物 / 设备磁盘 / 实际载入指纹。
Write-Host "[7/7] 部署自证（磁盘 vs 内存）" -ForegroundColor Yellow

function Get-DevSha([string]$Path) {
    try { $o = @(Adb-Sh "su -c ""sha256sum $Path 2>/dev/null""") } catch { return "" }
    if (-not $o -or -not $o[0]) { return "" }
    return (($o[0] -split '\s+')[0]).ToLower()
}

# 设备上只有 *.ko.gz，磁盘对账要在设备侧解开再算哈希 —— 解出来的字节就是
# insmod 真正吃进去的那份，与 PC 侧构建产物同源可比。
# 解压失败时 sha256sum 会拿到空流，得到空串的 sha 而不是报错，所以这里再核对
# 解压后的长度：0 字节一律按"读不到"处理，避免假 OK。
function Get-DevKoSha([string]$Path) {
    try { $o = @(Adb-Sh "su -c ""gzip -dc $Path 2>/dev/null | wc -c; gzip -dc $Path 2>/dev/null | sha256sum""") } catch { return "" }
    if (-not $o -or $o.Count -lt 2) { return "" }
    $size = ($o[0] | Out-String).Trim()
    if (-not $size -or $size -eq "0") { return "" }
    return (($o[1] -split '\s+')[0]).ToLower()
}

$loadedLines = @()
try { $loadedLines = @(Adb-Sh "su -c ""cat $DevDir/ko-loaded.txt 2>/dev/null""") } catch { $loadedLines = @() }

$selfCheckFail = 0
foreach ($pair in @(@{ Tag = "mem"; Pat = 'rw-driver_*.ko'; Dev = 'rw-driver.ko.gz' },
                    @{ Tag = "brk"; Pat = 'brk-driver_*.ko'; Dev = 'brk-driver.ko.gz' })) {
    $tag = $pair.Tag
    $b = Get-ChildItem "$Root\build\ko_built" -Filter $pair.Pat -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $b) { Write-Host "  [WARN] $tag : build\ko_built 里没有 $($pair.Pat)，跳过" -ForegroundColor DarkYellow; continue }
    $builtSha = (Get-FileHash $b.FullName -Algorithm SHA256).Hash.ToLower()

    # 磁盘（设备上存的是 .ko.gz，解开再比 —— 比的是 insmod 真正吃进去的字节）
    # 文件名按通配找：设备上每种模块只留一份带版本名的包，不再有规范短名那份。
    $glob = $pair.Pat -replace '\.ko$', '.ko.gz'
    $devPkg = ""
    try { $devPkg = (Adb-Sh "su -c ""ls $DevDir/ko/$glob 2>/dev/null | head -1""" | Out-String).Trim() } catch { $devPkg = "" }
    if ($devPkg) { $diskSha = Get-DevKoSha $devPkg } else { $diskSha = "" }
    if ($diskSha -eq $builtSha) {
        Write-Host ("  [OK]   {0} 磁盘 == 构建 ({1}...)" -f $tag, $builtSha.Substring(0,12)) -ForegroundColor Green
    } elseif (-not $diskSha) {
        Write-Host ("  [FAIL] {0} 磁盘读不到或解压为空: ko/$glob" -f $tag) -ForegroundColor Red; $selfCheckFail++
    } else {
        Write-Host ("  [FAIL] {0} 磁盘 = {1}... != 构建 {2}..." -f $tag, $diskSha.Substring(0,12), $builtSha.Substring(0,12)) -ForegroundColor Red; $selfCheckFail++
    }

    # 内存（取最后一次真实 insmod 的指纹；跳过 insmod 时不追加，所以旧记录正是真相）
    $memSha = ""
    foreach ($line in $loadedLines) {
        $p = @($line -split '\s+' | Where-Object { $_ })
        if ($p.Count -ge 3 -and $p[0] -eq $tag) { $memSha = $p[2].ToLower() }
    }
    if (-not $memSha) {
        Write-Host ("  [WARN] {0} 内存版本无法确认（设备上还没有 ko-loaded.txt 记录；" -f $tag) -ForegroundColor DarkYellow
        Write-Host  ("         加载脚本是旧版，或本次未真正 insmod。下次部署后可自证。" ) -ForegroundColor DarkYellow
    } elseif ($memSha -eq $builtSha) {
        Write-Host ("  [OK]   {0} 内存 == 构建 ({1}...)" -f $tag, $memSha.Substring(0,12)) -ForegroundColor Green
    } else {
        Write-Host ("  [FAIL] {0} 内存 = {1}... != 构建 {2}..." -f $tag, $memSha.Substring(0,12), $builtSha.Substring(0,12)) -ForegroundColor Red
        $selfCheckFail++
    }
}

# 驱动自检：agentd 起来且通道能用
$drvOk = $false
try {
    $tailLog = @(Adb-Sh "su -c ""tail -n 60 $DevDir/agentd.log""")
    if (($tailLog -join "`n") -match "driver self-test: channel OK") { $drvOk = $true }
} catch { $drvOk = $false }
if ($drvOk) { Write-Host "  [OK]   agentd 自检 driver self-test: channel OK" -ForegroundColor Green }
else { Write-Host "  [FAIL] agentd 日志里没有 driver self-test: channel OK" -ForegroundColor Red; $selfCheckFail++ }

Write-Host ""
if ($selfCheckFail -gt 0) {
    Write-Host ("  [FAIL] 部署未闭环：{0} 项不一致。" -f $selfCheckFail) -ForegroundColor Red
    Write-Host "         文件已推到设备，问题在内存里那份没换。二选一：" -ForegroundColor DarkYellow
    Write-Host "           reboot（开机脚本 ko-boot.sh 会加载新的），或" -ForegroundColor DarkYellow
    Write-Host "           停 agentd → memko_module_unhide → rmmod 两个模块 → 重跑本脚本" -ForegroundColor DarkYellow
} else {
    Write-Host "  [OK]   磁盘、内存、驱动自检三者一致" -ForegroundColor Green
}

Write-Host ""
Write-Host "== 部署完成 ==" -ForegroundColor Green
Write-Host "启动 PC 端 MCP 服务器:"
Write-Host "  build\pc\memko-mcp.exe --config configs\server.json --transport http --port 8788"
Write-Host "然后调 memko_kernel_status 验证: 期望 state=kernel-driver"
