/*
 * wire_protocol.h — agentd ↔ MCP 通信协议（唯一事实源，纯 C，PC 与设备共用）
 *
 * 帧 = 20 字节头 + JSON 负载
 *   { u32 magic; u16 ver; u16 cmd; u32 seq; u32 flags; u32 payload_len }
 *   请求 {"p":{...}} / 响应 {"r":{...}} / 错误 {"e":{"code","message"}}
 *   / 事件 {"ev":{...}}（flags 带 GGWF_EVENT）
 */
#ifndef GG_WIRE_PROTOCOL_H
#define GG_WIRE_PROTOCOL_H

#include <stddef.h> /* size_t —— 本头文件必须自包含: 只含 stdint.h 时,
                       * 任何未先引入 stddef 的翻译单元都会在 gg_xor_payload 的
                       * 签名上失败（Linux GCC: 'size_t' has not been declared）。 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GGWM_MAGIC 0x47474D43u /* "GGMC" */
#define GGWM_VERSION 1u
#define GGWM_HEADER_LEN 20u
#define GGWM_MAX_PAYLOAD                                                                           \
    (1u << 20) /* 单帧负载上限 1MiB：防恶意/异常超大帧耗尽内存（后续大响应可分片/流式帧） */

/* 响应负载能否装进单帧。超限不要直接把负载交给发送函数 —— 帧头 payload_len 是
 * uint32，超限帧会被拒发，客户端什么都收不到，只能等连接层超时，从外部完全看不出
 * 是"结果太大"。正确做法是回 GGERR_CAP 错误帧，带上实际字节数与上限。 */
static inline int gg_payload_fits(size_t len) { return len <= (size_t)GGWM_MAX_PAYLOAD; }

/* 大响应分片（GGWF_MORE）
 *
 * 单帧 1MiB 是硬上限，响应体没有。规则：
 *   - 只有 GGWF_RESP 帧可以带 GGWF_MORE
 *   - 同一响应所有分片共用同一个 seq，最后一片不带 MORE
 *   - 每片 ≤ GGWM_MAX_PAYLOAD，重组后 ≤ GGWM_MAX_REASSEMBLED
 *   - 能力协商：客户端在 AUTH 请求里带 "frag":1 才分片，不带仍按单帧上限处理
 *     （超限回 GGERR_CAP），旧客户端行为完全不变
 *
 * 中断语义：重组到一半失败时，对端**已经执行过本命令并发出过前 N 字节**，因此不能
 * 当成"没收到响应"——客户端不重放、不报超时，对外回 GGERR_NO_DEVICE 并记
 * OutcomeUnknown，last_error 写明已重组字节数；半截 payload 一律不交给上层。
 * 驱动侧仍按"命令已执行"对待，重发会有副作用（如 memko_write 写两次）。
 */
#define GGWM_MAX_REASSEMBLED (8u << 20) /* 重组后的上限 8MiB，防对端无限分片 */

/* 帧标志 */
#define GGWF_REQ 0x0001u   /* 请求 */
#define GGWF_RESP 0x0002u  /* 响应 */
#define GGWF_ERR 0x0004u   /* 错误响应（负载为 {"e":{code,message}}） */
#define GGWF_EVENT 0x0008u /* 异步事件（无 seq 语义） */
#define GGWF_ENC 0x0010u   /* 负载已 XOR 混淆（滚动 key，防被动嗅探一眼看穿） */
#define GGWF_MORE 0x0020u  /* 本帧是大响应的分片，后面还有同 seq 的帧（见上） */

/* 负载混淆（GGWF_ENC）: 滚动 XOR, 每字节异或 (GG_XOR_SEED + 位置)。
 * 同一函数既加密也解密（XOR 自逆）。仅作防"明文秒懂"的轻量混淆，
 * 非加密安全——对抗主动分析的强度取决于部署端随机化。 */
#define GG_XOR_SEED 0xA5u
static inline void gg_xor_payload(unsigned char *buf, size_t len) {
    for (size_t i = 0; i < len; i++) buf[i] ^= (unsigned char)(GG_XOR_SEED + i);
}

typedef struct gg_wire_header {
    uint32_t magic;
    uint16_t ver;
    uint16_t cmd;
    uint32_t seq;
    uint32_t flags;
    uint32_t payload_len;
} gg_wire_header_t;

