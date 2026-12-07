# AGENTS.agentd.md — 设备端 agentd / 搜索 / 结果集 / 会话

> 只写"不能怎么改"和"改完怎么验"。文件行数与工具清单见 `PROJECT_MAP.md`。

## 1. 初始化顺序：参数解析之前必须先 memset

`main()` 曾经在参数解析**之后**才 `memset(&g_eng,0,...)`，`--safe` / `--shell` / `--hwbp`
解析完立刻被清零。后果是 `--safe` **只读保护形同虚设**（write/freeze/shell 全放行）。

现在 `memset` + `session_pid` / `result_cap` / `mutex_init` 都在解析之前。
**别把这段挪回解析之后**。验证：`--safe` 下 write/freeze/shell 必须回 `code=13 SAFE_MODE`，
search 正常。

## 2. 开机顺序与通道自愈：先等 KO 节点，运行期失效也能翻状态

开机唯一启动入口是设备上的 `/data/adb/service.d/99-gg-ko.sh`（源 `scripts/ko-boot.sh`）：
`sleep 20` 等 `/data` fbe 解密 → insmod 两个模块 → 再 `GG_NODE_WAIT_SEC=10` 调
`start_agentd.sh start`。历史遗留的 `90gdm.sh`（旧 autostart 产物）由 `deploy.ps1`
安装 99 脚本后删除；`start` 自己先轮询 `/proc/$NK_MEM`（默认 60s，
`GG_NODE_WAIT_SEC` 覆盖，超时只 WARN 继续拉起），`restart` 子命令就是 stop 再 start。

agentd 内 `driver_retry_loop` 常驻后台线程：`state==ST_UNAVAILABLE` 时在
`g_eng.mtx` 内走 `driver_reconnect()`（close → attach → self-test → anon fd 校验）；
健康 5s 一轮，连续失败退避 2/4/8/16/30s 封顶，成功复位 5s。

运行期谁来翻 state：`rwproc_call_ex` 的失败分支按 errno 分类（`is_channel_errno`）。
`EBADF` / `ENODEV` / `ENOTTY` / `EIO` / `ENXIO` / `ETIMEDOUT` 算"通道级"——它们说明
fd 或内核线程已经不可用；连续 `GG_CHAN_FAIL_STREAK_MAX`（3）次就写
`state=ST_UNAVAILABLE` 并打一行 `driver channel: 3 连续通道级失败`，重试线程下一轮
（≤5s）接管，重建 fd、重开句柄。业务错误（`ESRCH`/`EINVAL`/`EFAULT`/`ENOSPC`/
`EPERM`）不计入，还会把计数清零：内核能回业务错误，说明通道是活的。

**不能这么改**：

- **不要把 agentd 启动挪到 KO 加载之前**（再放一个排序靠前的 service.d 脚本，或让
  99 脚本先 spawn agentd 再 insmod）。节点未就位时 attach 直接 ENOENT，首轮自检判
  UNAVAILABLE；虽然有重试线程兜底，开机竞态窗口会被重新打开。
- **不要删 `driver_retry_loop`**。删掉后"节点迟到"的冷启动只能手工 stop/start 才
  恢复，回到 2026-12-07 之前的行为。
- **不要拿重试线程替代显式重连**。它只在 `state==ST_UNAVAILABLE` 时动作，而 state
  现在由"连续 3 次通道级失败"翻转；偶发一次失败、业务错误都不会触发。真怀疑通道
  坏了仍可手工 `memko_kernel_status` `op=reconnect`，但不必重启 agentd。
- **不要把阈值调成 1，也不要把业务 errno 塞进 `is_channel_errno`**。目标进程在搜索
  途中退出、个别页被回收都会让批里零星命令拿到 ESRCH/EINVAL；阈值 1 会让一次这样
  的失败立刻触发重连，而重连持 `g_eng.mtx`，正在跑的搜索会被短暂堵塞。
- **不要在调用点直接调 `driver_reconnect`**：`rwproc_call_ex` 持着 `g_rwproc_mtx`
  （通常还有 `g_eng.mtx`），在那里重连会撞锁。只翻 `state`，重连交给线程。

**改完怎么验**（真机闭环口径见 PROJECT_MAP）：

- 重启设备后看 `ko-boot.log`：两个模块 `insmod rc=0`，末尾 `agentd start rc=0`。
- 看 `agentd.log`：通道健康时没有 retry 噪音；触发过不可用的，能看到
  driver retry / reconnect 行，节点就位后恢复 `channel OK`。
