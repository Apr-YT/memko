#!/usr/bin/env bash
# build_ko.sh — GG-mcp 内核模块统一构建入口
#
# 一条命令完成：内核树配置 → 布局探针 → 编译 → strip → CRC 修补 → 落位。
# 模块差异走 mod_field() 配置表；两个旧脚本（build_rwproc_ko.sh /
# build_hwbp_ko.sh）已于 2026-12-04 删除，回退看 git 历史。
#
# 为什么统一配树：rw-driver 旧脚本假定 KERN_SRC 已配好，brk-driver 旧脚本自己配一次。
# 两个模块共用一棵树时必须先跑 brk-driver 再跑 rw-driver，这个顺序只写在注释里，
# 换人操作必踩。这里只配一次，顺序由目标参数决定。
#
# 用法：
#   KERN_SRC=/root/... DEV_KO_DIR=/vendor/lib/modules bash scripts/build_ko.sh all
#   bash scripts/build_ko.sh rwproc         # 只编 rw-driver
#   bash scripts/build_ko.sh hwbp           # 只编 brk-driver
#   bash scripts/build_ko.sh release        # 编两个模块并打单文件发布包
#   bash scripts/build_ko.sh --list         # 模块表
#   bash scripts/build_ko.sh --dry-run      # 打印展开后的计划，不执行
#
# 环境变量（优先于 ko/build.env）：
#   KERN_SRC       GKI 源码树
#   DEVICE_MODEL   机型名，到 ko/configs/ 里取 <release>_<机型>.config（默认见 build.env）
#   DEVICE_CONFIG  设备 config 的显式路径或机型名；设了就压过 DEVICE_MODEL
#   DEV_KO_DIR     设备厂商 .ko 目录，默认 build/devmod/all，用于 CRC 映射
#   NDK            可选；不设则用 PATH 里的 clang
#   OUT_DIR        可选，默认 build/ko
#   SKIP_KERN_SETUP=1  内核树已配好且不想再写 .config 时用
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

# build.env 用 `VAR=""` 赋值，直接 source 会吃掉外部传入的同名变量。
_saved_kern="${KERN_SRC:-}"; _saved_conf="${DEVICE_CONFIG:-}"
_saved_devko="${DEV_KO_DIR:-}"; _saved_ndk="${NDK:-}"; _saved_out="${OUT_DIR:-}"
_saved_rel="${TARGET_KERNEL_RELEASE:-}"; _saved_sub="${SUBLEVEL:-}"
_saved_loc="${LOCALVERSION:-}"; _saved_size="${STRUCT_MODULE_SIZE:-}"
_saved_model="${DEVICE_MODEL:-}"
[ -f "$ROOT/ko/build.env" ] && . "$ROOT/ko/build.env"
TARGET_KERNEL_RELEASE="${_saved_rel:-${TARGET_KERNEL_RELEASE:-}}"
SUBLEVEL="${_saved_sub:-${SUBLEVEL:-}}"
LOCALVERSION="${_saved_loc:-${LOCALVERSION:-}}"
STRUCT_MODULE_SIZE="${_saved_size:-${STRUCT_MODULE_SIZE:-}}"
KERN_SRC="${_saved_kern:-${KERN_SRC:-/root/kernel_common-android16-6.12}}"
LEGACY_DEVICE_CONFIG="/mnt/c/Windows/Temp/ggdeck_verify/device.config"
DEVICE_CONFIG="${_saved_conf:-${DEVICE_CONFIG:-}}"
DEVICE_CONFIG_DIR="$ROOT/ko/configs"
DEVICE_MODEL="${_saved_model:-${DEVICE_MODEL:-}}"
DEV_KO_DIR="${_saved_devko:-${DEV_KO_DIR:-$ROOT/build/devmod/all}}"
NDK="${_saved_ndk:-${NDK:-}}"
OUT_DIR="${_saved_out:-${OUT_DIR:-$ROOT/build/ko}}"
JOBS="$(nproc)"

die() { echo "[ERR] $*" >&2; exit 1; }