/* 命令码 */
enum gg_cmd_t {
    GGCMD_PING = 1,
    GGCMD_SELF_TEST, /* 驱动通道自检 */
    GGCMD_LIST_PROCESSES,
    GGCMD_ATTACH,
    GGCMD_DETACH,
    GGCMD_TARGET_INFO, /* 目标进程映射概况 + 模块列表 */
    GGCMD_MODULE_LIST,
    GGCMD_SEARCH,              /* 已知值精确搜索 */
    GGCMD_SEARCH_UNKNOWN_INIT, /* 模糊搜索初始化（位图+快照） */
    GGCMD_SEARCH_REFINE,       /* 模糊细化 */
    GGCMD_SEARCH_RANGE,        /* 区间搜索 */
    GGCMD_RESULT_COUNT,
    GGCMD_GET_RESULTS, /* 分页获取结果（地址+当前值） */
    GGCMD_CLEAR_RESULTS,
    GGCMD_READ,
    GGCMD_READ_BYTES,
    GGCMD_HEX_DUMP,
    GGCMD_WRITE,
    GGCMD_SET_RESULTS, /* 按 index/address 批量修改 */
    GGCMD_FREEZE,
    GGCMD_UNFREEZE,
    GGCMD_MODULE_BASE,
    GGCMD_CALC_OFFSET,
    GGCMD_POINTER_SCAN,
    GGCMD_PAUSE,  /* SIGSTOP */
    GGCMD_RESUME, /* SIGCONT */
    GGCMD_KERNEL_STATUS,
    /* 28/29 保留占位：GG 核心注入链路已整条删除。枚举值不能回收（删掉会让后续
     * 命令码整体前移，与已部署的 agentd 错位），也不许往里插新命令 —— C 枚举允许
     * 重复值且不报错，自动值会与硬编码的 28/29 撞车却查不出来。
     * 新命令一律追加在枚举末尾。 */
    GGCMD_LOAD_GG,       /* 已移除：加载 GG 核心（保留占位，勿复用） */
    GGCMD_CORE_VERSIONS, /* 已移除：列出可加载的 GG 版本族（保留占位） */
    GGCMD_SHELL,         /* root shell（白名单，默认关闭） */
    GGCMD_DEVICE_INFO,
    GGCMD_WATCH,              /* 硬件断点监视（CE 式"什么访问了这个地址"） */
    GGCMD_DISASSEMBLE,        /* 反汇编目标进程内存（Capstone ARM64） */
    GGCMD_VIEW_MEMORY,        /* 结构化查看内存（int32/float32/pointer 元素列表，AI 理解结构体） */
    GGCMD_RESOLVE_SYMBOL,     /* 地址→模块/偏移/最近导出符号（本地静态解析，ELF .dynsym） */
    GGCMD_POINTER_CHAIN,      /* 多级指针追踪（逐级解引用到基址，标注模块偏移） */
    GGCMD_SUBSCRIBE_EVENTS,   /* 订阅异步事件流（手机悬浮窗等展示端；未订阅不收 GGWF_EVENT 帧） */
    GGCMD_UNSUBSCRIBE_EVENTS, /* 取消订阅 */
    GGCMD_RELAY_EVENT,        /* PC 端转发事件（标注等 PC 本地动作 → agentd 广播给订阅端）:
                               * 负载 {"p":{"type":"annotate","data":{...}}} → 事件
                               * {"ev":{"type":...,"data":...}} */
    GGCMD_GHOST_TAP,          /* 内核虚拟触摸: 单点 tap {"p":{"x":..,"y":..,"hold_ms":..}} */
    GGCMD_GHOST_SWIPE, /* 内核虚拟触摸: 滑动 {"p":{"x1":..,"y1":..,"x2":..,"y2":..,"ms":..}} */
    /* 握手鉴权。新命令一律追加在它之后 —— 插到前面会让 AUTH 及其后所有命令码整体
     * 后移，与已部署的另一端错位。
     * 请求 {"p":{"key":"<hex>"}}；成功 {"r":{"authed":true}}；失败 GGERR_PERM。
     * 未通过鉴权的连接只允许 PING / AUTH。 */
    GGCMD_AUTH,
    /* 批量冻结当前结果集：{"p":{"type"?,"value"?,"limit"?}}
     * 不传 value 按每条地址的当前值冻结（锁住现状），传了则全冻成该值。
     * 冻表容量 GG_FREEZE_MAX(256)，超出不冻并回 truncated；短读条目跳过计入
     * skipped（冻结一个读不到的值等于凭空造值）。 */
    GGCMD_FREEZE_RESULTS,
    /* 结果集内过滤：{"p":{"min"?,"max"?,"exclude_nan"?,"nonzero"?}}
     * 按**当前值**原地压缩，可 undo 回退。与 SEARCH_REFINE 的分工：那个比变化方向，
     * 这个比绝对值区间。 */
    GGCMD_FILTER_RESULTS,
    /* 签名 → 全局变量地址（AoB 扫描 + 反汇编 + ADRP/ADD 求址一条命令走完）：
     * {"p":{"pattern":"e1 ?? 40 b9 ...","back"?:32,"count"?:8,"deref"?:1}}
     * → {"r":{"hits":[{"addr","refs":[{"insn","target","is_load","value"}]}]}}
     * 手工做要来回 5 轮且每次都得重新推理，固化成一条命令。 */
    GGCMD_AOB_RESOLVE,
    /* 截屏指定区域并降采样成灰度：{"p":{"x","y","w","h","scale"}}
     * → {"r":{"x","y","w","h","sw","sh","scale","data":"<hex 灰度>"}}
     * 不回整屏 PNG：编码在设备上要 1.08s，raw 只要 0.18s —— 慢的是编码不是截图。
     * scale 会自动上调，保证 sw*sh <= GG_SCREEN_MAX_PIXELS，避免撑爆单帧。 */
    GGCMD_SCREENSHOT_ROI,
    /* 结果集持久化：save 把地址+最近值落盘 <deploy>/results/<name>.json，
     * load 恢复成 exact 结果集（refine 链路立即可用）。
     * fuzzy 位图/快照（可达 256MB）不落盘，先物化成地址。 */
    GGCMD_RESULTS_SAVE,
    GGCMD_RESULTS_LOAD,
    GGCMD_POINTER_PATH, /* 多级指针链反向搜索：目标 → 模块锚点（CE pointer scan） */
    /* 内存区域快照（CE "Memory dump"）：改数值前备份整块区域。
     * dump:    {"p":{"name","addr","len"}} → <deploy>/dumps/<name>.bin（32B 头）。
     *          **残缺备份即失败**：短读直接报错不补 0 —— 补 0 会让 restore 把
     *          "回收页的假零"写回目标进程，比没有备份更危险。
     * restore: {"p":{"name","addr"?}} → 校验头部后分块写回。写操作，safe_mode 拒绝。 */
    GGCMD_REGION_DUMP,
    GGCMD_REGION_RESTORE,
    /* 列出设备端已有备份：{"r":{"dumps":[{"name","orig_addr","bytes","checksum"}]}}。
     * 没有它 restore 只能盲猜 name；头部非法的坏文件被跳过（restore 的 FNV 兜底）。 */
    GGCMD_DUMP_LIST,
    /* 手动刷新结果集（重置 refine 基线）→ {"r":{"changed","dropped","count"}}。
     * 重读所有候选现值，把 exact_vals 更新为现值，之后的 refine 从"现在"起算。
     * 无基线的场景（区间/AoB/模糊物化后）先建基线（changed=0）。
     * 只读操作，undo 可回退。 */
    GGCMD_RESULTS_REFRESH,
    /* 冻结表持久化：save 落盘 <deploy>/freezes/<name>.json（addr/size/active/value）；
     * load 全或无替换注册表（持同一把锁原子完成，active 状态保留，循环线程下一轮
     * 就把锁定值写回去）。load 之后立即开始写内存 —— safe_mode 拒绝。 */
    GGCMD_FREEZE_SAVE,
    GGCMD_FREEZE_LOAD,
    /* 区域差异比较（CE compare memory）：{"name","other"?,"gap"?,"limit"?}
     * → {"r":{"name","against","regions","diff_bytes","truncated","diffs":[...]}}
     * 不给 other 时对比 dump 与当前内存；给了则对比两个 dump（要求原址与长度一致）。
     * 按区间报告，相邻差异间隔 ≤ gap 字节合并。只读。 */
    GGCMD_REGION_DIFF,
    /* 解除模块隐身（逃生舱）：{"p":{"module":"mem"|"brk"}}
     * 两个 KO 都开了 CONFIG_HIDE_BY_DEFAULT（init 里 list_del_init 把模块从 module
     * 链表摘掉），于是 rmmod 永远 module not found、/proc 节点永久残留，换版本只能
     * 重启设备。模块内置反隐藏命令（内存 MC / 断点 BC 各一条），这里只是暴露出来。
     * **只解除隐身，不卸载**：卸载要先停 agentd，再在设备上 rmmod。 */
    GGCMD_MODULE_UNHIDE,
    GGCMD_MAX
};