- 退避节奏：不可用后按 2/4/8/16/30s 重试，成功一轮复位 5s；线程创建失败只记
  WARNING，不影响主流程。

## 3. 会话身份：只有 starttime 可靠

判"还是不是同一个进程"只能用 `(pid, process_starttime())`。`comm`、`uid`、maps 都能被
新进程复用成一样。attach 记录、dispatch 每请求校验、`freeze_loop` 每轮校验，
不一致即清会话（含结果集）。

真机两条分支都实测过：目标退出 → `exited (expected=...)`；新进程占住同一 pid →
`reused by another process (...)`，读写均 `NO_SESSION`。

## 4. dispatch 的四道闸，顺序不能动

1. **握手门**：未认证只放行 `AUTH` 与 `PING`。位置在 payload 解析之后、safe_mode 之前——
   `AUTH` 要读 `{"p":{"key":...}}`，且认证失败时不该泄露 safe_mode / 驱动状态。
2. **地址闸门**：`addr` / `addr_str` 等键统一在 `strtoull` 前兜住，否则 `strtoull(NULL)`。
3. **safe_mode**：单一破坏性命令清单统一拦截。`WATCH` 的 poll 是只读查询，放行。
4. **X3 快速通道**：`kernel_status` / `device_info` 不持引擎锁。大进程搜索能跑几十秒，
   持锁会把健康查询一起堵死。

`cmd_proc.c` 的 `session_guard()` 必须在 `lock(mtx)` 之后、`switch` 之前。

## 5. 搜索：瓶颈是请求次数，不是驱动

驱动内每页约 916ns（页表遍历 357ns + 物理读 559ns），341MB 全量理论 80ms。
但曾经实测 3.2s：`rw-p` 堆里大量页"映射了但从未 touch"，驱动读它们失败，而
`gg_fault_advance()` 每次只前进一页 → 25 万次 syscall。

**修法是 pagemap 预筛**（`pm_open` / `pm_present_run` / `pm_skip_absent`）：一次 `pread`
8 字节/页、最多 64 页，只对 present 的连续页发驱动读，absent 页直接跳过并清零 `carry`
（字节流断开，跨 absent 的匹配不存在）。`pmfd < 0` 时退回逐页逻辑，零回归风险。
实测 3.21s → 0.15~0.22s，命中数不减反增（旧逻辑遇 absent 会中断整块，丢掉块内后面的页）。

**不要用"连续失败就大步跳过"**：大步会过冲混合 region 末端的可读页。
pagemap 只跳确定为 absent 的页，因此不漏。

算法侧的四条纪律：

- **`refine` 的 op 必须同时认字符串和数字**。cJSON 字符串节点的 `valueint` 恒为 0，
  而 `REFINE_*` 从 1 开始，直接取会让四个 op 全落 default、候选被清空。
  MCP 路径因为 PC 端先 norm 成数字才碰巧正常，直连 wire 就暴露。
- **读失败（`got<=0`）要清位图**，否则元素永远读不到、永远不剔除，`remaining` 卡住。
  **短读（`0<got<rd`）不能清**：rwproc 遇不可驻留页是短读返回，下一轮从 `off+got`
  还能读到，清了就是误杀可读元素。
- **模糊搜索要在数值稳定时 init**。目标在跑时 init，后续 refine 会把期间所有变化算进去，
  收敛不到东西。正确姿势：菜单/暂停/操作间隙 init，再让目标发生一次明确变化后 refine。
- **区间/AoB 搜索后的第一次 refine 只建基线**（count 不变、op 被忽略），第二次起才收缩。
  这是 `exact_vals_valid` 的语义，写自动化流程时别假设第一轮就收敛。
- **模糊 refine 按候选页读，不动"快照新鲜度"这条规则**。refine 先按页看候选位图，没有候选的
  页不发读（`refine_page_wanted`）。被跳过的页快照会变旧，而 `undo` 只恢复位图、能把候选加回
  这种页 —— 所以每页有一个新鲜标记（`fuzzy_snap_fresh`）：跳过时清、读到时置。标记为旧的页上
  这一轮只刷新快照、不比较、不剔除。去掉这个标记的后果是 undo 之后静默误删候选，
  表现是 `remaining` 变小而不是报错。精确搜索没有这个问题：它每个字节都要比较，没有可跳的页。
- **会话句柄只有一份，开/关必须在 `rwproc_open_mtx` 内**。`rwproc_handle` 是懒开的，搜索有
  4–8 个 worker 线程各自 `driver_read`，首次读会并发走到"还没开 → 开一个"。没锁的时候一次
  10 MB 搜索会连开 3 个句柄，只有最后一个被记住，其余永久占住驱动侧 64 格里的格子
  （2026-12-06 实测，见 BACKLOG）。读/写路径统一走 `rwproc_get_handle()`，不要直接读字段。
