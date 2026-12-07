# TOOLCHAIN.md — 两条构建链

> 换机器照着走。现状数字见 [PROJECT_MAP.md](PROJECT_MAP.md)。
> 两条链互不相干：NDK 链产出 `memko-agentd`，WSL 链产出两个 KO。

## 1. NDK 链（agentd）

| 组件 | 本机路径 | 版本 |
|---|---|---|
| Android NDK | `D:/Kiln/android-ndk-r30` | r30（`30.0.16248370`） |
| clang | `<NDK>/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe` | 21.0.0 |
| CMake / Ninja | `D:/Kiln/mingw64/bin/` | 4.4.3 / 1.13.2 |
| Capstone | `D:/Kiln/capstone/capstone-5.0.1` | 5.0.1（源码自编，aarch64 静态库） |

目标三元组 `aarch64-linux-android28`（ABI `arm64-v8a`，API 28）。

**NDK r30 不再自带 cmake/ninja**（r25 及更早带），交叉编译 Capstone 时用主机的，
通过 `CMAKE_MAKE_PROGRAM` 显式指过去。

### 1.1 编 Capstone

```bash
# 下载（国内不通时把 github.com 换成 gh-proxy.com/https://github.com）
curl -L --fail -o capstone-5.0.1.tar.gz \
  "https://codeload.github.com/capstone-engine/capstone/tar.gz/refs/tags/5.0.1"
# 期望 SHA256: 2b9c66915923fdc42e0e32e2a9d7d83d3534a45bb235e163a70047951890c01a

C:/Windows/System32/tar.exe -xzf capstone-5.0.1.tar.gz   # 必须用系统 tar，msys 的不认

cmake -S capstone-5.0.1 -B build-arm64 -G Ninja \
  -DCMAKE_MAKE_PROGRAM="D:/Kiln/mingw64/bin/ninja.exe" \
  -DCMAKE_TOOLCHAIN_FILE="<NDK>/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DCAPSTONE_BUILD_TESTS=OFF -DCAPSTONE_BUILD_CSTOOL=OFF \
  -DCAPSTONE_ARCHITECTURE_DEFAULT=OFF -DCAPSTONE_ARM64_SUPPORT=ON
cmake --build build-arm64 && cmake --install build-arm64
```

**坑**：选项名是 `CAPSTONE_ARM64_SUPPORT`，不是 `CAPSTONE_AARCH64_SUPPORT`。写错不报错，
CMake 只提示 unused variable，配 `ARCHITECTURE_DEFAULT=OFF` 会生成**不含任何后端**的
`libcapstone.a`——链接照过，运行时 `cs_open()` 返回 `CS_ERR_ARCH`，反汇编静默失效。
配置输出里必须有 `Enabling CAPSTONE_ARM64_SUPPORT`。

`cmake --install` 把库放 `lib/`，而 `build_ndk.bat` 检查安装根目录下的 `libcapstone.a`，
所以装完复制一份到根：

```bash
cp capstone-5.0.1/lib/libcapstone.a capstone-5.0.1/libcapstone.a
```

验证是真 aarch64 而不是主机版：

```bash
llvm-readelf.exe -h libcapstone.a | grep -E "Class:|Machine:"   # ELF64 / AArch64
llvm-nm.exe --defined-only libcapstone.a | grep AArch64_get_insn_id
```

### 1.2 编 agentd

```bat
scripts\build_ndk.bat [NDK 目录] [Capstone 目录]   :: 两个参数都可省
```

脚本把 `agentd/*.c` + `third_party/cJSON.c` 编成 `build/agentd/memko-agentd`
（`-O3 -flto`，链 `libcapstone.a`，`-pie`）。任一阶段失败打印 `[FAIL]` 并非 0 退出。

验收：

```bash
llvm-readelf.exe -h build/agentd/memko-agentd | grep -E "Class:|Type:|Machine:"
#   ELF64 / DYN (Shared object file) / AArch64
llvm-readelf.exe -d build/agentd/memko-agentd | grep FLAGS_1    # NOW PIE
```

### 1.3 常见报错

| 现象 | 处理 |
|---|---|
| `libcapstone.a not found` | 没编或只装到 `lib/`，按 §1.1 复制 |
| 配置没有 `Enabling CAPSTONE_*` | 选项名写错，删 `CMakeCache.txt` 重配 |
| 编译过、`disasm` 返回空 | 库里没有 AArch64 后端，用 `llvm-nm` 确认 |
| `NDK clang not found` | 路径不对，传实际路径 |
| `.bat` 的 `^` 续行失效、只编第一个文件 | 批处理里有 UTF-8 中文。cmd 按 GBK 解析，中文会吞掉续行符——`.bat` 只允许 ASCII 注释 |
| `cmake/ninja not found` | NDK r30 不自带，加 PATH 或写全路径 |
| Git Bash 下 `-D...=/d/...` 失效 | msys 会改写路径，统一用 `D:/...` 正斜杠 |

