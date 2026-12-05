#!/system/bin/sh
# install_ko.sh — 加载 KO 内核驱动（外挂圈子方式：insmod，不依赖 KPM/KPatch-Next）
# 用法: su -c 'sh /data/adb/memko/install_ko.sh'
#
# 说明：
#   - **设备上不存明文 .ko**：驱动以 gzip 压缩后放在 /data/adb/memko/ko/（*.ko.gz）。
#     加载时解到私有暂存目录（$DIR/.t，0700）→ insmod → 立即删除，全程只活几百毫秒。
#     这样即使有人拿到 root 去翻部署目录，翻到的是一坨 gzip 流，strings 里没有
#     模块名、没有符号名、没有路径。明文 .ko 只在 insmod 那一下存在于内存盘上。
#   - 兼容：ko/ 下如果还有旧的明文 .ko，照旧加载（并打一行提示），不再新增这种文件。
#   - 文件名可带版本号（如 rw-driver_6.12.69-android16-6-4k.ko.gz），agentd 会按
#     版本族模式（默认 6.12.*）选择加载，同族补丁号任意均可加载
#   - SELinux：仅加载期间临时 permissive，完成后立即恢复 enforcing
#     （长期 permissive 是反作弊最高优先级检测点）
#   - dev 型 KO 的设备节点由 agentd 启动时按 /proc/misc 自动创建
set -e

DIR=/data/adb/memko
KO_DIR=$DIR/ko
LOG=$DIR/install_ko.log
LOADED=$DIR/ko-loaded.txt
CONF=$DIR/agentd.conf

# 日志里会写环境与加载细节，但**不能出现 key 明文**：
#   - 文件创建时就按 0600 建（umask 0077 后再 touch），不留"先 644 再 chmod"的可读窗口
#   - 旧版本留下的 644 日志在这里一并收紧（内容里的历史 key 由部署侧一次性清洗）
umask 077
[ -f "$LOG" ] || : > "$LOG"
chmod 600 "$LOG" 2>/dev/null || true

log() { echo "[install_ko] $1" | tee -a "$LOG"; }

# ── 自解压暂存目录 ────────────────────────────────────────────────────────
# 明文 .ko 只在 insmod 前后这几百毫秒里存在，位置选在部署目录内的私有子目录
# （0700，与 ko/ 同文件系统、同 SELinux 上下文 —— 换到 /dev 这类 tmpfs 上
# 上下文会变成 device，enforcing 下 insmod 可能被拒，开机路径尤其明显）。
# 退出（含 set -e 提前退出）一律清掉，不留半截。
STAGE=$DIR/.t
rm -rf "$STAGE" 2>/dev/null || true
mkdir -p "$STAGE" 2>/dev/null || true
chmod 700 "$STAGE" 2>/dev/null || true
trap 'rm -rf "$STAGE" 2>/dev/null || true' EXIT INT TERM

# 把「存储形态」变成「可 insmod 的路径」。*.gz 现解，明文原样返回。
# 输出到 stdout，失败返回非 0（调用方按失败处理，不要静默跳过）。
stage_ko() {
    _src="$1"
    case "$_src" in
        *.gz)
            _out="$STAGE/$(basename "$_src" .gz)"
            gzip -dc "$_src" > "$_out" 2>/dev/null || return 1
            chmod 600 "$_out" 2>/dev/null || true
            echo "$_out"
            ;;
        *)  echo "$_src" ;;
    esac
}

# key 在日志/控制台里只以不可逆指纹出现：长度 + md5 前 8 位，够区分"换没换 key"，
# 又反推不出 key 本身。
key_tag() {
    printf '%s' "$1" | md5sum | cut -c1-8
}