- **会话结束必须走 `session_drop`**。`h_attach` / `h_detach` 里各写一套清理的写法会把驱动侧
  进程句柄漏掉（只有下一次换 pid 或进程退出才还，而那时目标多半已经死了）。`session_drop`
  里有一行 `rwproc_close_process`，新增"丢会话"的路径时别绕过它。
- **自检用临时句柄**（`rwproc_open_temp` / `rwproc_close_temp`）。`memko_kernel_status` 走无锁
  快速通道、搜索期间也会被调用，用会话句柄开自检会把搜索正在用的那个关掉再开一个，
  中间的读请求随机失败、`hits` 悄悄变少。
- **`memko_get_results` 会终结模糊状态**（物化成地址数组）。要在模糊流程里用精确搜索取地址，
  必须放在 `unknown_init` 之前。
- **worker 读缓冲的块尾预留按特征上限算**（`GG_SEARCH_CHUNK + GG_AOB_PAT_MAX`）。块尾最多要留
  "pattern 长度 - 1" 字节给下一块做跨块匹配，上限 511；原来固定多给 256，特征超过 257 字节就
  把块尾写出缓冲区。表现是堆损坏（退出码 `0xC0000374`），不是报错。
- **不要为了用满核把大 region 拆给多个 worker**。2026-12-06 试过：64 MB 拆成 8 段、8 线程扫，
  与不拆完全重叠（见 BACKLOG"已试 · 大 region 拆给多个 worker"），代码已回退。真要再试，注意
  两点：跨切点的匹配由**左段**多读几个字节来接（重叠放在右段开头会两边都不报）；worker 的
  `hits_n` 只由 `w_push` 维护，不要再拿一份独立计数在收尾时覆盖它。
- **单测可执行文件"没有任何输出、退出码为 0"多半是崩溃**。stdout 有缓冲，崩溃前攒下的行全丢；
  `cmd` 里拼出来的 `%ERRORLEVEL%` 不可靠。用 PowerShell 直接运行看 `$LASTEXITCODE`
  （`0xC0000005` 访问冲突、`0xC0000374` 堆损坏），再用 `gdb -batch -ex run -ex bt` 取调用栈。

**`memko_search_undo` 是两套独立栈**（深度都是 3）：模糊存位图副本（256MB 区约 8.4MB/级），
精确/区间存 addrs+vals 副本（≤1.6MB/级）。不要合并成一套——值变化方向和绝对值区间
不是同一种语义。

**`module` 参数**：子串匹配 maps 路径，叠加在 `region_type` 之后（先按 anonymous/writable
选段，再按模块名筛）。匿名段 path 为空，任何 module 都匹配不上。
`memko_aob_resolve` 内部没接 module（它有自己的"先 writable 后 all"两段逻辑），别顺手改。

**验收四步**（改搜索逻辑必做）：

1. `run_itest.ps1` ALL PASS
2. 精确搜索 count 与改前同量级、抽查结果值正确
3. 取命中密集的 64KB 区间，用 `memko_read_bytes` 分块拉回本地扫，与 `memko_search` 的命中
   **集合**逐地址比对（数量相等不够，要比集合）
4. 模糊：init → refine → undo 状态机走通，remaining 数合理

## 6. 结果集与冻结：落盘要么全对，要么不动

结果集是**全局单例**（`g_eng`），PC 端用会话锁把整次工具调用串行化。这意味着
UI 一 attach 就会 `session_drop`，AI 建的模糊基线直接没了。多结果集是已知缺口。

- `results_save/load`：落 `/data/adb/memko/results/`，load 离线校验全部条目。
- `freeze_save/load`：并发下**全或无 + 单锁原子替换**。deserialize 先离线校验全部条目，
  任一条非法原表不动（半载入的冻结表＝用户以为全锁上、实际锁了一半）；
  替换必须在同一把锁内完成，循环线程正在逐条写回，逐条 add 会露出半旧半新中间态。
  `active=0` 的条目保留——进程退出后自动停写的条目，恢复后保持停写。
- `results_refresh`：重读全部候选、基线更新为现值。**无基线路径不压 undo**
  （会恢复出"全零基线 + valid=1"的噪声态），有基线才压。
- 冻结容量 256 槽 + 100ms 全量重写（约 2560 次驱动写/秒），与搜索共用 `rwproc_mtx`，
  满载互相拖慢。

## 7. 区域快照与比较：残缺即失败

