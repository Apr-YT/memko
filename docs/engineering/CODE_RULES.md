# 项目编码规则

2026-12-06 定稿。规则本体在第一至第三节（C++ / C / Python），判定口径在
第四节。**一条规则如果没有可执行的检查，它就只是建议**，所以每条都要能回答
"谁在我违规时告诉我"。

执行入口：`tests/unit/run_tests.bat`，C++ 与 Python 各两道。

## 一、C++ 规则

### 语言边界

新代码 C++17 起。与 C 库交互的边界处允许裸指针，**但必须注释所有权**（谁分配、
谁释放、生命周期到哪结束）。

### 命名

| 对象 | 规则 | 例 | 反例 |
|---|---|---|---|
| 函数 / 变量 / 命名空间 / 文件 | `snake_case` | `send_frame` | `ParseHeader` |
| 类型（class / struct / enum / using） | `snake_case` + `_t` | `msg_head_t` `conn_state_t` | `LoadResult` |
| 宏 / 常量 / `constexpr` | `UPPER_SNAKE_CASE` | `GG_MOD_NAME_MAX` | `kMaxSize` |
| 类成员 | `snake_case` + 尾下划线 | `table_name_` | `tableName` |
| 全局变量 | `g_` + `snake_case` | `g_rwproc_mtx` | `rwproc_buf` |

两条口径，避免规则自相矛盾时各判各的：

- **全局常量**（文件作用域 `const` / `constexpr`）按常量判，要求 `UPPER_SNAKE`，
  **不要求** `g_`。`g_` 是给可变全局状态用的。
- **类成员**指 `class` 的封装状态。`struct` 的聚合字段（纯数据载体、无 invariant）
  不加尾下划线，否则 `struct timeval tv` 这类会变成 `tv_`，与 C 结构体对接时更难读。
  判定上只检查 `class` 体顶层声明，函数体内的局部变量与嵌套 `struct` 的字段不算。

### 格式

完全由 `.clang-format` 决定，人不再讨论。两套配置按目录自动生效：

| 范围 | 配置 | 缩进 |
|---|---|---|
| `agentd/` `server/` `ui/` `shared/` | 根 `.clang-format` | 4 空格 |
| `ko/rw-driver/` `ko/brk-driver/` | `ko/.clang-format` | tab（内核约定） |

内核模块不套用户态配置：那里的 tab 缩进是 Linux 既定约定，改了与上游 `.c`
和厂商源码都对不上。

### 资源管理

- 拥有型资源默认 RAII：`unique_ptr`、文件与锁的 wrapper
- 禁止 `malloc` / `new` 混用，禁止 `new[]` / `delete` 混用
- 释放后指针立即置 `nullptr`

**裸管理的唯一出口**：同时满足以下三条，且注释写明释放点与理由——

1. 性能剖析证明 RAII 有可测量开销
2. 资源生命周期限于单个函数内
3. 无异常路径穿越（函数标注 `noexcept`，或全路径无 `throw`）

三条缺一条都算违规。说"这里性能敏感"不算证明。

### 错误处理

**自研代码不得 `throw`。** 与第三方库交互处允许 `try/catch`，但必须同时满足：

1. 作用域最小——只包住那一次调用
2. catch 后立即转成错误码或协议错误
3. 不 rethrow 穿越自研接口

新增 `catch` 需注释说明兜的是哪个库的哪种失败。

为什么不连 `-fno-exceptions` 一起关，见第七节。

其余：

- 错误码定义在 `enum class` 中，语义唯一，不复用
- 禁止静默吞错；早返回分支必须经过统一清理（RAII 或作用域守卫）
- 禁止在析构函数中抛异常

### 整数与内存布局

进程内存读写与 wire 协议是这个项目的主干，宽度错一位就是错地址：

- 协议结构体、内核交互一律固定宽度（`uint32_t` 而非 `unsigned`）
- 结构体加 `static_assert(sizeof(x) == N)` 锁布局，禁止依赖隐式 padding
- 禁止用 `int` 存地址偏移；地址与偏移一律 `uint64_t` / `uintptr_t`

### 未定义行为

- 指针类型双关用 `memcpy`，不用 `reinterpret_cast` 后再解引用
- 移位量必须小于位宽
- 不依赖有符号溢出

### 隐式转换

- 单参构造一律 `explicit`
- 只读成员函数标 `const`

### 禁止项

- C 风格强制转换 → `static_cast` / `reinterpret_cast`
- 未使用 `[[nodiscard]]` 返回值
- 裸 `new` / `delete` 承担所有权

## 二、C 规则