# 归档件查找：ko/configs/<kernel.release>_<机型>.config，按机型后缀匹配。
# 必须恰好命中 1 个 —— 命中 0 个说明机型写错，命中多个说明归档命名有歧义，
# 两种都直接报错，不猜。
find_device_config() {
  local token="$1" f
  local hits=()
  for f in "$DEVICE_CONFIG_DIR"/*_"$token".config; do
    [ -f "$f" ] && hits+=("$f")
  done
  [ "${#hits[@]}" -eq 1 ] || return 1
  printf '%s\n' "${hits[0]}"
}

# 设备 config 解析顺序：显式 DEVICE_CONFIG（路径或机型名）> DEVICE_MODEL > 旧临时路径。
# 以前默认指向系统临时目录里的一份，那文件随时可能被清掉，换机也看不出来用的谁。
resolve_device_config() {
  local picked
  if [ -n "${_saved_conf:-}" ]; then
    [ -f "$DEVICE_CONFIG" ] && return 0
    picked="$(find_device_config "$DEVICE_CONFIG")" ||
      die "DEVICE_CONFIG=$DEVICE_CONFIG 不是文件，在 ko/configs/ 里也没唯一定位到该机型"
    DEVICE_CONFIG="$picked"
    return 0
  fi
  if [ -n "${DEVICE_MODEL:-}" ]; then
    picked="$(find_device_config "$DEVICE_MODEL")" ||
      die "ko/configs/ 里没有唯一的 $DEVICE_MODEL 配置；核对该目录与 ko/build.env 的 DEVICE_MODEL"
    DEVICE_CONFIG="$picked"
    return 0
  fi
  if [ -f "$LEGACY_DEVICE_CONFIG" ]; then
    DEVICE_CONFIG="$LEGACY_DEVICE_CONFIG"
    echo "[ko] [WARN] 未设 DEVICE_MODEL，退回临时目录的 config（可能被清理）：$DEVICE_CONFIG"
    return 0
  fi
  die "没有设备 config：设 ko/build.env 的 DEVICE_MODEL，或用 DEVICE_CONFIG=<路径|机型> 指定"
}
resolve_device_config

# 版本三元组从设备真值推导，避免每换一个 KMI 就改一次 build.env。
# 优先级：显式值 > 设备 vendor ko 的 vermagic > 内核树 kernel.release
#         > config 头部 + CONFIG_LOCALVERSION。
# vendor ko 的 vermagic 带完整 KMI 后缀（-android16-6-4k），而设备 config 的
# LOCALVERSION 只有 "-4k"——KMI 段是 GKI 构建时追加的，config 里看不到。
derive_version() {
  local headerver="" localver="" release="" vermagic=""
  if [ -n "${TARGET_KERNEL_RELEASE:-}" ]; then
    RELEASE="$TARGET_KERNEL_RELEASE"
  else
    if [ -d "${DEV_KO_DIR:-}" ]; then
      vermagic="$(strings -n 20 "$DEV_KO_DIR"/*.ko 2>/dev/null | grep -m1 '^vermagic=' || true)"
      [ -n "$vermagic" ] && release="${vermagic#vermagic=}" && release="${release%% *}"
    fi
    if [ -z "$release" ] && [ -f "$KERN_SRC/include/config/kernel.release" ]; then
      release="$(cat "$KERN_SRC/include/config/kernel.release")"
    fi
    if [ -z "$release" ] && [ -f "$DEVICE_CONFIG" ]; then
      headerver="$(sed -n 's/^# Linux\/arm64 \([0-9][0-9.]*\) Kernel Configuration.*/\1/p' "$DEVICE_CONFIG" | head -1)"
      localver="$(sed -n 's/^CONFIG_LOCALVERSION="\([^"]*\)".*/\1/p' "$DEVICE_CONFIG" | head -1)"
      release="${headerver:-}${localver:-}"
    fi
    [ -n "$release" ] || die "推不出 kernel.release：设 DEV_KO_DIR 或 TARGET_KERNEL_RELEASE"
    RELEASE="$release"
  fi
  [ -n "$RELEASE" ] || die "推不出 kernel.release：检查 DEVICE_CONFIG 是否含版本头部"

  # SUBLEVEL 是内核 Makefile 用的纯数字，从 RELEASE 第一段里的第三个分量取。
  local base="${RELEASE%%-*}"
  SUBLEVEL="$(echo "$base" | awk -F. '{print $3}')"
  [ -n "$SUBLEVEL" ] || die "kernel.release 不含三段版本号: $RELEASE"

  # LOCALVERSION 取 release 里第一个 '-' 之后的部分；无后缀则留空。
  case "$RELEASE" in
    *-*) LOCALVERSION="-${RELEASE#*-}" ;;
    *)   LOCALVERSION="" ;;
  esac

  # 产物标签：完整 release 做文件名，KMI 后缀里的非法字符换成下划线。
  KVER_TAG="$(echo "$RELEASE" | tr '/ ' '__')"
  # LOCALVERSION 只用于改写 .config；不能 export，否则 setlocalversion 会把
  # CONFIG_LOCALVERSION 与环境变量各追加一次，生成重复的 KMI 后缀。
  export RELEASE SUBLEVEL KVER_TAG
}