- **dump 遇短读报错并删文件**，不能"顺手优化"成补 0——补零备份恢复时会把假零写回目标进程。
- **restore 前全量校验 FNV**，文件损坏拒绝写回；没有 force 逃生口（强写在设备内核上 panic）。
- FNV 用标准 offset basis，这样 PC 侧任何现成实现都能独立校验；换成自定义 seed 就丢掉这个能力。
- 头部 `payload_len > 64MB` 在 unpack 阶段就判非法，不依赖调用方先查。
- `region_diff` **按区间报告**：相邻差异间距 ≤ `gap`（默认 4）合并。`span` 是区间跨度
  （可能含未变字节），`diff_bytes` 才是精确差异字节数，两个都要留——
  只留一个会让"4 字节全变"和"跨 1KB 只改两处"看起来一样。
- 两个 dump 互比要求原址与长度一致，否则逐字节比会得出"整段都变了"的假结论。
  dump vs live 短读即失败——读不到不能当作"相同"。
- 前缀（`a`/`b`，最多 16 字节）**在段起点块内抓一次**：段跨块后原指针失效，不能延后补。

## 8. 断点监视：pull 模型，别配推送

`gg_watch_*` 是拉取式：`watch_set` 装、`watch_poll` 取命中、`watch_clear` 清。
**事件广播子系统已于 2026-10-23 删除**（`SUBSCRIBE_EVENTS` / `UNSUBSCRIBE_EVENTS` /
`RELAY_EVENT` 只保留枚举占位，dispatch 回 `command removed`）。新功能不要再按
"订阅推送"设计——推送只服务手机悬浮窗，PC 侧一直是空的，留着只是一个常驻线程加一套
状态机。

实现约束：`GET_HWBP_HIT_DETAIL` 的 `buf_size` 才是内核决定回写多少的字段，
`read()` 的 count 不进协议头。传 0 会让模块 `size < sizeof(HIT_ITEM)` 恒失败——
表现为"断点能注册、就是没命中"，而 COUNT 正常（它不检查 size）。
`check_hwbp_detail.py` 守这条。

## 9. 执行外部命令与日志

- `memko_shell` 是白名单 argv 直执行（fork+execvp，不经 shell），`read` + `waitpid` 双超时，
  超时 SIGKILL 返 `GGERR_TIMEOUT`。不加 shell 语义，避免注入面。
- **不逐请求打日志**。`conn: magic=...` 每请求一行、UI 每 900ms 轮询，一天上万行，
  会把 `check_stealth.sh` 的日志窗口挤掉（自检误报 FAIL），还白写 flash。
  只在协议异常时记（bad header / payload 超限 / payload 读失败）。
- `search.c` 的 `log_msg` 是 weak 默认实现，为的是单测只链 `search.c` 时不用补 shim。
  新增跨文件依赖时优先考虑 weak 默认实现。

## 10. 文件布局与拆分约定

`main.c` 只剩 dispatch、连接生命周期、通道自愈重连线程、参数解析 helper，**不再拆**
——dispatch 是命令表的唯一映射处，拆出去只会让"命令→handler"多跳一层。

- 所有 handler 声明在 `agentd_internal.h`，**不要在 `cmd_*.c` 里重复前置声明**
  （拆分期出现过重复声明与头文件不一致，编译器不报错）。
- 跨域 helper 也在 `agentd_internal.h`：`parse_vt`、`j_scalar_str`、`parse_value_str`、
  `j_addr_u64`、`VT_HINT` / `REGION_HINT`。
- 删除函数区间前先 grep 区间里有没有 `^void h_` 这类前向声明——按区间一刀切会连带删掉。
- 改 agentd 函数签名要连 `tests/integration/itest.c` 一起 grep：它只在真机跑，
  本地编译不会报错。

## 11. 已知限制（不是 bug）

- 单结果集、单会话：两个客户端不能各看各的进程。
- `memko_pointer_path` 逐级回溯，depth 级 = depth 次全内存扫描（微信量级单级约 10s），
  depth 上限 6 是性能上限；每级候选硬上限 2000，撑满时返回 `warning`，表现为"某些链找不到"。
- 32 位目标不支持，attach 直接 `GGERR_ARCH_UNSUPPORTED`。
- `memko_disassemble` 要求 4 字节对齐：非对齐地址会解出一两条像指令的垃圾然后停住。

## 12. 二进制不得带特征字符串

agentd 二进制 `strings` 不得出现 `memko` / `gg-touch` / `GG_KO` 等特征。
验证方法见提交 `88d83cc`、`21b246d`。