项目只有一套规则，C 不另立。下面几处是 C 的语言限制逼出来的改写，其余条目照用。

| 条目 | C 侧怎么落 |
|---|---|
| 命名五类 / 格式 | 照用 |
| C 风格强转 → `static_cast` | C 没有替代品，只有 `(T)x`。允许，但指针与整数互转必须注释来源 |
| 拥有型资源默认 RAII | C 没有析构。改用单出口：一个函数一个 `cleanup:`，失败路径一律 `goto cleanup` |
| `malloc` / `new` 混用 | 改：`malloc` / `free` 严格配对，不与 `mmap`、内存池混用同一块 |
| 释放后置 `nullptr` | 照用，C 里写 `NULL` |
| 禁用异常 | C 无异常。保留精神：禁用 `setjmp` / `longjmp` 跨资源边界跳转 |
| 错误码在 `enum class` | C 没有。用 `enum` + 统一前缀（`GGERR_`）+ 取值不复用；函数返回 `int`，0 成功 |
| `[[nodiscard]]` | `__attribute__((warn_unused_result))` |
| 禁止在析构抛异常 | 不适用 |

### C 侧另有四类，C++ 靠类型系统挡掉，C 挡不住

| 检查 | 规则 |
|---|---|
| `strcpy` `strcat` `sprintf` `gets` `alloca` | 出现即禁，改 `snprintf` / 静态缓冲 |
| `atoi` `atol` `atof` | 分不清「0」和「解析失败」，改 `strtol` / `strtod` |
| `malloc` 返回值未判 `NULL` | 直接解引用就是段错误 |
| `sizeof(指针变量)` | **未自动化**，理由见下 |

前三条进 `check_code_rules.py`（`c_banned` / `c_atoi` / `c_malloc_check`），存量已清零。

`sizeof(指针)` 试过但撤回了：同一文件里 `buf` 既是 `char buf[48]` 又是
`uint8_t *buf`，文件级变量名集合必然误判；`agentd` 里也没有真违规（都用
`sizeof(*arr)`）。误报率高的检查进了自动化只会被无视。这条归人工 +
`-Wsizeof-pointer-memaccess`（只在 `memcpy` / `memset` 场景生效）。

## 三、Python 规则

项目里 Python 只有一类角色：**结构护栏与设备工具**（28 个文件、约 4.6k 行）。
规则围绕这个角色定，不套通用工程规范。

### 格式与 lint

**ruff 一家管**，格式不讨论。配置在根 `ruff.toml`：

| 项 | 值 |
|---|---|
| `line-length` | 100 |
| `target-version` | `py38` |
| `lint.select` | `E` `F` `W` `I` `B` |

不启用 `UP`（pyupgrade）：`"%s" % x` 在日志拼接里没有错，批量改 f-string 有风险。

ruff / clang-format 缺失时对应护栏直接 **FAIL**，不再 `[SKIP]` 当通过：工具缺失
属于环境错误，静默跳过看起来和通过一样。

**ruff 没有跳过伞**：它同时承担 Python 格式检查与 lint，不进 `GG_SKIP_GUARDRAILS`，
也不设 `--no-ruff` 之类开关；缺 ruff 只有 FAIL 一条路。这与 clang-format 不同——
`--no-format` 只跳过 C++ 格式（风格层），命名 / 资源 / 错误码等其余 code-rules
仍在跑；而 ruff 一旦跳过，格式与 lint 一起不查，等于这道护栏整体失效。此处**不是
遗漏**，不得新增跳过分支。

`GG_SKIP_GUARDRAILS=1` 的覆盖范围很窄：只在「连一个可用 Python 3 都没找到」的
回退段生效（整段结构护栏跳过）；一旦解析出解释器，code-rules / ruff / py-rules
都照常跑，该环境变量不能把它们单独关掉。

### 脚本契约

每个可执行脚本必须满足：

```python
def main(argv) -> int:
    ...
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
```

- 退出码语义固定：`0` 通过、`1` 检查失败、`2` 环境或参数错误
- 输出前缀统一 `[脚本名]`，成功一行 `OK`，失败 `FAIL` + 明细
- 被 import 的模块（无入口）在 `check_py_rules.py` 的 `NO_MAIN_OK` 里登记并写理由

### 禁止吞错

这几条都是踩出来的：

- 禁止 `except: pass`、`except Exception: pass`
- 禁止 `stderr=subprocess.DEVNULL`
- `check=False` 之后必须在同一函数内检查 `returncode`
- 禁止在 `.py` / `.bat` / `.sh` 里用 `2>/dev/null` 藏命令错误