/* 错误码 */
enum gg_err_t {
    GGERR_OK = 0,
    GGERR_BAD_REQUEST = 1,      /* 参数/负载错误 */
    GGERR_NO_DEVICE = 2,        /* 设备不可达（adb 断连） */
    GGERR_NO_SESSION = 3,       /* 未 attach 或会话已失效 */
    GGERR_PERM = 4,             /* 权限不足（非 root） */
    GGERR_VERSION_MISMATCH = 5, /* 未使用，保留占位：GG 核心注入链路已删除，
                                 * 不再存在"版本族不符"这个失败原因。数值不能回收 ——
                                 * 删掉会让后续错误码整体前移，与已部署的对端错位。 */
    GGERR_DEGRADED = 6,         /* 驱动不可用，当前为降级模式 */
    GGERR_TIMEOUT = 7,
    GGERR_NOT_FOUND = 8,        /* 进程/模块/地址不存在 */
    GGERR_ARCH_UNSUPPORTED = 9, /* 32 位目标进程不支持 */
    GGERR_CAP = 10,             /* 结果超过上限 */
    GGERR_BUSY = 11,            /* 引擎忙（并发冲突） */
    GGERR_INTERNAL = 12,
    GGERR_SAFE_MODE = 13, /* 只读会话拒绝写操作 */
    GGERR_SHELL_DISABLED = 14,
    GGERR_MAX
};

