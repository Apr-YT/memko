# 读路径提前出口审计 2026-12-07

> 对象：`ko/rw-driver/rw_driver.c` 的 `read_process_memory`（L221–340）及其调用到的
> helper。目的：逐个提前出口核对退出时该复原 / 释放的状态（引用计数、kmap、mmap 锁、
> pmd 缓存残迹、段状态机收尾）有没有漏。
>
> 前一轮 `7265f61` 已修掉 PTE 复原不对称（`change_pte_read_status(pte, false)`）。
> 本轮只排**还有没有别的**；结论：未发现新泄漏，本轮无代码改动。

## 1. 函数内持有状态（按获取顺序）

| 状态 | 获取点 | 配对点 |
|---|---|---|
| `read_run` 段状态机（栈上结构，无堆分配） | L232 `gg_read_run_init` | L330 `gg_read_run_flush` 收尾 |
| `lock_task`（`pid_task` 借用指针，不取任务引用） | L253 | 无需 `put_task_struct` |
| `lock_mm`（`get_task_mm` 拿到的 mm 引用） | L254 | L336–337 `mmput` |
| `lock_held`（读锁已持有标记） | L255–257，`down_read` 成功才置 1 | L333–335 `up_read_mmap_lock` |

循环体内没有任何 `return`；所有跳出都是 `break`，统一落到 L328 之后的收尾段
（L330 flush → L333 解锁 → L336 mmput → L339 返回）。

## 2. 出口清单

| # | 出口位置 | 触发条件 | 出口时持有状态 | 结论 | 是否需要改 |
|---|---|---|---|---|---|
| E1 | L242 `return -EFAULT` | 非 force 且 `check_proc_map_can_read` 判不可读 | 无（在 pid_task / get_task_mm / 加锁之前）；`read_run` 尚未并入任何页，无悬挂段 | 无状态需复原；被调 helper 内部自配平（见 §3） | 否 |
| E2 | L272 `break` | `phy_addr == 0`（源侧未映射） | mm 引用、读锁（可能持有）；PTE 尚未改动 | 落到统一收尾：L330 flush 空段 → L333 解锁 → L336 mmput。未改 PTE，无需复原 | 否 |
| E3 | L286 `break` | force 下 `change_pte_read_status(pte, true)` 返回失败 | mm 引用、读锁；`pte_flipped` 仍 false（改权限未成功，PTE 未变） | 统一收尾；L321 由 `pte_flipped` 守卫，不会误复原一个没改过的 PTE | 否 |
| E4 | L290 `break` | 非 force 且页不可读 | mm 引用、读锁；未走 force 翻转 | 统一收尾 | 否 |
| E5 | L302–305 → L325 `break` | `append` 返回 0（源侧空洞） | mm 引用、读锁；前缀段在 L304 显式 `flush` 记账 | 前缀已闭合；L321–322 复原本页 PTE（若翻过）；再走统一收尾 | 否 |
| E6 | L306–308 → L325 `break` | `append` 返回 -1（目的侧短拷） | mm 引用、读锁；前缀已由 `append` 内部 flush 记账并置 `dst_hole` | 无悬挂段；L321–322 复原 PTE；再走统一收尾 | 否 |
| E7 | L316–317 → L325 `break` | `#else` 慢路径 `n < pfn_sz`（短读即停） | mm 引用、读锁；bounce 缓冲由 `read_ram_physical_addr` 内部自释放 | L321–322 复原 PTE；统一收尾 | 否 |
| E8 | L339 正常返回 | 枚举结束 | — | L330 flush 末段 → L331 取前缀交付量 → L333 解锁 → L336 mmput | 否 |

## 3. 被调 helper 配平核对

### 3.1 引用计数

- `check_proc_map_can_read`（`proc_maps.h` L94–136）：L101 `get_task_mm`；`!mm`
  L103 直接返回（未取到引用，不 mmput）；`down_read` 失败 L119–120 `goto _exit`，
  未持锁故不 `up_read`，L134 `mmput`；成功路径 L132 `up_read` 后 L134 `mmput`。
  引用与锁各自配平。
- `get_proc_phy_addr`（`phy_mem.h` L177–191）：L186 `get_task_mm`；`!mm` L187 早返回；
  L189 `mmput`。配平。
- `get_proc_phy_addr_mm`（`phy_mem.h` L56–174）：无 `kmap`、无引用计数、无锁；
  pgd/p4d/pud/pmd/pte 全是局部借用指针，`goto out` 只回物理地址。