`clang-format` 键名打错被 `2>/dev/null` 藏起来，表现成"整份文件被删"的假 diff，
查了两轮才发现。

### 文件 IO

- 文本 `open` 必须显式 `encoding="utf-8"`（Windows 默认 GBK，出过假乱码）
- 写文件必须显式 `newline="\n"`，避免 CRLF 进仓库
- 需要保留原始行尾的工具（如二进制安全修补）用 `newline=""`，并注释说明

`newline` 这条是当天踩的：命令行里 `open(..., "w")` 把 618 行脚本写成 CRLF，
差点提交。

## 四、判定分工

规则分三类：能静态判定的、编译器能判的、只能人工的。**分不清哪类，就会误以为
检查过了。**

| 规则 | 判定方式 | 存量 |
|---|---|---:|
| 文件名非 `snake_case` | `check_code_rules.py` | 0 |
| 函数名含大写 | 同上 | 0 |
| 类型名缺 `_t` / 含大写 | 同上 | 0 |
| `class` 成员缺尾下划线 | 同上 | 0 |
| 宏名非全大写 | 同上 | 0 |
| 常量名非全大写 | 同上 | 0 |
| 全局变量缺 `g_` | 同上 | 0 |
| C++ 具名 `enum` 未用 `enum class` | 同上 | 0 |
| C 风格强制转换（C++ 侧，含多词类型） | 同上 | 0 |
| `throw` 语句（C++ 侧） | 同上 | 0 |
| 裸 `new` 承担所有权 | 同上 | 0 |
| `delete` 后同作用域未置 `nullptr` | 同上 | 0 |
| `new[]` / `delete` 配对 | 同上 | 0 |
| `malloc` / `new` 混用 | 同上 | 0 |
| 同一 `enum` 内取值重复 | 同上 | 0 |
| C 侧 `strcpy` / `sprintf` 等无边界函数 | 同上（`c_banned`） | 0 |
| C 侧 `atoi` 家族 | 同上（`c_atoi`） | 0 |
| C 侧 `malloc` 未判 `NULL` | 同上（`c_malloc_check`） | 0 |
| C++ 格式 | `clang-format --dry-run --Werror`；工具缺失即 FAIL（显式跳过 `--no-format`） | 0 文件 |
| Python 格式与 lint | `ruff format --check` + `ruff check`；工具缺失即 FAIL，无跳过伞 | 0 |
| Python 脚本契约 / 吞错 / 编码 | `check_py_rules.py` | 0 |
| 整数宽度与结构体布局 | **人工审查** + `static_assert` | — |
| 未定义行为 | `-fsanitize=undefined`（测试构建） | — |
| `explicit` / `const` 正确性 | clang-tidy（未接入） | — |
| RAII 是否真正接管所有权 | **人工审查** | — |
| 裸管理三条例外是否成立 | **人工审查** | — |
| 错误码是否跨语义复用 | **人工审查** | — |
| 析构函数是否隐式抛异常 | **人工审查** | — |
| `[[nodiscard]]` 返回值被丢弃 | 编译器 `-Wunused-result` | — |
| 有符号 / 无符号混用 | 编译器 `-Wsign-compare` | — |

最后六行**没有自动化检查**。`run_tests.bat` 全绿不代表它们被验证过。

`throw` 检查只能抓显式 `throw`。析构函数里调用一个会抛的函数（隐式抛出）抓不到，
归人工。

## 五、基线棘轮

C++ 侧存量违规冻结在 `tests/unit/code_rules_baseline.json`，判定依据是
`文件|说明 → 出现次数`（**不含行号**——行号随编辑漂移，会导致假新增；记次数是
因为同一文件里 15 处 `(int)` 强转只留 1 个 key 的话，第 16 处就查不出来）。

键的说明部分先去掉空白再比较：`(float *)` 经 clang-format 变成 `(float*)`，
不能算作新增违规。

- 新增违规 → 检查失败，退出码 1
- 修掉违规 → 自动通过，不必同步基线
- 存量整改完成后，跑 `--update-baseline` 把基线降下来

2026-12-06 存量整改完成，**基线已清空（0 处）**。此后任何新增违规都会让
`run_tests.bat` 与 CI 的 `code-rules` job 失败。CI 固定 `ruff==0.9.9` 与
`clang-format==21.1.0`（本地是 NDK 21.0.0，实测两者对全部 48 个源文件判定一致），
工具缺失时护栏按 FAIL 处理，不会被静默跳过。

Python 侧存量已清零（10 处全部修掉），不需要基线。

## 六、存量整改记录（2026-12-06 完成）

