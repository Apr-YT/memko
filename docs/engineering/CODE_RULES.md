# 项目编码规则

2026-12-06 定稿。规则本身不在这里讨论；**判定方式**在这里，因为一条规则如果
没有可执行的检查，它就只是建议。

执行入口：`scripts/check_code_rules.py`，挂在 `tests/unit/run_tests.bat` 最后一道。

## 一、规则正文

### 命名（蛇形）

| 对象 | 规则 | 反例 |
|---|---|---|
| 函数 / 变量 / 文件 | `snake_case` | `ParseHeader` |
| 宏 / 常量 | `UPPER_SNAKE_CASE` | `kMaxSize` |
| 全局变量 | `g_` + `snake_case` | `rwproc_buf` |
| 类型（struct / enum / typedef） | `snake_case` + `_t` | `LoadResult` |

### 格式

完全由 `.clang-format` 决定，人不再讨论。

两套配置，按目录自动生效：

| 范围 | 配置 | 缩进 |
|---|---|---|
| `agentd/` `server/` `ui/` `shared/` | 根 `.clang-format` | 4 空格 |
| `ko/rw-driver/` `ko/brk-driver/` | `ko/.clang-format` | tab（内核约定） |

内核模块不套用户态配置：那里 541 行 tab 缩进是 Linux 既定约定，改了与上游
`.c` 对不上，也和厂商源码对不上。

### 资源管理

- 拥有型资源默认 RAII；裸管理仅限：生命周期限于单函数 + 无异常路径穿越 + 注释写明释放点
- 禁止 `malloc`/`new` 混用、`new[]`/`delete` 混用
- 释放后指针立即置 `nullptr`

### 错误处理

- 返回值逐层传播，禁止静默吞错
- 早返回分支必须经过统一清理逻辑（`goto cleanup` 或 RAII）
- 错误码语义唯一，不复用

### 禁止项

- C 风格强制转换 → `static_cast` 等
- 未使用返回值（`nodiscard` 场景）
- 有符号/无符号隐式混用（C 侧）

## 二、判定分工

规则分三类：能静态判定的、编译器能判的、只能人工的。**分不清哪类，就会误以为
检查过了。**

| 规则 | 判定方式 | 现状 |
|---|---|---|
| 函数名非 snake_case | `check_code_rules.py` | 5 处存量 |
| 宏名非全大写 | 同上 | 4 处存量 |
| 全局变量缺 `g_` | 同上 | 6 处存量 |
| 类型名缺 `_t` / 含大写 | 同上 | 46 处存量 |
| C 风格强制转换（C++） | 同上 | 59 处存量 |
| `new[]` / `delete` 配对 | 同上 | 0 |
| `malloc`/`new` 混用 | 同上 | 0 |
| 同一 enum 内错误码重复 | 同上 | 0 |
| 格式 | `clang-format --dry-run --Werror` | 42 个文件待格式化 |
| RAII | **人工审查** | — |
| 释放后置 `nullptr` | clang-tidy（未接入） | — |
| `nodiscard` 未使用返回值 | 编译器 `-Wunused-result` | — |
| 有符号/无符号混用 | 编译器 `-Wsign-compare` | — |
| 返回值逐层传播 | 人工审查 + `-Wunused-result` | — |

后四项**没有自动化检查**，不要因为 `run_tests.bat` 全绿就认为它们被验证过。

## 三、基线棘轮

存量违规冻结在 `tests/unit/code_rules_baseline.json`，判定依据是
`文件|说明` 的集合（**不含行号** —— 行号随编辑漂移，会导致假新增）。

- 新增违规 → 检查失败，退出码 1
- 修掉违规 → 自动通过，不必同步基线
- 存量整改完成后，跑 `--update-baseline` 把基线降下来

这样旧债不阻塞当前工作，新债进不来。

## 四、存量清单与整改顺序

| 规则 | 数量 | 位置 | 风险 |
|---|---:|---|---|
| 类型名缺 `_t` | 46 | `agentd/` `shared/` | **高**：类型名出现在所有引用处，重命名要全仓替换 |
| C 风格强转 | 59 | `server/main.cpp` `server/session.cpp` | 低：逐处改 `static_cast`，编译器会验证 |
| 全局变量缺 `g_` | 6 | `agentd/driver.c` 等 | 低：文件内可见 |
| 函数名含大写 | 5 | `ui/main.cpp`（`WndProc` 等 Win32 回调） | 中：Win32 回调名改了要同步引用 |
| 宏名非全大写 | 4 | `agentd/*.h` | 低 |
| 格式 | 42 文件 | 全部用户态 | 中：一次性重排约 6,084 行 |

**建议顺序**：先格式（纯机械，编译器验证），再强转，再宏与全局，最后类型重命名
（要单独立项，且必须重跑真机回归）。

## 五、待确认

**C++ 侧类型是否也用 `_t` 后缀。** 规则写的是 `snake_case + _t`，但 `server/`
现有 5 个类型是 PascalCase（`LoadResult` / `RpcError` / `ToolEntry`），这是 C++
的通行写法。改成 `load_result_t` 在 C++ 里很少见，且与标准库风格冲突。

三种选择：

1. 严格执行 → 全改 `_t`，C 与 C++ 统一
2. C 用 `_t`，C++ 用 PascalCase → 规则按语言分叉，`check_code_rules.py` 分开判
3. C 用 `_t`，C++ 用 `snake_case` 不带后缀 → 中间方案

未定之前，C++ 那 5 处留在基线里不动。
