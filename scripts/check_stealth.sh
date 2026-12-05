#!/system/bin/sh
# check_stealth.sh — 隐藏性自检（2026-10-23，2026-11-27 增补第 11/12 项，
# 2026-12-06 增补第 13 项 input 设备面）
#
# 把目前已知的所有"能否发现驱动"的检测面逐条跑一遍，输出 PASS/FAIL。
# 改完驱动/agentd 后跑这个，比逐条手工敲快。
# 11/12 是交付物静态特征（.ko 与 gdm 的 DWARF/符号/路径/key），
# 未 strip 的产物直接 FAIL —— 这些不需要 root 也能看出来。
#
# 用法：adb push 到设备后
#   su -c 'sh /data/adb/memko/check_stealth.sh'
#
# 退出码：有 FAIL 时为 1，便于脚本串联。

# 节点 key 不再写死在本脚本里：与 start_agentd.sh 共用同一份部署配置
# /data/adb/memko/agentd.conf（0600，由 deploy.ps1 生成）。
# 调试时仍可用环境变量 MEMKEY/BPKEY 显式覆盖。
CONF=/data/adb/memko/agentd.conf
[ -r "$CONF" ] && . "$CONF"
MEMKEY=${MEMKEY:-${NK_MEM:-}}
BPKEY=${BPKEY:-${NK_BRK:-}}
NPASS=0
NFAIL=0

ok()  { echo "[PASS] $1"; NPASS=$((NPASS + 1)); }
bad() { echo "[FAIL] $1"; NFAIL=$((NFAIL + 1)); }

echo "=== GG 隐藏性自检 ==="

# 没有 key 就没法判断节点/隐目录是否真的藏着，直接报错退出，不要用空模式跑出一堆假 PASS
if [ -z "$MEMKEY" ] || [ -z "$BPKEY" ]; then
    bad "缺少节点 key（$CONF 不可读且未设置 MEMKEY/BPKEY）"
    echo "=== 结果：PASS=$NPASS FAIL=$NFAIL ==="
    exit 1
fi

# 1. dmesg：模块的任何明文字符串都是指纹
#    2026-12-04 补：原关键字只覆盖 rwproc/rwnova，漏了改名后的 brk-driver /
#    rw-driver，以及 cfi_bypass 的 [rwcfi] 和 anti-ptrace 的 hwbp: —— 那三处
#    恰恰是 init 路径上真正会打日志的地方，漏掉就等于这项永远 PASS。
n=$(dmesg 2>/dev/null | grep -icE 'rwproc|rwnova|rwproc33|dmabuf: init|brk-driver|rw-driver|hwbp:|rwcfi')
[ "$n" -eq 0 ] && ok "dmesg 无模块痕迹" || bad "dmesg 有 $n 条痕迹"

# 2. /proc/modules：list_del_init 后应查不到
n=$(grep -icE 'rwnova|rwprocmem' /proc/modules 2>/dev/null)
[ "$n" -eq 0 ] && ok "/proc/modules 不可见" || bad "/proc/modules 仍可见（$n 条）"

# 3. /sys/module：kobject_del 后应查不到
n=$(ls /sys/module 2>/dev/null | grep -icE 'rwnova|rwprocmem')
[ "$n" -eq 0 ] && ok "/sys/module 不可见" || bad "/sys/module 仍可见（$n 条）"

# 4. ls /proc：readdir 过滤（kprobe hook proc_root_readdir）
#    锁文件 gg_lk / gg_mm（单实例锁）也必须在枚举里消失，否则它自己就是指纹。
n=$(ls /proc 2>/dev/null | grep -cE "$MEMKEY|$BPKEY|^gg_lk$|^gg_mm$")
[ "$n" -eq 0 ] && ok "ls /proc 查不到节点目录与锁文件" || bad "ls /proc 能看到节点目录或锁文件"

# 5. 节点权限：必须 0600（root only）。0666 等于"任何 App 都能开"
perm=$(ls -l "/proc/$MEMKEY/$MEMKEY" 2>/dev/null | cut -d' ' -f1)
case "$perm" in
    -rw-------) ok "节点权限 0600（$perm）" ;;
    '')         bad "节点不存在（/proc/$MEMKEY/$MEMKEY）" ;;
    *)          bad "节点权限是 $perm，期望 -rw-------" ;;