# struct module 尺寸从厂商 .ko 实测：同一设备内核树编出来的模块，
# .gnu.linkonce.this_module 段大小与 insmod 校验用的真值一致。
derive_module_size() {
  local f sz
  [ -n "${STRUCT_MODULE_SIZE:-}" ] && { EXPECTED_MODULE_SIZE="$STRUCT_MODULE_SIZE"; export EXPECTED_MODULE_SIZE; return; }
  [ -d "${DEV_KO_DIR:-}" ] || return 0
  for f in "$DEV_KO_DIR"/*.ko; do
    [ -f "$f" ] || continue
    sz="$(llvm-objdump -h "$f" 2>/dev/null | awk '/\.gnu\.linkonce\.this_module/ {print $3; exit}')"
    if [ -n "$sz" ]; then
      EXPECTED_MODULE_SIZE="0x$sz"
      echo "[derive] this_module 真值来自 $(basename "$f"): $EXPECTED_MODULE_SIZE"
      export EXPECTED_MODULE_SIZE
      return 0
    fi
  done
  echo "[WARN] DEV_KO_DIR 里没有可测 this_module 的 .ko，沿用 build.env 的 STRUCT_MODULE_SIZE"
}

usage() {
  sed -n '2,20p' "$0"
}

# 模块表：name/target 都是 obj-m 名，产物名 = name_<release>.ko。
# 源文件名与加载名统一：rw_driver.c -> rw-driver.ko、brk_driver.c -> brk-driver.ko。
mod_field() {
  local key="$1" field="$2"
  case "$key" in
    rwproc|rw-driver)
      case "$field" in
        name) echo rw-driver ;;
        target) echo rw-driver ;;
        dir) echo "$ROOT/build/rwProcMem33/rwProcMem33Module/rw_driver" ;;
        mk) echo copy ;;
        mksrc) echo "$ROOT/ko/rw-driver/Makefile" ;;
        stage) echo "" ;;
        out) echo "rw-driver_${KVER_TAG}.ko" ;;
      esac ;;
    hwbp|brk-driver)
      case "$field" in
        name) echo brk-driver ;;
        target) echo brk-driver ;;
        dir) echo "$ROOT/build/rwProcMem33/hwBreakpointProcModule/brk_driver" ;;
        mk) echo generate ;;
        mksrc) echo "" ;;
        stage) echo "/root/hwbp-src" ;;
        out) echo "brk-driver_${KVER_TAG}.ko" ;;
      esac ;;
    *) die "未知模块: $key" ;;
  esac
}

print_plan() {
  local key name
  echo "[plan] target=$TARGET"
  echo "[plan] KERN_SRC=$KERN_SRC"
  echo "[plan] DEVICE_CONFIG=$DEVICE_CONFIG"
  echo "[plan] DEV_KO_DIR=${DEV_KO_DIR:-<未设>}"
  echo "[plan] OUT_DIR=$OUT_DIR  KVER_TAG=$KVER_TAG  JOBS=$JOBS"
  echo "[plan] RELEASE=$RELEASE  SUBLEVEL=$SUBLEVEL  LOCALVERSION=$LOCALVERSION"
  echo "[plan] this_module=${EXPECTED_MODULE_SIZE:-(未推导)}"
  if [ -z "${EXPECTED_MODULE_SIZE:-}" ]; then
    echo "[plan] [WARN] 无 this_module 真值：设 DEV_KO_DIR 或 STRUCT_MODULE_SIZE，否则构建会拒"
  fi
  case "$RELEASE" in
    *-4k|*-16k) : ;;
    *-*) echo "[plan] [WARN] RELEASE 可能缺 KMI 段（config 的 LOCALVERSION 只到页大小）；设 DEV_KO_DIR 从 vermagic 取全" ;;
  esac
  echo "[plan] SKIP_KERN_SETUP=${SKIP_KERN_SETUP:-0}"
  for key in $MODULES; do
    name="$(mod_field "$key" name)"
    echo "[plan] $key -> $(mod_field "$key" out)"
    echo "[plan]   dir: $(mod_field "$key" dir)"
    local mk mksrc
    mk="$(mod_field "$key" mk)"; mksrc="$(mod_field "$key" mksrc)"
    echo "[plan]   makefile: $mk ${mksrc:+<- $mksrc}"
    echo "[plan]   stage: $(mod_field "$key" stage | sed 's/^$/inplace/')"
    echo "[plan]   output: build/ko_built/$(mod_field "$key" out)"
  done
  echo "[plan] 步骤: 配树 → 布局探针 → 逐模块(编译/strip/this_module 校验/CRC) → 落位"
  if [ "$TARGET" = release ]; then
    echo "[plan] 发布: build/GG-release.sh（conf: ${GG_AGENTD_CONF:-configs/agentd.local.conf}）"
  fi
}

detect_toolchain() {
  if [ -n "$NDK" ]; then
    CLANG="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang"
    export PATH="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
  else
    CLANG="${CLANG:-clang}"
  fi
  command -v "$CLANG" >/dev/null || die "找不到 clang: $CLANG（装 clang-18 或设 NDK=...）"
  echo "[build] clang: $("$CLANG" --version | head -1)"
  for t in llvm-ar llvm-nm ld.lld llvm-strip llvm-objdump python3; do
    command -v "$t" >/dev/null || die "缺 $t（LLVM 工具链不完整）"
  done
}

prepare_kernel() {
  [ -d "$KERN_SRC" ] || die "GKI 树不存在: $KERN_SRC"
  [ -f "$DEVICE_CONFIG" ] || die "设备 config 不存在: $DEVICE_CONFIG"
  echo "== 配置内核树（设备真值 config）=="
  cp "$DEVICE_CONFIG" "$KERN_SRC/.config"

  # vermagic 只认 SUBLEVEL + CONFIG_LOCALVERSION；新串塞不进 .ko 原字符串空间，
  # 所以改树重编，不做二进制改串。
  sed -i "s/^SUBLEVEL = .*/SUBLEVEL = ${SUBLEVEL}/" "$KERN_SRC/Makefile"
  sed -i 's/^EXTRAVERSION =.*/EXTRAVERSION =/' "$KERN_SRC/Makefile"
  if grep -q '^CONFIG_LOCALVERSION=' "$KERN_SRC/.config"; then
    sed -i "s|^CONFIG_LOCALVERSION=.*|CONFIG_LOCALVERSION=\"$LOCALVERSION\"|" "$KERN_SRC/.config"
  else
    echo "CONFIG_LOCALVERSION=\"$LOCALVERSION\"" >> "$KERN_SRC/.config"
  fi

  # GKI 的 whitelist 指向 AOSP 未随源码发布的 abi_symbollist.raw；
  # 两项只影响符号导出白名单，不改 struct module 布局与 module_layout CRC。
  sed -i 's/^CONFIG_TRIM_UNUSED_KSYMS=y/# CONFIG_TRIM_UNUSED_KSYMS is not set/' "$KERN_SRC/.config"
  sed -i 's/^CONFIG_UNUSED_KSYMS_WHITELIST=.*/# CONFIG_UNUSED_KSYMS_WHITELIST is not set/' "$KERN_SRC/.config"
  : > "$KERN_SRC/protected_module_names_list"

  # 未编 vmlinux 时 Module.symvers 为空，上游 modpost 会生成
  # `static const char x[] = ;`（非法 C）。幂等：补丁点有标记就跳过。
  if grep -q '_any_ext_name' "$KERN_SRC/scripts/mod/modpost.c"; then
    echo "  modpost 空版本表兜底已在"
  else
    echo "  modpost 空版本表兜底：打补丁"
    python3 - "$KERN_SRC" <<'PY'
import io, sys
p = sys.argv[1] + '/scripts/mod/modpost.c'
s = io.open(p, encoding='utf-8').read()
old = (
    '\tlist_for_each_entry(s, &mod->unresolved_symbols, list) {\n'
    '\t\tif (!s->module)\n'
    '\t\t\tcontinue;\n'
    '\t\tif (!s->crc_valid)\n'
    '\t\t\t/*\n'
    '\t\t\t * We already warned on this when producing the crc\n'
    '\t\t\t * table.\n'
    '\t\t\t * We need to skip its name too, as the indexes in\n'
    '\t\t\t * both tables need to align.\n'
    '\t\t\t */\n'
    '\t\t\tcontinue;\n'
    '\t\tbuf_printf(b, "\\t\\"%s\\\\0\\"\\n", s->name);\n'
    '\t}\n'
    '\tbuf_printf(b, ";\\n");\n'
)
new = (
    '\t{\n'
    '\t\tbool _any_ext_name = false;\n'
    '\t\tlist_for_each_entry(s, &mod->unresolved_symbols, list) {\n'
    '\t\t\tif (!s->module)\n'
    '\t\t\t\tcontinue;\n'
    '\t\t\tif (!s->crc_valid)\n'
    '\t\t\t\tcontinue;\n'
    '\t\t\tbuf_printf(b, "\\t\\"%s\\\\0\\"\\n", s->name);\n'
    '\t\t\t_any_ext_name = true;\n'
    '\t\t}\n'
    '\t\tif (!_any_ext_name)\n'
    '\t\t\tbuf_printf(b, "\\t\\"\\"\\n");\n'
    '\t}\n'
    '\tbuf_printf(b, ";\\n");\n'
)
if old not in s:
    print('  补丁点未匹配，跳过（若编译报 `= ;` 再手工处理）')
    sys.exit(0)
io.open(p, 'w', encoding='utf-8', newline='').write(s.replace(old, new, 1))
print('  已打补丁')
PY
  fi

  (cd "$KERN_SRC" && make ARCH=arm64 LLVM=1 olddefconfig 2>&1 | tail -3)
  echo "  kernel.release: $(cat "$KERN_SRC/include/config/kernel.release" 2>/dev/null)"
  (cd "$KERN_SRC" && make ARCH=arm64 LLVM=1 modules_prepare -j"$JOBS" 2>&1 | tail -4)
}