# 记录"这一次真正 insmod 进去的是哪个文件、什么哈希"。
#
# 为什么需要它：模块开了 hide_by_default，加载后从 /proc/modules 与 /sys/module
# 都看不见，唯一能判断"在跑的是哪一份"的迹象是 /proc/<key> 节点存在。而本脚本
# 看到节点存在就跳过 insmod —— 于是会出现「磁盘上的 .ko 已换成新版，内存里还是
# 旧版，而脚本全程退出码 0」的假成功（2026-12-05 实际遇到：设备跑 09dfd8f2，
# 仓库是 ED996D22，部署报成功）。
#
# 部署侧（scripts/deploy.ps1 [7/7]）读这个文件，与构建产物哈希比对，才能区分
# 「换了并生效」与「换了但没生效」。跳过 insmod 时不写，保留上次的真实记录 ——
# 那正是需要被看出来的状态。
record_loaded() {
    _tag="$1"; _file="$2"
    _sha=$(sha256sum "$_file" 2>/dev/null | cut -d' ' -f1)
    [ -n "$_sha" ] || return 0
    printf '%s %s %s %s\n' "$_tag" "$(basename "$_file")" "$_sha" "$(date +%s)" >> "$LOADED" 2>/dev/null || return 0
    chmod 600 "$LOADED" 2>/dev/null || true
    # 只留最近 40 条：这是"最近几次实际加载"的流水，不是长期日志
    tail -n 40 "$LOADED" > "$LOADED.tmp" 2>/dev/null && mv "$LOADED.tmp" "$LOADED" 2>/dev/null || true
}

# 驱动 proc 节点 key 是运行期 insmod 参数（模块里已无编译期默认值）。
# 与 agentd 共用同一份部署配置，缺了直接拒绝加载 —— 否则模块 init 会 -EINVAL。
if [ ! -r "$CONF" ]; then
    log "[FAIL] 缺少 $CONF（insmod 需要 nk，拒绝加载）"
    log "       由 scripts/deploy.ps1 生成；或手工写入 NK_MEM=<hex> / NK_BRK=<hex>（0600）"
    exit 3
fi
. "$CONF"
# 旧设备 conf 用 RWPROC_MEM_KEY/RWPROC_BP_KEY；映射到新名后继续走同一套校验。
[ -z "$NK_MEM" ] && [ -n "$RWPROC_MEM_KEY" ] && NK_MEM="$RWPROC_MEM_KEY"
[ -z "$NK_BRK" ] && [ -n "$RWPROC_BP_KEY" ] && NK_BRK="$RWPROC_BP_KEY"
if [ -z "$NK_MEM" ] || [ -z "$NK_BRK" ]; then
    log "[FAIL] $CONF 里 NK_MEM / NK_BRK 不完整，拒绝加载"
    exit 3
fi
case "$NK_MEM$NK_BRK" in
    *[!0-9a-fA-F]*) log "[FAIL] $CONF 里的 key 不是十六进制，拒绝加载"; exit 3 ;;
esac

log "== 环境检查 =="
[ "$(id -u)" = "0" ] || { log "需要 root (su) 运行"; exit 1; }
log "内核: $(uname -r)"
log "SELinux: $(getenforce 2>/dev/null || echo unknown)"

# 1) SELinux 临时 permissive（社区 KO 普遍需要），完成后恢复 enforcing
SE_BEFORE=$(cat /sys/fs/selinux/enforce 2>/dev/null || echo 0)
if [ "$SE_BEFORE" = "1" ]; then
    setenforce 0 2>/dev/null || log "setenforce 0 失败（可能已 permissive）"
    log "SELinux 已临时设为: $(getenforce 2>/dev/null)"
fi