esac

# 6. agentd 的 fd 表：proc 节点链接 = 扫 fd 表就能发现，不需要知道 key
pid=$(pidof gdm 2>/dev/null)
if [ -n "$pid" ]; then
    n=$(ls -l "/proc/$pid/fd" 2>/dev/null | grep -cE "/proc/$MEMKEY|/proc/$BPKEY")
    [ "$n" -eq 0 ] && ok "agentd fd 表无 proc 节点链接" \
                   || bad "agentd fd 表有 $n 个节点链接（扫 fd 表即可发现）"

    n=$(ls -l "/proc/$pid/fd" 2>/dev/null | grep -cE 'anon_inode:\[eventpoll\]|anon_inode:dmabuf')
    # 6.12 上驱动把 anon inode 命名成 [eventpoll]（AGENTS 43），老名 dmabuf 也认。
    # 2026-11-28 起**两个模块**都走匿名通道：断点模块的 CONFIG_USE_ANON_CHANNEL
    # 已打开（见 ko/brk-driver/ver_control.h 与
    # AGENTS.driver.md 第 65 条）。期望 >=2：内存模块 + 断点模块各一个；
    # 只有 1 个说明断点模块那条没升级成功、回落到了 proc read。
    [ "$n" -ge 2 ] && ok "匿名 fd 数 $n（内存+断点两个模块都已升级）" \
                   || bad "匿名 fd 数 $n，期望 >=2（内存+断点；少的那条回落 proc 了）"

    n=$(ls -l "/proc/$pid/fd" 2>/dev/null | grep -c 'anon_inode:rwproc')
    [ "$n" -eq 0 ] && ok "无 anon_inode:rwproc 指纹" \
                   || bad "fd 名仍是 anon_inode:rwproc（应改成 [eventpoll]）"
else
    bad "agentd(gdm) 未运行，跳过 fd 表检查"
fi

# 7. kallsyms：模块符号不应出现在全局符号表里
#    2026-12-04 补：模块已改名，只 grep rwNova 恒为 0，是假 PASS。
n=$(grep -cE '\[(rwNova|rwproc|rw-driver|brk-driver)' /proc/kallsyms 2>/dev/null)
[ "$n" -eq 0 ] && ok "kallsyms 无模块符号" || bad "kallsyms 有 $n 个模块符号"

# 8. debugfs kprobe 表：hide_procfs_dir 用 kprobe hook proc_root_readdir，
#    anti-ptrace 用 kretprobe hook arch_ptrace。探针本体消不掉，但登记表的
#    唯一暴露出口是 /sys/kernel/debug/kprobes —— 两个模块 init 时已用
#    debugfs_lookup_and_remove 把整个目录摘掉（hide_debugfs_kprobes.h）。
#    2026-12-04 改判据：挂上 debugfs 后 kprobes 目录必须不存在；
#    若目录还在，再看探针条数是否 <=2（判断隐藏层是否同时失效）。
KPL=/sys/kernel/debug/kprobes/list
[ -r "$KPL" ] || mount -t debugfs none /sys/kernel/debug 2>/dev/null
if [ ! -e /sys/kernel/debug/kprobes ]; then
    ok "debugfs 已无 kprobes 目录（登记表不可见）"
elif [ -r "$KPL" ]; then
    n=$(grep -c 'proc_root_readdir' "$KPL" 2>/dev/null)
    if [ "$n" -eq 0 ]; then
        bad "kprobes 目录还在且表里无 proc_root_readdir（隐藏没装上？）"
    elif [ "$n" -le 2 ]; then
        bad "kprobes 目录还在，探针 $n 条（目录摘除未生效）"
    else
        bad "kprobes 目录还在，探针 $n 条（>2 = 多实例叠加）"
    fi
else
    bad "kprobes 目录还在但 list 不可读"
fi

# 9. 非 root（uid 2000 shell）能否打开节点
if command -v su >/dev/null 2>&1; then
    if su shell -c "head -c 1 /proc/$MEMKEY/$MEMKEY" >/dev/null 2>&1; then
        bad "非 root 能打开节点（权限没生效）"
    else
        ok "非 root 打开被拒绝"
    fi