layout_probe() {
  echo "== 结构体布局强制校验（设备真值）=="
  local probe=/root/ko-layout-probe
  rm -rf "$probe"; mkdir -p "$probe"
  printf 'obj-m += probe.o\nccflags-y += -Wno-error\n' > "$probe/Makefile"
  # 必须有 MODULE_LICENSE，否则 modpost 直接 error 退出。
  printf '#include <linux/module.h>\n#include "%s/scripts/ko_layout_assert.h"\nMODULE_LICENSE("GPL");\n' \
    "$ROOT" > "$probe/probe.c"
  if ! make -C "$KERN_SRC" M="$probe" ARCH=arm64 LLVM=1 CC="$CLANG" \
        KBUILD_MODPOST_WARN=1 modules > /tmp/gg_layout_probe.log 2>&1; then
    echo "[ERR] 结构体布局与设备真值不一致 —— 构建树 config 漂移，拒绝构建"
    grep -m5 -E 'GG_LAYOUT|error:' /tmp/gg_layout_probe.log | sed 's/^/  /'
    exit 1
  fi
  echo "  OK: 16 项布局与设备真值一致"
}

gen_hwbp_makefile() {
  local dir="$1"
  # -Wno-error 来自 ko/ 快照（anti_ptrace_detection.h 的未用 static 函数会被
  # 内核 -Werror 判死）；-Wno-missing-prototypes/-Wno-unused-function 来自旧
  # build_hwbp_ko.sh。两者取并集，模块名 brk-driver。
  cat > "$dir/Makefile" <<'MK'
obj-m += brk-driver.o
brk-driver-y := brk_driver.o
ccflags-y += -Wno-error
ccflags-y += -Wno-missing-prototypes -Wno-unused-function
ccflags-y += -g0
ccflags-y += -ffile-prefix-map=$(src)=/build
MK
}

