#!/usr/bin/env python3
"""patch_ko_versions.py — 用设备厂商模块的符号 CRC 映射，批量修补自编译 .ko

用法: python patch_ko_versions.py <device_ko_dir> <target.ko> [target.ko ...]

背景（2026-10-21 补充）：
  设备内核开 CONFIG_EXTENDED_MODVERSIONS 时，`check_version()` 优先读
  `__version_ext_names` + `__version_ext_crcs`，**旧式 `__versions` 只作回退**。
  旧脚本只改 `__versions`，在 ext 内核上等于没改（仍报
  "disagrees about version of symbol module_layout"）。这里两种都改。

  Xiaomi 改过内核结构体，符号 CRC 与 vanilla GKI 大面积不符，
  因此映射表必须来自**设备自带的厂商模块**（/vendor/lib/modules），
  它们与设备内核是同一套源码编出来的。
"""

import glob
import json
import os
import struct
import sys

MODULE_NAME_LEN = 56
OLD_ENTRY = 8 + MODULE_NAME_LEN  # struct modversion_info: u32 crc + char name[56]


def sections(data):
    """返回 {section_name: (offset, size)}，仅解析 64 位 ELF。"""
    if data[:4] != b"\x7fELF":
        raise SystemExit("not ELF")
    if data[4] != 2:
        raise SystemExit("not ELF64")
    endian = "<" if data[5] == 1 else ">"
    e_shoff = struct.unpack_from(endian + "Q", data, 0x28)[0]
    e_shentsize = struct.unpack_from(endian + "H", data, 0x3A)[0]
    e_shnum = struct.unpack_from(endian + "H", data, 0x3C)[0]
    e_shstrndx = struct.unpack_from(endian + "H", data, 0x3E)[0]
    shstr_off = struct.unpack_from(endian + "Q", data, e_shoff + e_shstrndx * e_shentsize + 0x18)[0]
    shstr_size = struct.unpack_from(endian + "Q", data, e_shoff + e_shstrndx * e_shentsize + 0x20)[
        0
    ]
    shstr = data[shstr_off : shstr_off + shstr_size]

    out = {}
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name_off = struct.unpack_from(endian + "I", data, off)[0]
        sh_offset = struct.unpack_from(endian + "Q", data, off + 0x18)[0]
        sh_size = struct.unpack_from(endian + "Q", data, off + 0x20)[0]
        end = shstr.find(b"\0", name_off)
        name = shstr[name_off:end].decode("ascii", "replace")
        out[name] = (sh_offset, sh_size)
    return out