fi

# 10. 模块是否真的可用（隐藏不能以功能为代价）
#
# 判定范围必须锚在「本次启动」，不能看 tail -c N：agentd 每来一条命令都写
# 一行日志时，UI 轮询几小时就能把文件刷到一万多行，尾部窗口里全是业务行，
# 启动期的 self-test 结论被挤出去 → 误报 FAIL（2026-10-23 靶场实测踩到）。
# 做法：取最后一次 "starting (port=" 之后的全部内容再 grep；连启动标记都
# 没有（日志被 rotate）时退回全文件 grep —— 有 channel OK 就说明模块可用。
if [ -n "$pid" ]; then
    LOG=/data/adb/memko/agentd.log
    if awk '/starting \(port=/{buf=""} {buf=buf $0 "\n"} END{printf "%s", buf}' "$LOG" 2>/dev/null | grep -q 'channel OK'; then
        ok "agentd self-test channel OK（本次启动）"
    elif grep -q 'channel OK' "$LOG" 2>/dev/null; then
        ok "agentd self-test channel OK（历史日志，无启动标记）"
    else
        bad "agentd 日志里没有 channel OK"
    fi
fi

# 11. 模块包静态特征（2026-11-27；2026-12-06 改为检查 .ko.gz）
#     设备上不该再有明文 .ko：驱动以 gzip 存放，加载时现解、insmod 完即删。
#     所以这里先判"有没有明文 .ko"（有就是 FAIL），再把 gzip 解开查构建机痕迹。
#     .debug_* 只可能来自未 strip 的产物；.symtab 反过来必须保留（内核加载要解析重定位）。
#     不依赖 readelf/llvm-objdump：段名与字符串都是 ASCII，tr 掉 NUL 后直接 grep。
KO_DIR=/data/adb/memko/ko
CHK=/data/adb/memko/.chk
if [ -d "$KO_DIR" ]; then
    n=$(ls "$KO_DIR"/*.ko 2>/dev/null | wc -l)
    [ "$n" -eq 0 ] && ok "ko/ 下无明文 .ko（只有压缩包）" \
                   || bad "ko/ 下有 $n 个明文 .ko（应只存 *.ko.gz）"

    rm -rf "$CHK" 2>/dev/null; mkdir -p "$CHK" 2>/dev/null; chmod 700 "$CHK" 2>/dev/null
    for pkg in "$KO_DIR"/*.ko.gz; do
        [ -f "$pkg" ] || continue
        b=$(basename "$pkg")
        ko="$CHK/${b%.gz}"
        if ! gzip -dc "$pkg" > "$ko" 2>/dev/null || [ ! -s "$ko" ]; then
            bad "$b 解压失败或为空（包损坏，重启后加载会失败）"
            rm -f "$ko" 2>/dev/null
            continue
        fi
        if tr -d '\000' < "$ko" 2>/dev/null | grep -qE '\.debug_(info|line|str|abbrev)'; then
            bad "$b 内含 .debug_*（未 strip）"
        else
            ok "$b 无 .debug_*"
        fi
        if tr -d '\000' < "$ko" 2>/dev/null | grep -q '\.symtab'; then
            ok "$b 保留 .symtab（加载必需）"
        else
            bad "$b 缺 .symtab（内核加载会失败）"
        fi
        n=$(tr -d '\000' < "$ko" 2>/dev/null | grep -cE '/mnt/[a-z]/|/home/[^/]+/|/Users/')
        [ "$n" -eq 0 ] && ok "$b 无构建机绝对路径" || bad "$b 含构建机绝对路径"
        n=$(tr -d '\000' < "$ko" 2>/dev/null | grep -c "$MEMKEY")
        [ "$n" -eq 0 ] && ok "$b 无驱动 key 明文" \
                       || bad "$b 含驱动 key 明文（运行期常量，需改代码：运行期传入或加载后擦除）"
        rm -f "$ko" 2>/dev/null
    done
    rm -rf "$CHK" 2>/dev/null

    # 自解压暂存目录必须不存在（或空）—— 加载完还留着明文模块，等于白做压缩
    if [ -d /data/adb/memko/.t ]; then
        n=$(ls /data/adb/memko/.t 2>/dev/null | wc -l)
        [ "$n" -eq 0 ] && ok "自解压暂存目录已清空" \
                       || bad "自解压暂存目录残留 $n 个文件（明文模块没删）"
    else
        ok "自解压暂存目录不存在（加载后已清理）"
    fi
else
    bad "找不到 $KO_DIR，无法检查模块包静态特征"
fi

# 12. agentd 二进制静态特征：可执行文件不需要 .symtab，带着就是白送符号名；
#     部署路径/模块名则是 strings 一眼能捞到的指纹。
AGENTD=/data/adb/memko/gdm
[ -f "$AGENTD" ] || AGENTD=/data/adb/memko/memko-agentd
if [ -f "$AGENTD" ]; then
    if tr -d '\000' < "$AGENTD" 2>/dev/null | grep -qE '\.debug_(info|line|str|abbrev)'; then
        bad "agentd 残留 .debug_*（未 strip）"
    else
        ok "agentd 无 .debug_*"
    fi
    if tr -d '\000' < "$AGENTD" 2>/dev/null | grep -q '\.symtab'; then
        ok "agentd 保留 .symtab（崩溃回溯用，允许；强制要求只针对 .ko）"
    else
        ok "agentd 已去 .symtab"
    fi
    n=$(tr -d '\000' < "$AGENTD" 2>/dev/null | grep -c '/data/adb/memko')
    [ "$n" -eq 0 ] && ok "agentd 无部署路径明文" || bad "agentd 含部署路径明文"
    n=$(tr -d '\000' < "$AGENTD" 2>/dev/null | grep -cE 'rwproc33|rwNova')
    [ "$n" -eq 0 ] && ok "agentd 无模块名指纹" || bad "agentd 含模块名指纹"
    n=$(tr -d '\000' < "$AGENTD" 2>/dev/null | grep -c "$MEMKEY")
    [ "$n" -eq 0 ] && ok "agentd 无驱动 key 明文" || bad "agentd 含驱动 key 明文"
else
    bad "找不到 agentd 二进制（$AGENTD）"
fi

# 13. input 设备面（2026-12-06）：触摸注入复用真实触屏，不再注册虚拟设备。
#     这条防的是"退回旧实现"的回归 —— 一旦驱动又 input_register_device，就会在
#     /proc/bus/input/devices 多一段（0444，**任何 app 都能读**，是这套东西最廉价
#     的暴露面），dumpsys input 多一个 deviceId，/dev/input 多一个节点。
#     判据不写死设备条数（系统升级会加设备），只锚三个不变量：
#       - focaltech_ts 只允许 1 段（降级路径会用同名注册，等于多出第二块触屏）
#       - /devices/virtual/input/ 只允许 1 段（真机基线是 uinput-xiaomi；驱动注册的
#         虚拟设备同样落在 virtual 下，多出第 2 段就是回归）
#       - 全文不许出现 memko / ghost / inject 之类命名
INDEV=/proc/bus/input/devices
if [ -r "$INDEV" ]; then
    n=$(grep -c '^N: Name=' "$INDEV" 2>/dev/null)
    f=$(grep -c '^N: Name="focaltech_ts"' "$INDEV" 2>/dev/null)
    v=$(grep -c '^S: Sysfs=/devices/virtual/input/' "$INDEV" 2>/dev/null)
    s=$(grep -ciE 'memko|ghost|inject' "$INDEV" 2>/dev/null)
    [ "$f" -eq 1 ] && ok "input 面只有 1 段真实触屏（共 $n 个设备）" \
                   || bad "input 面有 $f 段 focaltech_ts（期望 1，多出的是驱动注册的虚拟设备）"
    [ "$v" -eq 1 ] && ok "virtual/input 仅基线 1 段" \
                   || bad "virtual/input 有 $v 段（期望 1 = uinput-xiaomi；多出即驱动注册了设备）"
    [ "$s" -eq 0 ] && ok "input 面无 memko/ghost 命名" \
                   || bad "input 面有 $s 处可疑命名"
else
    bad "读不到 $INDEV"
fi

echo "=== 结果：PASS=$NPASS FAIL=$NFAIL ==="
[ "$NFAIL" -eq 0 ] || exit 1