自查非 ASCII：`LC_ALL=C grep -nP "[^\x00-\x7F]" scripts/build_ndk.bat` 应为空。

## 2. WSL 链（两个 KO）

和 NDK 链没有交集。`build_ko.bat` 是 Windows 入口，内部 `wsl.exe` 调 `build_ko.sh`。

### 2.1 环境

| 项 | 事实 |
|---|---|
| 发行版 | WSL2 `Ubuntu 24.04.5`，磁盘 `D:\WSL\Ubuntu` |
| 编译器 | `clang 18.1.3`（`/usr/lib/llvm-18/bin/clang`） |
| 工具 | `llvm-ar` / `ld.lld` / `make` / `python3` / `bc` |
| 内核树 | `/root/kernel_common-android16-6.12`，已 `olddefconfig`，`include/config/kernel.release = 6.12.69-android16-6-4k` |
| 设备 config | 默认按 `ko/build.env` 的 `DEVICE_MODEL` 取 `ko/configs/<kernel.release>_<机型>.config`；也可用 `DEVICE_CONFIG=<路径\|机型>` 覆盖，解析不到直接报错 |

`HCS_E_SERVICE_NOT_AVAILABLE` 是 WSL 没起来（`vmcompute` / `hns` 未运行或 Hyper-V 平台能力
被关），不是编译失败。先 `wsl -d Ubuntu -- uname -a` 自检。

### 2.2 一键构建

```bat
scripts\build_ko.bat all        :: 两个模块
scripts\build_ko.bat rw         :: 只内存模块
scripts\build_ko.bat brk        :: 只断点模块
scripts\build_ko.bat release    :: 两个模块 + 打包 build/GG-release.sh
```

流程：

```
build/env 自动推导 → 布局断言 → clang 编译 → CRC 修补 → 拷到 build/ko_built/
```

**版本三元组与 `STRUCT_MODULE_SIZE` 不用手填**：`ko/build.env` 里留空即从设备 config 头
（`6.12.69`）、`CONFIG_LOCALVERSION`（`-4k`）、GKI `kernel.release` 的 KMI 后缀
（`-android16-6-4k`）拼出来；结构体尺寸从厂商 ko 的 `this_module` 段实测（设备真值 `0x640`）。
要钉死某个 KMI 时才填 `TARGET_KERNEL_RELEASE`。

**布局断言**：`scripts/ko_layout_assert.h` 把设备 BTF 的 16 项（`sizeof(task_struct)` +
15 个关键字段偏移）写成 `_Static_assert`，构建前编一个探针模块 include 它，
任一项不等即 `GG_LAYOUT mismatch` + 退出。**这是硬闸门，别绕过**——用非设备 config 编出的
模块能加载，但读 `task_struct` 字段时静默错位（详见 `AGENTS.driver.md` §1）。

验收：

- `this_module` 段 = `0x640`；`vermagic` 含 `6.12.69-android16-6-4k SMP preempt mod_unload
  modversions aarch64`。
- CRC 修补输出 `patched=N same=N missing=0`。有 `missing` 说明厂商 ko 里没有该符号，
  换设备或补 `DEV_KO_DIR`。
- 产物名 `rw-driver_<版本>.ko` / `brk-driver_<版本>.ko`，放 `build/ko_built/`；
  `deploy.ps1` 只从这个目录取件。

### 2.3 换设备/换内核

1. `adb exec-out "su -c 'cat /proc/config.gz'" > device_config.gz && gunzip -f device_config.gz`，
   解压后按 `ko/configs/<kernel.release>_<机型>.config` 命名归档进仓库，把
   `ko/build.env` 的 `DEVICE_MODEL` 改成该机型；也可 `DEVICE_CONFIG=<路径|机型>` 临时覆盖。
2. 从设备 `/sys/kernel/btf/vmlinux` 取新的 16 项布局值，更新 `ko_layout_assert.h`。
3. 拉设备的 `/vendor/lib/modules/*.ko` 到 `DEV_KO_DIR`，供 CRC 映射。
4. 保持三元组留空，重跑 `build_ko.bat all`。

### 2.4 常见坑

