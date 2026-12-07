# ui_split 验证工具用法清单

所有命令在仓库根目录执行；Python 3.13+，`g++`/`nm` 在 `PATH`（MinGW64）。
退出码：0 = 通过，1 = 不通过，2 = 用法/环境错误。机读结果走 `--json`，人读结果走 stdout。
工具不在仓库内写临时文件；逐提交脚本的中间树落在 `-OutDir`（默认 `%TEMP%\ui_split_verify`）。

## func_hash.py — 函数体逐字节比对

```
python tests/tools/ui_split/func_hash.py diff \
  --before 5dac5d1:ui/main.cpp --after ui
```
期望首行：`[diff] before=149 after=149 missing=0 extra=0 hash_mismatch=0`
不一致时逐条打印 `MISSING / EXTRA / MISMATCH`；退出 1。

```
python tests/tools/ui_split/func_hash.py dump ui --json hashes.json
```
期望：`[dump] 149 functions from ui`。

## sym_diff.py — 全集符号 diff（名字 + 类型字母 + 绑定）

```
python tests/tools/ui_split/sym_diff.py \
  --before-exe build/pc/memko-ui.before.exe --after-exe build/pc/memko-ui.exe \
  --json sym.json
```
期望首行：`[sym-diff] {...}`，键含 `t_to_T / T_to_t / b_to_B / d_to_D / other_change`
与 `only_before / only_after` 分桶计数。也可用 `--before-nm / --after-nm` 喂已保存的 nm 文本。

绑定口径：nm 类型字母小写 = local，大写 = global，`w/W/v/V` = weak；原始字母始终保留。
主键 = 归一化名 + 类型字母 + 绑定；同名同键多次出现按多重集计数（`multiplicity` 字段），
集合归属以主键为准。

## warn_scan.py — `-Wall` 告警多重集比对

```
python tests/tools/ui_split/warn_scan.py scan --root . --json warn.json
python tests/tools/ui_split/warn_scan.py diff before.json after.json
```
scan 期望：`[warn-scan] 2 warnings, 2 distinct`；diff 期望
`[warn-diff] before=2 after=2 only_before=0 only_after=0`。

## export_check.py — 导出符号核对

`flip`：把 sym_diff 报告的 t→T 翻转名单与预期清单对账。
```
python tests/tools/ui_split/export_check.py flip --symdiff sym.json
```
期望：`[export-flip] expected=67 flipped=... expected-but-not-flipped=0 unexpected-flips=0`。

`names`：逐个核对 67 个导出函数两侧 demangle 名与签名是否一致。
```
python tests/tools/ui_split/export_check.py \
  --before-nm before.nm.txt --after-nm after.nm.txt
```
期望末尾计数：`{"identical": 45, "a_inlined": 22, "missing_b": 0, "sig_diff": 0}`
（`a_inlined` = 基线单 TU 内联、无独立符号，不算改名）。

## verify_commits.ps1 — 逐提交独立构建 + 函数体比对

```
pwsh tests/tools/ui_split/verify_commits.ps1
pwsh tests/tools/ui_split/verify_commits.ps1 -BaseSha 5dac5d1 -HeadSha HEAD
```
每个提交一行：`DONE <sha> build=0 func=0 missing=0 extra=0 mismatch=0`；
汇总行：`commits=12 failures=0`。任一提交构建失败或函数体有差异，退出 1。
第 13 个提交（仅 docs）不在 `5dac5d1..4fefb95` 区间内，脚本不覆盖。