build_one() {
  local key="$1"
  local name target dir mk mksrc out stage work
  name="$(mod_field "$key" name)"; target="$(mod_field "$key" target)"
  dir="$(mod_field "$key" dir)"; mk="$(mod_field "$key" mk)"
  mksrc="$(mod_field "$key" mksrc)"; out="$(mod_field "$key" out)"
  stage="$(mod_field "$key" stage)"
  [ -d "$dir" ] || die "模块源码目录不存在: $dir"

  echo "== 构建 $name =="

  # ── 构建指纹 ────────────────────────────────────────────────────────────
  # 清单要回答"这份 KO 是哪份源码编的"，光有 sha 不够：两份 KO 相同只证明
  # 它们一样，不能证明它对应现在的源码。2026-12-06 实测：改源码不编译直接
  # deploy，脚本照样报"三者一致"—— 三个判据是同一文件的三个副本，恒等。
  #
  # 算法与清单生成都在 ko_src_fingerprint.py 里，这里只调它，不自己算。
  # 为什么不写进 .rodata：加进产物后 agentd 自检 both reads FAILED、通道判
  # 不可用且无法 unhide，只能重启恢复。根因未明，查清前不往 KO 里加东西。
  local src_hash
  src_hash="$(python3 "$ROOT/scripts/ko_src_fingerprint.py" "$dir" 2>/dev/null)"
  [ -n "$src_hash" ] || src_hash="nohash"
  echo "  指纹: $src_hash"
  if [ -n "$stage" ]; then
    # check_ko_src_sync.py 把 Makefile 当事实源比对；hwbp 需要 obj-m brk-driver，
    # 就地生成会报漂移。原 build_hwbp_ko.sh 同样 stage 到 /root/hwbp-src。
    rm -rf "$stage"; mkdir -p "$stage"
    cp "$dir"/*.c "$dir"/*.h "$stage"/ || die "$name 复制源码失败"
    work="$stage"
  else
    work="$dir"
  fi

  # 必须先清干净：工作目录里若留着上一轮的 .o/.ko/Module.symvers（改名前的
  # rwNova33.o、rwProcMem_module.o 等），modpost 会拿着过期依赖算，
  # 报 "rw-driver.o: No such file or directory" —— 那个文件其实刚编出来，
  # 是 make 复用了旧 .cmd 依赖链。2026-12-04 实测：clean 一次即通过。
  make -C "$KERN_SRC" M="$work" ARCH=arm64 LLVM=1 clean >/dev/null 2>&1 || true
  # 改名留下的旧产物一并清掉，避免旧 .ko 混进 staging 被 insmod。
  rm -f "$work"/*.o "$work"/*.ko "$work"/*.mod "$work"/*.mod.c \
        "$work"/*.symvers "$work"/.*.cmd 2>/dev/null || true

  if [ "$mk" = copy ]; then
    # build/ 被 gitignore，快照才是唯一事实源；在里面改 Makefile 换机就丢。
    cp "$mksrc" "$work/Makefile"
  else
    gen_hwbp_makefile "$work"
  fi

  # Git Bash checkout 带来的 CRLF 会让 clang 报错。
  find "$work" -name '*.c' -o -name '*.h' | xargs sed -i 's/\r$//' 2>/dev/null || true

  if ! make -C "$KERN_SRC" M="$work" ARCH=arm64 LLVM=1 CC="$CLANG" \
        KBUILD_MODPOST_WARN=1 modules -j"$JOBS"; then
    if [ -f "$work/$target.mod.c" ]; then
      echo "  [fix] modpost 空版本表导致 __version_ext_names 非法 C，修补后重试"
      python3 "$ROOT/scripts/fix_modc.py" "$work/$target.mod.c"
      make -C "$KERN_SRC" M="$work" ARCH=arm64 LLVM=1 CC="$CLANG" \
           KBUILD_MODPOST_WARN=1 modules -j"$JOBS"
    else
      die "$name 构建失败且没有 $target.mod.c，无法自动修补"
    fi
  fi

  local ko="$work/$target.ko"
  [ -f "$ko" ] || die "$name 未产出 .ko"
  mkdir -p "$OUT_DIR" "$ROOT/build/ko_built"
  cp "$ko" "$OUT_DIR/$name.ko"
  # CONFIG_DEBUG_INFO=y 时 -g0 压不住内核强制 -g；--strip-debug 保留
  # .symtab/__versions（加载与 modversions 必需）。
  llvm-strip --strip-debug "$OUT_DIR/$name.ko"

  # 尺寸不符 insmod 直接拒；真值来自设备 vendor ko（或 build.env 显式覆盖）。
  local sz
  sz="$(llvm-objdump -h "$OUT_DIR/$name.ko" | awk '/\.gnu\.linkonce\.this_module/ {print $3; exit}')"
  [ -n "$EXPECTED_MODULE_SIZE" ] || die "没有 this_module 真值：设 DEV_KO_DIR 或 STRUCT_MODULE_SIZE"
  [ "0x$sz" = "$EXPECTED_MODULE_SIZE" ] || \
    die "$name 的 this_module 段为 0x$sz，设备要求 $EXPECTED_MODULE_SIZE（换 KMI 了？）"

  if [ -n "$DEV_KO_DIR" ]; then
    echo "  CRC 修补（设备厂商模块映射）"
    python3 "$ROOT/scripts/patch_ko_versions.py" "$DEV_KO_DIR" "$OUT_DIR/$name.ko"
  else
    echo "  [WARN] 未设 DEV_KO_DIR，跳过 CRC 修补"
  fi

  cp "$OUT_DIR/$name.ko" "$ROOT/build/ko_built/$out"
  echo "  -> $OUT_DIR/$name.ko"
  echo "  -> build/ko_built/$out"

  # ── 构建清单 ────────────────────────────────────────────────────────────
  # 与 .ko 并列的一份 JSON，记录"这个产物是哪个源码版本编的"。
  # 生成逻辑在 ko_src_fingerprint.py：它同时读源码指纹和产物 sha256，
  # 保证两个值来自同一时刻，也不会因为 bash 拼 JSON 而漂格式。
  python3 "$ROOT/scripts/ko_src_fingerprint.py" "$dir" \
    --root "$ROOT" --manifest "$ROOT/build/ko_built/$out" \
    || die "写构建清单失败: $out.json"
}

DRY_RUN=0
ARGS=()
for a in "$@"; do
  case "$a" in
    --dry-run|-n) DRY_RUN=1 ;;
    *) ARGS+=("$a") ;;
  esac
done
TARGET="${ARGS[0]:-all}"
case "$TARGET" in
  -h|--help) usage; exit 0 ;;
  --list|list)
    # --list 在版本推导之前执行，KVER_TAG 可能还没赋值。
    echo "rwproc|rw-driver  -> rw-driver_${KVER_TAG:-<release>}.ko"
    echo "hwbp|brk-driver   -> brk-driver_${KVER_TAG:-<release>}.ko"
    exit 0 ;;
  all|release) MODULES="rwproc hwbp" ;;
  rwproc|rw-driver) MODULES="rwproc" ;;
  hwbp|brk-driver) MODULES="hwbp" ;;
  *) echo "未知目标: $TARGET" >&2; usage >&2; exit 2 ;;
esac

derive_version
derive_module_size

if [ "$DRY_RUN" = 1 ]; then
  print_plan
  exit 0
fi

case "$TARGET" in
  all|rwproc) [ -n "$DEV_KO_DIR" ] || die "all/rwproc 需要 DEV_KO_DIR=<设备厂商 .ko 目录>" ;;
esac

detect_toolchain
if [ "${SKIP_KERN_SETUP:-0}" != 1 ]; then
  prepare_kernel
else
  echo "== 跳过内核树配置（SKIP_KERN_SETUP=1）=="
fi

# 编译前先查两个模块之间的共享文件是否分叉。cfi_bypass.h / rw_symbol_lookup.h
# 是同一份逻辑的两份拷贝（两个模块独立构建，没有共享 include 目录），历史上
# 分叉过一次：2026-12-04 按 6.12 重排 CFI 绕过时只改了 brk-driver 那份，
# 内存模块那份还停在旧目标名清单 —— 谁先加载谁决定内核被 patch 成什么样。
# 在这里拦住，比装到设备上才发现强。
echo "== 共享文件一致性检查 =="
python3 "$ROOT/scripts/check_ko_shared.py" "$ROOT" || die "共享文件分叉，先同步再编译"

layout_probe
for key in $MODULES; do
  build_one "$key"
done

if [ "$TARGET" = release ]; then
  conf="${GG_AGENTD_CONF:-$ROOT/configs/agentd.local.conf}"
  [ -f "$conf" ] || die "release 需要 $conf（或用 GG_AGENTD_CONF 指定含 NK_MEM/NK_BRK 的配置）"
  bash "$ROOT/scripts/pack_release.sh" "$ROOT/build/GG-release.sh" --conf "$conf"
  bash "$ROOT/scripts/pack_release.sh" --verify "$ROOT/build/GG-release.sh"
fi

echo "== 完成 =="
ls -l "$ROOT/build/ko_built/" | sed -n '1,12p'
echo "部署: deploy.ps1 只从 build/ko_built/ 取件"