| 现象 | 处理 |
|---|---|
| `expected expression` 卡在 `*.mod.c` 的 `__version_ext_names` | 树没编过 `vmlinux`，modpost 生成 `= ;`。脚本会自动打补丁或用 `fix_modc.py` 重试 |
| `-Werror` 判死 `anti_ptrace_detection.h` | 模块级 `ccflags-y += -Wno-error`（脚本写 Makefile，别手改 `build/` 里那份） |
| `section size must match struct module` | 用了 vanilla / 半套 GKI 头，或没用设备 config |
| 源码带 CRLF | 脚本会 `sed -i 's/\r$//'`；手工编先处理 |
| 产物名还是 `rwProcMem_module.ko` | Makefile 由脚本从 `ko/` 快照 `cp`，改快照才生效 |
| 模块隐藏后 `rmmod` 按名找不到 | 先重启再 `insmod` |

## 3. 部署前置（`scripts/deploy.ps1`）

| 项 | 要求 |
|---|---|
| PowerShell | **7+（`pwsh`）**，<7 时脚本以退出码 2 结束 |
| adb | 在 PATH，设备 `device` 状态；多设备传 `-Serial` |
| root | KernelSU `su` 可用（写 `/data/adb/memko`） |
| 驱动 key | 设备 `agentd.conf` 已有，或首次用 `-RwprocMemKey/-RwprocBpKey` 传入 |

**为什么不兼容 5.1**：5.1 把原生命令写 stderr 的进度包成 `NativeCommandError` 并终止管道，
部署脚本几乎每个 `adb` 调用都要收输出（`Adb-Sh` 还要从输出解析 `GG_ADB_RC=`）；
`su -c "..."` 再裹 `sh -c '...'` 的三段引号传参在 5.1 与 7 上规则不同，`&&`、`$?` 会被吃掉。
实际症状是脚本跑到读 key 那步才报「缺少驱动节点 key」，排查成本远高于让用户装 pwsh。

## 4. 逆向素材外置（`D:\compile\Memko-assets`）

目标库、设备厂商 KO、实验截图与一次性脚本约 510 MB，不属于源码树。2026-12-05 迁到
仓库同级的 `Memko-assets/`，源码树里只留**目录联接（junction）与硬链接**。

```
D:\compile\Memko-assets\
├── ue4/        libUE4.so                     168 MB  目标库，arm64_globals / ue4_* 用
├── devmod/     all/ (408 .ko) + modules.tar  261 MB  CRC 映射源，build_ko.sh 用
├── device/     _device_config.gz                     设备内核 config 备份
├── shots/      ui_shot.bmp + game/ 42 张 + ui/ 21 张 逆向与 UI 验证截图
└── scratch/    _submit*.py / _batch*.txt / orig/     一次性实验脚本与源码备份
```

仓库里保留下来的两个链接：

| 仓库内路径 | 类型 | 指向 | 谁依赖 |
|---|---|---|---|
| `build/devmod` | Junction | `assets\devmod` | `build_ko.sh`（`DEV_KO_DIR` 默认值）、`patch_ko_versions.py` |
| `build/libUE4.so` | HardLink | `assets\ue4\libUE4.so` | `scripts/arm64_globals.py` 的离线扫描 |

WSL 侧经 `/mnt/d/` 能正常跟随 junction，实测迁移后 `build_ko.sh all` 仍得
`missing=0`，与迁移前一致。硬链接同卷不占第二份空间：`dir` 里 `libUE4.so` 仍显示
168 MB，但磁盘只存一份。

**重建命令**（新机器或链接被清掉时）：

```powershell
New-Item -ItemType Junction -Path build\devmod -Target D:\compile\Memko-assets\devmod
New-Item -ItemType HardLink -Path build\libUE4.so -Target D:\compile\Memko-assets\ue4\libUE4.so
```

**三个坑**：

1. **`git clean -xdf` 会删掉这两个链接。** `build/` 整体在 `.gitignore` 里，git 分不清
   链接与实体目录。删了不报错，下次 `build_ko.sh` 才在 CRC 映射那步失败。
2. **不要对 `build/` 做 `Copy-Item -Recurse` 或 `robocopy` 备份**：会顺着 junction
   把 500 MB 素材复制一遍，备份体积凭空翻倍。
3. **删 junction 用 `[System.IO.Directory]::Delete()`**，不要用 `Remove-Item -Recurse`
   —— 后者可能跟进目标目录去删真实内容。

`hcr_practice.png` 故意留在 `build/`：`scripts/find_button.py` 的默认输入是
`build/hcr_practice.png`（`sys.argv` 缺省值），移走会让那个工具默认跑空。