141 处规则违规 + 48 个文件待格式化已全部清零，基线为空。按"改错代价"排序执行，
每步都过编译与单测：

| 序 | 内容 | 数量 | 说明 |
|---:|---|---:|---|
| 1 | 格式重排 | 48 文件 | clang-format 21.0.0；净增 1272 行，`PROJECT_MAP` 71 处数字同步 |
| 2 | 常量 / 成员 / 全局 / 宏 / 函数改名 | 27 | 词边界替换，字符串字面量跳过；护栏脚本里硬编码的表名与正则同步 |
| 3 | C 风格强转 → `static_cast` / `reinterpret_cast` | 119 | 检查器口径扩展：原正则漏报 46 处 `(long long)` / `(unsigned long long)` |
| 4 | `enum LoadResult` → `enum class load_result_t` | 1 | `LOAD_*` 全部加 `load_result_t::` 限定 |
| 5 | `throw` → 错误码返回 | 4 | `RpcError` 异常类型删除；`handle_request` 加 `err_code/err_msg` out 参数，catch 只兜第三方 nlohmann |
| 6 | 裸 `new` / `delete` → RAII | 4 | `App::sess` 与 `ConnectJob::sess` 改 `unique_ptr`，worker → UI 用 `std::move` 交接所有权 |
| 7 | 类型改名（37 处声明 + 全仓引用） | 37 | `json` → `json_t`（`nlohmann::json` 保持）；wire 枚举 6 个加 `_t`；C++ 类型改 `snake_case_t` |

第 7 步放最后，因为它会把前面所有改动卷进同一个大 diff。实际执行中它牵出两处
连带修改：`check_tool_params.py` 按 `json` 识别 handler 签名的正则，以及
`gg::json` 这类带命名空间限定的用法（不能和 `nlohmann::json` 一起豁免）。

验证：`run_tests.bat` 16 道全绿、PC server 全量 `.cpp` 编译、UI 编译、
agentd NDK 交叉编译、真机 itest（RC=0 / 0 失败）。`check_stealth.sh` 是设备端
脚本，需 root 且要重新部署新二进制才能验本轮改动；本轮未部署，未验证。

CI 侧新增 `code-rules` job（Linux，纯 Python 护栏）+ 在 `unit-tests` job 安装固定
版本的 ruff / clang-format；工具缺失时护栏按 FAIL 处理，不再打印 `[SKIP]` 当通过。

## 七、为什么不关 `-fno-exceptions`

规则要求"自研代码不抛异常"，但**不关编译期的异常支持**。这是刻意的，理由如下。

`server/` 依赖 `nlohmann::json`，这个库靠异常报错：

| 调用 | 何时抛 | 用量 |
|---|---|---:|
| `json_t::parse(s)` | 语法错误 | 10 |
| `.get<T>()` | 类型不符（`type_error`） | 102 |
| `.value(key, default)` | 键存在但类型不符 —— **有默认值也会抛** | 140 |
| `.dump()` | 内容含非法 UTF-8（`type_error.316`） | 12 |

关掉 `-fno-exceptions` 必须同时定义 `JSON_NOEXCEPTION`，否则 nlohmann 内部的
`throw` 编译不过。而 `JSON_NOEXCEPTION` 把库的错误路径换成 `std::abort()`：

| | 现在 | `-fno-exceptions` + `JSON_NOEXCEPTION` |
|---|---|---|
| 畸形 JSON-RPC | 返回 `-32700` / `-32600` | **进程 abort** |
| 字段类型不符 | 返回 `-32602` / `-32603` | **进程 abort** |
| 完备性 | 靠边界处的 catch | 编译器保证 |

不是让程序更健壮，是让程序死得更确定。这个 server 的 http 模式绑 `127.0.0.1:8788`
加 token，对端是同机任意进程，AI 客户端发畸形 JSON 是常态（流式截断、版本不一致、
超大整数）。一次 abort 就是所有会话同时断，排查时只能看到"进程没了"。

`server/mcp/protocol.cpp` 里那段注释记着真实事故：`dump()` 写在 try 外，读到非法
UTF-8 直接 terminate，表现为"server 莫名退出"。后来才补上 catch。

所以规则停在"自研不抛、边界转换"这一层。**如果将来要关 `-fno-exceptions`**，
需要同时接受"畸形输入 = 进程 abort"，并补 fuzz 覆盖边界——这是一次协议层重写，
不是改编译选项。

另：`_t` 后缀严格说归 POSIX 保留，自定义类型用它在标准层面属未定义命名域。Linux
内核、GLib、FreeBSD 都在用，实际风险接近零。项目 C 侧已大量 `_t`，一致性优先。