/* 值类型 */
enum gg_vtype_t {
    VT_BYTE = 1,
    VT_WORD = 2,   /* u16 */
    VT_DWORD = 3,  /* u32 */
    VT_QWORD = 4,  /* u64 */
    VT_FLOAT = 5,  /* f32 */
    VT_DOUBLE = 6, /* f64 */
    VT_BYTES = 7   /* AoB 字节序列（value=hex 字符串, 如 "48 65 4C 4C"） */
};

/* 模糊细化操作。op = 0 表示 undo（search_undo 复用 SEARCH_REFINE，不占命令码）：
 * 字符串 "undo" 与数字 0 在 wire 上等价，两端都必须认。 */
enum gg_refine_op_t {
    REFINE_UNDO = 0,
    REFINE_INCREASED = 1,
    REFINE_DECREASED = 2,
    REFINE_UNCHANGED = 3,
    REFINE_CHANGED = 4,
    /* 增量比较（配 wire 参数 by）：|Δ| == by 才保留。找"扣了 25 血"这类
     * 已知变化量的场景，比先 DECREASED 再人肉看差值省一整轮。 */
    REFINE_INCREASED_BY = 5,
    REFINE_DECREASED_BY = 6
};

/* 搜索区域过滤 */
enum gg_region_t {
    REGION_ANONYMOUS = 1, /* 匿名映射（堆/栈，默认） */
    REGION_WRITABLE = 2,  /* 可写映射 */
    REGION_ALL = 3
};

/* 虚拟触摸（GHOST_TAP / GHOST_SWIPE）的坐标与时长上限，PC 端与 agentd 的兜底校验共用。
 * 坐标不按具体机型写死（竖屏 1199x2607 只是当前设备）：16K 覆盖到 16K 级分辨率；
 * 负数、NaN、超限一律 BAD_REQUEST —— 负数 double 强转 uint32 是未定义行为。 */
#define GG_TOUCH_COORD_MAX 16383
#define GG_TOUCH_MS_MAX 60000

/* 会话/引擎状态，供 KERNEL_STATUS / STATUS 使用 */
enum gg_engine_state_t {
    ST_DRIVER = 1,     /* 内核驱动通道可用（KO） */
    ST_UNAVAILABLE = 4 /* 通道不可用；2/3/5 为已删除的降级态，不再产生 */
};

/* 公共请求/响应字段名（JSON payload 约定） */
#define GG_J_REQ "p"
#define GG_J_RES "r"
#define GG_J_ERR "e"
#define GG_J_EVT "ev"

#ifdef __cplusplus
}
#endif

#endif /* GG_WIRE_PROTOCOL_H */
