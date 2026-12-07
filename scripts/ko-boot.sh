#!/system/bin/sh
# ko-boot.sh — 内核模块开机自启（KernelSU service.d）
#
# 本文件由 scripts/deploy.ps1 生成并推送到 /data/adb/service.d/99-gg-ko.sh。
# 不要再手工编辑设备上那份 —— 改了会被下次部署覆盖。
#
# 与部署侧（scripts/install_ko.sh、scripts/deploy.ps1）的约定：
#   - 目录    /data/adb/memko
#   - 配置    /data/adb/memko/agentd.conf（0600），键名 NK_MEM / NK_BRK
#             （旧名 RWPROC_MEM_KEY / RWPROC_BP_KEY 仍被识别）
#   - 模块    ko/rw-driver_*.ko.gz（内存）、ko/brk-driver_*.ko.gz（断点）
#             文件名带版本后缀，insmod 时按当前内核挑选
#             设备上不存明文 .ko：解到 $D/.t（0700）→ insmod → 立刻删
#   - 参数    nk=<key>（proc_key= 是旧名别名，模块仍支持）
#
# 为什么这个脚本只做「兜底自启」而不复用 install_ko.sh：
#   install_ko.sh 负责完整的加载流程（含 SELinux 临时 permissive、状态探测、
#   逐个 insmod），开机阶段 SELinux 与用户态都还没起来，直接调它容易在
#   探测环节误判。这里做最小可用版本：只认 conf 里的 key、按内核挑文件、
#   节点已存在就跳过。
#
# 断点模块为什么也要开机加载：硬件断点是 gg_watch_* 的前提，
# 开机不加载的话每次重启都要手工 insmod。

D=/data/adb/memko
LOG=$D/ko-boot.log
CONF=$D/agentd.conf
# 实际载入的模块指纹（tag file sha256 epoch），由本脚本与 install_ko.sh 共同追加。
# deploy.ps1 读它判断「内存里跑的是不是仓库那份」——节点已存在时两处都会跳过
# insmod，磁盘换了内存没换而脚本照常报成功，只有这个文件能把那种状态暴露出来。
LOADED=$D/ko-loaded.txt

# 等用户态起来：模块本身不依赖用户态，但太早 insmod 会赶在
# 分区解密（/data 是 fbe 加密）之前，ko 读不到就白等一轮。
sleep 20

log() { echo "$(date) $1" >> "$LOG"; }

[ -f "$CONF" ] || { log "no conf"; exit 0; }

# 键名：新名优先，旧名兜底（与 install_ko.sh 的映射一致）
MEM_KEY=$(grep -E '^NK_MEM=' "$CONF" 2>/dev/null | cut -d= -f2)
[ -z "$MEM_KEY" ] && MEM_KEY=$(grep -E '^RWPROC_MEM_KEY=' "$CONF" 2>/dev/null | cut -d= -f2)
BRK_KEY=$(grep -E '^NK_BRK=' "$CONF" 2>/dev/null | cut -d= -f2)
[ -z "$BRK_KEY" ] && BRK_KEY=$(grep -E '^RWPROC_BP_KEY=' "$CONF" 2>/dev/null | cut -d= -f2)

if [ -z "$MEM_KEY" ] || [ -z "$BRK_KEY" ]; then
    log "no key in conf"
    exit 0
fi

# 只加载与当前内核版本号（x.y.z）一致的那份。文件名形如
# rw-driver_6.12.69-android16-6-4k.ko —— 版本号后面还带 release 后缀，
# 所以不能用「后缀 == 版本号」的整串比较，要从文件名里抽出 x.y.z 比。
KVER=$(uname -r | sed -n 's/^\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p')