# 2) 检查 KO 文件
# 存储形态优先 *.ko.gz（设备上不存明文）；旧的明文 *.ko 仍认，但每次都会提示。
KOS=$(ls "$KO_DIR"/*.ko.gz 2>/dev/null || true)
LEGACY_KOS=$(ls "$KO_DIR"/*.ko 2>/dev/null || true)
if [ -n "$LEGACY_KOS" ]; then
    log "[WARN] ko/ 下还有明文 .ko（旧部署残留，加载后请清理）：$(echo "$LEGACY_KOS" | xargs -n1 basename | tr '\n' ' ')"
fi
KOS="$KOS $LEGACY_KOS"
if [ -z "$(echo $KOS)" ]; then
    log "ko/ 目录下没有驱动包（*.ko.gz）。把 gzip 压缩后的模块放进去，或跑 scripts/deploy.ps1"
    exit 2
fi

# 3) 逐个加载（按内核版本挑选 + 已加载跳过）
# 同一模块可能同时存在多份、分别对应不同内核（如 6.12.23 与 6.12.69）。
# 文件名规范：<模块名>_<x.y.z>.ko —— 只加载与当前内核完全一致的那份，
# 否则会把给别的机器编的模块 insmod 上去（vermagic 拒绝，或更糟：勉强加载后崩）。
KVER_SHORT=$(uname -r | sed -n 's/^\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p')
log "当前内核: ${KVER_SHORT:-unknown}（多版本 KO 只加载匹配的）"

# 探测模块是否已经在跑：只看它自己创建的 proc 节点（key 来自 agentd.conf）。
#   输出 alive  —— /proc/<key>/<key> 存在且可 open（模块在跑）
#        absent —— 节点不存在（未加载）
#        stale  —— 目录/节点残留但打不开（存量节点，无法确认，必须报错而不是猜）
#        error  —— 连 /proc 都进不去（无法确认）
# 为什么必须主动探测、不能依赖 insmod 的 EEXIST：
#   hide_by_default 会把模块从全局 module 链表里摘掉（list_del_init），
#   内核 find_module() 因此看不见它 —— 对已加载的隐藏模块再 insmod **不会**返回
#   EEXIST，而是真的加载第二份实例（两份各自注册 proc 节点与 kprobe，
#   只能靠重启清掉）。2026-11-27 实测：两次 deploy 之间没重启，两次都报
#   "加载成功"，即设备上同时跑着两份。
# 仅用于验证失败路径（正常部署不要设置）：GG_KO_PROBE_FAIL=1 强制进入 error 分支。
probe_module_state() {
    _p="/proc/$1/$1"
    if [ ! -d /proc ]; then echo error; return 0; fi
    if [ -n "$GG_KO_PROBE_FAIL" ]; then echo error; return 0; fi
    if [ -e "$_p" ]; then
        if ( : < "$_p" ) 2>/dev/null; then echo alive; else echo stale; fi
        return 0
    fi
    [ -d "/proc/$1" ] && { echo stale; return 0; }
    echo absent
}

# 探测失败时提前退出也必须把 SELinux 恢复回去：长期 permissive 是反作弊最高
# 优先级检测点，不能因为一条 early exit 留在 permissive。
restore_selinux_early() {
    if [ "$SE_BEFORE" = "1" ]; then
        setenforce 1 2>/dev/null || log "setenforce 1 失败"
        log "SELinux 已恢复: $(getenforce 2>/dev/null)"
    fi
}

for src in $KOS; do
    # 版本与模块名都从「源文件名」判：*.ko.gz 去掉两层后缀，兼容旧明文 *.ko
    name=$(basename "$src")
    name=${name%.gz}
    name=${name%.ko}

    # 提取文件名里的 x.y.z；build_ko.sh 的产物名带完整 release
    # （rw-driver_6.12.69-android16-6-4k），不能要求版本号在末尾。
    # 没有版本后缀则不筛选（兼容旧命名）。
    kov=$(echo "$name" | sed -n 's/.*_\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p')
    if [ -n "$kov" ] && [ -n "$KVER_SHORT" ] && [ "$kov" != "$KVER_SHORT" ]; then
        log "跳过: $name（对应内核 $kov，当前 $KVER_SHORT）"
        continue
    fi

    # proc_key 必须按模块分配：内存模块用 MEM key，断点模块用 BP key
    case "$name" in
        rw-driver*)  KEYVAL="$NK_MEM" ;;
        brk-driver*) KEYVAL="$NK_BRK" ;;
        # 旧名兼容：设备上可能还留着上一次部署的 rwNova33.ko（deploy.ps1 已不再
        # 推送这个文件名，但历史设备上还有）。给它 MEM key，走同样的 alive
        # 探测 —— 内存模块已加载时会被跳过，不会重复 insmod。
        rwNova33*)   KEYVAL="$NK_MEM" ;;
        *)           KEYVAL="" ;;
    esac

    # 3.1) 已知 key 的模块：加载前主动探测，已加载则跳过（见 probe_module_state 注释）
    if [ -n "$KEYVAL" ]; then
        case "$(probe_module_state "$KEYVAL")" in
            alive)
                log "已加载: $name（检测到 /proc/<key> 节点，跳过）"
                continue ;;
            stale)
                log "[FAIL] $name: /proc/<key> 节点存在但打不开（残留）—— 状态无法确认，拒绝加载；请重启后再部署"
                restore_selinux_early
                exit 4 ;;
            error)
                log "[FAIL] $name: 探测失败（无法确认模块是否已加载）—— 拒绝加载，不猜"
                restore_selinux_early
                exit 4 ;;
        esac
    fi

    # 3.2) 没有 key 的模块（旧/第三方 KO）只能按 /proc/modules 判断
    if grep -q "^${name} " /proc/modules 2>/dev/null; then
        log "已加载: $name（跳过）"
        continue
    fi

    if [ -n "$KEYVAL" ]; then
        KEYARG="nk=$KEYVAL"
        # 日志只记长度 + md5 前缀；key 明文只进 insmod 的参数
        KEYDESC="nk=<${#KEYVAL} hex, md5:$(key_tag "$KEYVAL")>"
    else
        KEYARG=""
        KEYDESC=""
    fi
    # 现解到私有暂存目录：明文 .ko 从这一步才开始存在，insmod 完立刻删
    ko=$(stage_ko "$src") || {
        log "[FAIL] 解压失败: $(basename "$src")（文件损坏或被截断）"
        restore_selinux_early
        exit 5
    }
    log "insmod $ko $KEYDESC"
    set +e
    err=$(insmod "$ko" $KEYARG 2>&1)
    rc=$?
    set -e
    if [ $rc -eq 0 ]; then
        log "加载成功: $name"
        # 记下这次真正载入的指纹（供 deploy.ps1 判断内存版本，见 record_loaded 注释）。
        # 必须在删暂存文件之前算 —— 那才是内核真正吃进去的那份字节。
        case "$name" in
            rw-driver*)  record_loaded mem "$ko" ;;
            brk-driver*) record_loaded brk "$ko" ;;
        esac
    elif echo "$err" | grep -qi "exists"; then
        # 兜底分支：理论上走不到 —— 隐藏模块已从 module 链表摘掉，重复 insmod
        # 不会给 EEXIST（那正是本文件改成主动探测的原因）。真落到这里说明
        # 探测判据和模块行为对不上，按"已加载"记一笔但仍要能看出异常。
        log "已加载: $name（insmod 返回 EEXIST；探测未命中，请复核 key）"
    else
        log "加载失败: $name -> $err"
    fi
    # 无论成败都删：失败的半截模块同样不该留在盘上
    if [ "$ko" != "$src" ]; then rm -f "$ko"; fi
done

# 4) 恢复 SELinux enforcing
if [ "$SE_BEFORE" = "1" ]; then
    setenforce 1 2>/dev/null || log "setenforce 1 失败"
    log "SELinux 已恢复: $(getenforce 2>/dev/null)"
fi

# 5) 汇总
# 注意：模块开了 hide_by_default 后 /proc/modules 里看不到它们，
# 这里为空是正常的，判断是否成功要看上面的 insmod 结果。
log "== 相关模块（hide 后可能为空，属正常）=="
grep -iE "rwProc|hwBreakpoint|rwNova|apr_dlkm" /proc/modules 2>/dev/null | tee -a "$LOG" || true

log "KO 加载完成。启动 agentd 后可用 memko_kernel_status 自检"
log "（期望 state=kernel-driver）"