def crc_sites(data):
    """列出所有需要改写的 CRC 位置: {sym: [file_offset, ...]}（可能新旧两套）。"""
    sec = sections(data)
    sites = {}

    # 旧式 __versions: 每条 = u32 crc + char name[56]
    if "__versions" in sec:
        off, size = sec["__versions"]
        for j in range(size // OLD_ENTRY):
            eoff = off + j * OLD_ENTRY
            sym = (
                data[eoff + 8 : eoff + 8 + MODULE_NAME_LEN]
                .split(b"\0")[0]
                .decode("ascii", "replace")
            )
            if sym:
                sites.setdefault(sym, []).append(eoff)

    # 扩展式: __version_ext_names（NUL 分隔）与 __version_ext_crcs（u32 数组）一一对应
    if "__version_ext_names" in sec and "__version_ext_crcs" in sec:
        noff, nsize = sec["__version_ext_names"]
        coff, csize = sec["__version_ext_crcs"]
        blob = data[noff : noff + nsize]
        names = [x.decode("ascii", "replace") for x in blob.split(b"\0") if x]
        n = min(len(names), csize // 4)
        for i in range(n):
            sites.setdefault(names[i], []).append(coff + i * 4)

    return sites


def build_map(ko_dir):
    """扫描设备厂商模块，建 symbol -> crc。ext 优先（与内核读取顺序一致）。"""
    m = {}
    files = sorted(glob.glob(os.path.join(ko_dir, "*.ko")))
    for fp in files:
        try:
            data = open(fp, "rb").read()
            sec = sections(data)
        except Exception as e:
            print(f"  skip {os.path.basename(fp)}: {e}")
            continue
        # 先旧式，再 ext 覆盖（ext 更权威）
        if "__versions" in sec:
            off, size = sec["__versions"]
            for j in range(size // OLD_ENTRY):
                eoff = off + j * OLD_ENTRY
                crc = struct.unpack_from("<I", data, eoff)[0]
                sym = (
                    data[eoff + 8 : eoff + 8 + MODULE_NAME_LEN]
                    .split(b"\0")[0]
                    .decode("ascii", "replace")
                )
                if sym:
                    m[sym] = crc
        if "__version_ext_names" in sec and "__version_ext_crcs" in sec:
            noff, nsize = sec["__version_ext_names"]
            coff, csize = sec["__version_ext_crcs"]
            names = [
                x.decode("ascii", "replace") for x in data[noff : noff + nsize].split(b"\0") if x
            ]
            for i in range(min(len(names), csize // 4)):
                m[names[i]] = struct.unpack_from("<I", data, coff + i * 4)[0]
    print(f"map: {len(files)} modules, {len(m)} unique symbols")
    return m


# 设备 CRC 全表兜底：厂商会裁掉一部分导出符号，导致没有任何设备模块引用它们
# （实测 pfn_to_online_page / get_random_u64 就属此类），此时从 ko 建出的映射
# 覆盖不到，模块加载会报 "disagrees about version of symbol"。该表来自设备内核本身。
# 该表入库在 ko/assets/，每个工作树都有；原先放在已被忽略的 build/rwProcMem33/ 里，
# 只有编过 KO 的那棵树才有，别的树里编出来的模块会缺符号 CRC、到设备上才加载失败。
# 换内核版本时用设备上的 kcrctab 重新导出一份，文件名带内核版本号。
KCRCTAB_DEFAULT = os.path.join(
    os.path.dirname(os.path.abspath(__file__)),
    "..",
    "ko",
    "assets",
    "kcrctab_6.12.69.json",
)


def load_kcrctab(path):
    with open(path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    return {k: int(v) & 0xFFFFFFFF for k, v in raw.items()}


def patch(target, m):
    data = open(target, "rb").read()
    sites = crc_sites(data)
    if not sites:
        print(f"{target}: 没有 __versions / __version_ext_* 段")
        return 0

    buf = bytearray(data)
    patched = same = 0
    missing = []
    for sym, offs in sites.items():
        if sym not in m:
            missing.append(sym)
            continue
        dcr = m[sym]
        for off in offs:
            cur = struct.unpack_from("<I", buf, off)[0]
            if cur == dcr:
                same += 1
                continue
            struct.pack_into("<I", buf, off, dcr)
            patched += 1
            print(f"  {os.path.basename(target)}: {sym} 0x{cur:08x} -> 0x{dcr:08x}")

    if patched:
        open(target, "wb").write(buf)
    print(f"{target}: patched={patched} same={same} missing={len(missing)}")
    if missing:
        print(f"  MISSING from device map: {', '.join(sorted(missing))}")
    return patched


def main(argv) -> int:
    if len(argv) < 3:
        print(__doc__)
        return 2
    ko_dir, targets = argv[1], argv[2:]
    mapping = build_map(ko_dir)
    tab_path = os.environ.get("KCRCTAB", KCRCTAB_DEFAULT)
    if os.path.exists(tab_path):
        tab = load_kcrctab(tab_path)
        filler = {k: v for k, v in tab.items() if k not in mapping}
        mapping.update(filler)
        print(f"kcrctab: {len(tab)} 条 ({os.path.basename(tab_path)}), 补充 {len(filler)} 条")
    else:
        # 缺表不降级：厂商裁掉的符号没有任何设备模块引用，仅靠设备模块映射补不到，
        # 模块要到 insmod 时才报 "disagrees about version of symbol"，属于到设备上才暴露的假成功。
        print(f"[FAIL] 缺设备内核 CRC 表: {tab_path}")
        print("       用 KCRCTAB=<路径> 指定，或把导出的表放到 ko/assets/ 下")
        return 2
    for t in targets:
        patch(t, mapping)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