pick_ko() {
    # $1 = 文件名前缀（如 rw-driver）。输出匹配的完整路径，无匹配则空。
    # 优先取 *.ko.gz（现行存储形态）；旧的明文 *.ko 兜底，避免历史设备重启后驱动消失。
    for f in "$D"/ko/"$1"_*.ko.gz "$D"/ko/"$1"_*.ko; do
        [ -f "$f" ] || continue
        v=$(echo "$(basename "$f")" | sed -n 's/.*_\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p')
        if [ -z "$v" ] || [ -z "$KVER" ] || [ "$v" = "$KVER" ]; then
            echo "$f"
            return 0
        fi
    done
    return 1
}

# 明文 .ko 只在 insmod 前后存在：解到 $D/.t（0700，与 ko/ 同上下文），用完即删。
# 不放 /dev 之类 tmpfs：那里的 SELinux 上下文是 device，enforcing 下 insmod 会被拒。
STAGE=$D/.t
mkdir -p "$STAGE" 2>/dev/null || true
chmod 700 "$STAGE" 2>/dev/null || true
trap 'rm -rf "$STAGE" 2>/dev/null || true' EXIT INT TERM

# insmod 一个模块：$1=源路径（可能是 .gz） $2=key $3=标签
load_one() {
    _src="$1"; _key="$2"; _tag="$3"
    [ -n "$_src" ] || { log "$_tag: no ko file"; return 0; }
    # 节点已存在说明模块在跑（hide_by_default 下 /proc/modules 看不到它，
    # 只能靠自己的 proc 节点判断）
    [ -d "/proc/$_key" ] && { log "$_tag: already loaded"; return 0; }
    case "$_src" in
        *.gz)
            _ko="$STAGE/$(basename "$_src" .gz)"
            if ! gzip -dc "$_src" > "$_ko" 2>/dev/null; then
                log "$_tag: decompress failed: $(basename "$_src")"
                rm -f "$_ko" 2>/dev/null
                return 0
            fi
            chmod 600 "$_ko" 2>/dev/null || true
            ;;
        *) _ko="$_src" ;;
    esac
    insmod "$_ko" nk="$_key" 2>>"$LOG"
    _rc=$?
    log "$_tag: insmod rc=$_rc file=$(basename "$_src")"
    # 开机也记指纹：开机加载是最常见的一条路径，漏记会让部署侧无法判断
    # "内存里是不是仓库那份"。格式与 install_ko.sh 一致（tag file sha256 epoch）。
    if [ "$_rc" -eq 0 ]; then
        _sha=$(sha256sum "$_ko" 2>/dev/null | cut -d' ' -f1)
        if [ -n "$_sha" ]; then
            printf '%s %s %s %s\n' "$_tag" "$(basename "$_ko")" "$_sha" "$(date +%s)" >> "$LOADED" 2>/dev/null || true
            tail -n 40 "$LOADED" > "$LOADED.tmp" 2>/dev/null && mv "$LOADED.tmp" "$LOADED" 2>/dev/null || true
        fi
    fi
    # 成败都删：盘上不留明文模块
    if [ "$_ko" != "$_src" ]; then rm -f "$_ko"; fi
}

MEM_KO=$(pick_ko rw-driver)
BRK_KO=$(pick_ko brk-driver)
load_one "$MEM_KO" "$MEM_KEY" "mem"
load_one "$BRK_KO" "$BRK_KEY" "brk"

# 开机唯一启动 agentd 的入口：两个模块加载完再拉起。历史遗留的
# service.d/90gdm.sh 文件名排序在前，会抢在本脚本 insmod 之前把 agentd 拉起来，
# 节点不存在时 attach 失败且不自愈；那条脚本由 deploy.ps1 删除，开机顺序统一在这里：
# 先 insmod，再 start agentd。start_agentd.sh 自带节点等待（这里压到 10s），
# 超时不阻断，留给 agentd 内置重试线程兜底。
if [ -x "$D/gdm" ]; then
    GG_NODE_WAIT_SEC=10 sh "$D/start_agentd.sh" start >> "$LOG" 2>&1
    log "agentd start rc=$?"
else
    log "agentd start skipped: $D/gdm 不存在或不可执行"
fi

log "boot done"