- `OnCmdReadProcessMemory`（`rw_driver.c` L209–219）：L210 `pid_tab_get` 拿到的 pid
  引用由 L217 `put_pid` 包住 `read_process_memory`，pid 引用在边界配平。
- 读链路内除 `get_task_mm` 外没有别的 `get_*`：`pid_task` 不取任务引用；未见
  `get_pid` / `get_task_struct`。

### 3.2 kmap / 临时映射

- `fast_read_linear`（`phy_mem_fast.h` L162–215）：L196 `rw_kmap_page`；`!kaddr`
  L197–198 break（未映射成功，不 unmap）；`x_copy_to_user` 短拷 L204 `rw_kunmap_page`
  后 break；正常路径 L211 `rw_kunmap_page`；守卫 break L190 在 kmap 之前。配平。
- `fast_read_paddr`（`phy_mem_fast.h` L277–310）：自身不直接 kmap，委托
  `fast_read_linear`；连续性假设不成立时的逐页回退路径，不在新读路径上调用。
- 慢路径 `read_ram_physical_addr`（`phy_mem.h` `#else` L289–337）：`bounce`
  L295 `x_kmalloc` / L335 `kfree`；循环内 L314 / L319 / L327 三处 break 都落到
  L335 释放；`xlate_dev_mem_ptr` L309 / `unxlate_dev_mem_ptr` L317 逐轮配对
  （`!ptr` 的 L314 break 不调 unxlate，正确）。

### 3.3 mmap 读锁

- `down_read_mmap_lock`（`proc_maps_auto_offset.h` L174–189）：仅 `down_read` 成功
  返回 0；非 0 表示未拿到锁。调用方 L255 用 `== 0` 才置 `lock_held`；`up_read`
  只在 `lock_held` 为真时调（L333–335）。新加的 `read_ok` / `pte_flipped` 分支都
  是 `break`，不经中途 `return`，锁平衡不被破坏。内核锁配平护栏
  （`check_kernel_lock_balance.py`）本轮通过。

### 3.4 pmd 项缓存残迹

- `BENCH.md` §3.4、`BACKLOG.md`「已试 · 顺序读缓存 pmd 项」记录该优化 2026-12-06
  实测无可测收益并已回退。全 `ko/` 源码 grep 无静态或跨循环携带的 pmd/pte 缓存变量；
  每页都由 `get_proc_phy_addr_mm` 重走四级页表，不存在跨 pmd 边界复用错项的路径。

### 3.5 段状态机收尾

- `flush`（`gg_read_run.h` L84–108）：关闭段并累计 `delivered`，L105–106 复位
  `active` / `len`；`append`（L123–153）在断段 / 目的空洞时先 flush 再起新段。
- 各出口悬挂段覆盖：E5 源空洞在 L304 显式 flush；E6 目的空洞由 `append` 内部
  flush；E2/E3/E4 跳出后由 L330 末段 flush 兜底；正常结束 L330 flush。无「最后一段
  没 flush 就 return」的路径。
- 状态机无堆分配，除 flush 外不需要析构。

## 4. 单测覆盖

现有 `tests/unit/test_read_run.c` 用 mock 驱动同一份 `gg_read_run.h`：

- 场景 B 源侧空洞：前缀 0x1000 交付、洞后缓冲未污染（对应 E5）；
- 场景 C 目的侧短拷：只交付前缀 0x300、`dst_hole` 置位（对应 E6）；
- 场景 E 首页即不可读：返回 0、缓冲一字节未写（对应 E1 的空段口径）；
- 场景 A/D 正常结束与合法断段：末段 / 两段都完整交付（对应 E8）。

本轮无代码改动，未新增出口；既有断言已覆盖状态机侧的退出收尾。内核侧 mm 引用 /
锁 / kmap 配对无法在 PC mock 上触发，靠 §3 的代码复核 + 内核锁配平护栏。

## 5. 本轮验证

- `check_fast.ps1`：18 项 Python 护栏 + ruff 全通过；含内核锁配平、ko 源码同步、
  文档数字 71 处断言一致。
- `tests/unit/run_tests.bat`：全部单测通过；`test_read_run` 16 断言 `ALL PASS`。
- KO 重建（WSL + 设备 config + 16 项布局 assert）：rw 64,768 B / brk 70,768 B；
  两份产物指纹与工作副本源码一致。
- 另做过一次关 `CONFIG_ENABLE_FAST_PHYMEM` 的临时编译：慢路径 `#else` 分支在本
  6.12 GKI 树上单独编过并链接成功，无 `error:` / 未定义符号；测完已还原开关并按
  默认快路径重建产物。
