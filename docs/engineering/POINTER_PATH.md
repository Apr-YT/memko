# POINTER_PATH.md — 多级指针链反向搜索

> 单工具专项。真机已验证一轮（§4：`pubgmhd` / `libUE4.so`，`depth=2` 出 11 条链、
> 0.6–0.7s），但只有单次观测，噪声与稳定性未采样。限制汇总在
> [PROJECT_MAP.md](PROJECT_MAP.md) §9。

## 1. 三个工具的分工

| 工具 | 方向 | 回答 |
|---|---|---|
| `memko_pointer_scan` | 目标 ← 一级 | 谁指向这个地址（含 lookback 对象内偏移） |
| `memko_pointer_chain` | 给定位置 → 逐级解引用 | 这条链走不走得通，基址在哪 |
| `memko_pointer_path` | 目标 ← N 级 | **自动搜出从模块到目标的整条链** |

缺的是第三个。搜索结果收敛到 1~3 个地址后，堆地址重启就变，必须换成"模块基址 + 固定偏移"
才能复用。没有它只能拿 `pointer_scan` 的结果一个个手喂 `pointer_chain` 试，几十个候选就是
几十次人肉迭代——这正是 CE pointer scan 自动化的那部分。

## 2. 编址约定

`nodes[0]` 最浅（离模块最近），`nodes[depth-1]` 最贴近目标：

```
nodes[0].addr   锚点（模块内的指针位置）
nodes[0].value  锚点读出的值 = 下一级对象首址
nodes[0].offset = nodes[1].addr - nodes[0].value
……
nodes[depth-1].offset = target - nodes[depth-1].value
```

按 CE 写法重算：`expr = [[0x<value0>+o0]+o1]+o2`。单测里三级链输出
`[[0x12200+0x0]+0x18]+0x24`，代回去等于目标。

## 3. 算法与取舍

逐级回溯，不是一次性建 ptrmap：

1. `cur = {target}`，做一次 `pointer_scan`（lookback 模式）→ `levels[0]`
2. `levels[L]` 的 container 去重后当下一级目标，再扫 → `levels[L+1]`
3. `levels[L]` 里 container 落在锚点段的命中 = 一条链的浅端，沿 `hit.target` 逐级
   `bsearch` 反查回原始目标，反序填 `nodes[]`
4. 任一级无命中即停（链断，或该级被 cap 截断）

**锚点 = 路径非空的映射段**。链终点必须在同版本每次启动都一样的地址上才有复用价值，
文件映射段（.so / dex / apk）满足；匿名段、`[heap]`、`[stack]` 由内核分配，重启即变。
用 `path[0] != '\0'` 判定比让调用方手填基址可靠，还能顺带支持 `module` 子串过滤。

**没做 ptrmap**：桌面 CE 把全内存 (地址, 值) 落盘成图，一次建图后多级查询是图遍历。
移动端可写区 500MB+ 就是 7300 万个 qword 槽，即使只留"值落在已映射区内"的也要 ~58MB
常驻——在长期驻留的 agentd 里不划算。逐级回溯慢，但内存恒定（6×2000×~40B ≈ 480KB）。

## 4. 限制与验证

| 限制 | 影响 / 处置 |
|---|---|
| depth 级 = depth 次全内存扫描 | 微信量级单级约 10s，depth=3 约 30s。先用 depth=2 |
| 每级候选上限 2000 | 撑满时该级可能截断 → 返回 `warning`，缩小 `module` 或降 lookback |
| lookback 产生噪声链 | 整数恰好落在目标附近，深度越大越多。用 `module` 过滤 + `expr` 重算核对 |
| depth 上限 6 | 性能上限 |
| 只支持 dword / qword | ARM64 指针实际就这两种；dword 留给 32 位目标 |

单测 `test_search.c` 用例 15（11 条断言）覆盖：三级链 offset 逐个核对 0 / 0x18 / 0x24；
锚点段不覆盖链首 → 0 条；`nanchors=0` 不过滤 → 有输出；`lookback=0` 精确模式 → 断链；
宽度 / `target=0` / `depth=1` 三个边界。

**真机已验证**（`com.tencent.tmgp.pubgmhd`，libUE4.so 基址 `0x73e0809000`）：从
libUE4.so 的 rw-p 段取一个真实指针值作 target，跑
`depth=2, module="libUE4.so", lookback=4096` 出 11 条链、anchors=7，耗时 0.6–0.7s。
`memko_read` 读锚点 qword 与链的 `value` 一致；`memko_pointer_chain` 从锚点正走落到
同一 target；重跑 `pointer_path` 的 `expr` 不变——可复现闭环成立。

**排障要点**：拿搜索结果里的散落常量做 target 会得到 `chains=[]`，这不是缺陷——
若持有它的容器落在匿名 `rw-p` 段（`region:""`），按设计不作锚点（重启即变），
`pointer_scan` 交叉验证同样 `hits=[]`。要出链，容器必须在有 `path` 的文件映射段
（如 libUE4.so 自身）。这解释了"搜到一个值但反向搜不到链"的常见困惑。
