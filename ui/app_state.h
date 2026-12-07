#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "async_runner.h"
#include "../server/session.h"

// ===========================================================================
// 状态
// ===========================================================================
struct proc_entry_t {
    int pid = 0;
    std::string comm;
    std::string name;
};

struct hit_row_t {
    uint64_t addr = 0;
    std::string addr_hex; // 设备端本来就回字符串，刷新时存下来，别每帧再 snprintf
    std::string value;    // 原始位模式的十进制串（agentd 的原样输出，比"变了没"就用它）
    std::string value_hex;
    /* 按结果集类型解释后的显示值：float/double 才有别于 value（1.0 而不是 1065353216）。
     * 在 refresh_results 里预算一次，绘制时直接贴，不在每帧做位重解释。 */
    std::string disp;
    /* 值变化（CE 的 "changed" 标记）：刷新时与上一次同地址的值比较得出，
     * 保留 3 秒高亮；prev_value 存旧值只是为了 tooltip 能说"上次是 xxx"。 */
    std::string prev_value;
    bool changed = false;
    double changed_t = 0.0;
};

struct module_row_t {
    uint64_t base = 0;
    uint64_t size = 0;
    std::string name;
    std::string path;
};

/* 内存查看窗口的一个元素（memko_view_memory 的 elements[*]）。pointer 类型额外带
 * 映射标注：这些字段是设备端用一次 process_maps 现场算的，客户端不要自己猜。 */
struct view_el_t {
    uint64_t addr = 0;
    std::string addr_hex;
    std::string val;  /* int32 十进制 / float32 %.7g / pointer "0x.." */
    std::string hex;  /* 原始位（int32/float32 才有） */
    uint64_t ptr = 0; /* pointer 类型：解引用目标 */
    bool mapped = false;
    std::string region;
    std::string perms;
};

/* 地址簿的一行（CE 的 address list）。为什么单独存而不复用 hits：
 * hits 是"这一次搜索的结果页"，换搜索/refine/翻页就整页换掉；地址簿要跨搜索、
 * 跨进程 attach、跨程序重启都还在，所以它自带标签、类型、上次读到的值，
 * 并且落盘（见 TRACK_PATH）。 */
struct track_row_t {
    uint64_t addr = 0; /* 上次解析出的绝对地址（链条目每次刷新重算） */
    std::string addr_hex;
    /* 地址表达式（落盘的就是它）：0x... 或 "模块+0x.., 0x18, 0x2c0"。
     * 绝对地址在游戏重启后必然失效，表达式才是地址簿能跨存档活下来的原因；
     * 语法与语义见 resolve_addr_expr 的注释。 */
    char expr[160] = "";
    bool chained = false; /* 表达式不是单个绝对地址 → 每次刷新先解析再读 */
    char label[64] = "";  /* 人给这格起的名（血量/金币/坐标…） */
    int type_idx = 2;     /* 每行各自记类型：地址簿经常混着 dword 与 float */
    char value[48] = "";  /* 上次读到的值（只用于展示与"变了没"的比较） */
    char hex[24] = "";    /* 整型的精确十六进制；qword 走 JSON 数字会丢精度，靠它兜底 */
    char edit[48] = "";   /* 写入 / 冻结用的输入缓冲，默认填上次读到的值 */
    char err[96] = "";    /* 上一次解析/读取失败的原因（空 = 正常），给 tooltip 用 */
    bool frozen = false;  /* 本地记账：本窗口冻的才置位，外部冻的不认领 */
    bool changed = false; /* 最近一次刷新与上次读到的值不同 */
    bool ok = false;      /* 上次读成功（失败时值列显示 —） */
};

/* pointer_path 的一条链：锚点落在模块段内，module_offset 是"锚点 - 段起点"，
 * 同版本重开不变；offsets[k] 是第 k 级"指针值 → 下一级地址"的带符号偏移。
 * 这份结构化数据比 agentd 回的 CE 风格 expr 更好用：能直接拼成本项目的
 * "模块+off, off..." 表达式，也能逐级展示。 */
struct ptr_path_row_t {
    std::string module;         /* 模块名（路径尾名），地址表达式里用的就是它 */
    std::string path;           /* 完整路径，tooltip 用 */
    uint64_t anchor = 0;        /* 锚点绝对地址（本次运行有效） */
    uint64_t module_offset = 0; /* 锚点 - 模块**基址**（不是段起点，见 apply） */
    bool offset_exact = true;   /* false = 拿不到模块基址，用的是段内偏移，不可复用 */
    int depth = 0;
    int64_t offsets[6] = {0, 0, 0, 0, 0, 0}; /* GG_CHAIN_MAX_DEPTH */
};

struct app_t {
    std::unique_ptr<gg::session_t> sess;

    bool connected = false;
    int driver_state = -1;
    std::string status;

    int target_pid = 0;
    std::string target_name;

    std::vector<proc_entry_t> procs;
    char proc_filter[64] = "";
    int proc_sel = -1;

    char value_input[128] = "100";
    int type_idx = 2;   // 0=b 1=w 2=dw 3=qw 4=float 5=double 6=bytes
    int region_idx = 0; // all / anonymous / writable
    int page_limit = 1000;

    std::vector<hit_row_t> hits;
    int64_t hit_total = 0;
    int hit_sel = -1;
    /* 结果集类型（agentd result_count 回传，-1 = 未知）。为什么不用搜索框里的
     * type_idx：结果集可能是别的客户端（AI / 另一个界面）搜的，类型未必一致，
     * 按错的宽度解释只会显示垃圾数。 */
    int results_type = -1;
    /* 键盘/右键改了选中行之后，下一帧要把这行滚进可视区 —— 只发一次，
     * 否则用户手动滚走会被每帧拽回来。 */
    bool scroll_to_sel = false;
    // 结果分页：几万条时不可能都看，翻页比"调大显示上限再卡一下"实用。
    // 所有"重新搜索"的入口都要把 page_offset 归零，否则会停在第 N 页看不到新结果。
    int64_t page_offset = 0;

    char write_input[128] = "";
    int freeze_limit = 200;
    // 批量写入的二次确认：红色按钮只亮 3 秒，过期自动取消（防止挂着被误点）
    bool confirm_write_all = false;
    double confirm_t = 0.0;

    // ---- 可拖布局（S3）----
    // 0 表示该栏被折叠。left_mem/detail_mem 记"折叠前多宽"，供 F1 / 双击分隔条复位。
    float left_w = 300.0f;
    float left_mem = 300.0f;
    float detail_w = 280.0f;
    float detail_mem = 280.0f;
    float log_h = 116.0f;
    int seen_target_pid = 0; // 用于"attach 成功后自动收起左栏"

    std::vector<std::string> log;

    /* ---- 结果页自动刷新（CE 的 "反复读"）----
     * 默认关：一页 1000 条就是每秒 1000 次现场读，页大时明显吃设备 CPU。 */
    bool auto_results = false;
    double t_results = 0.0;

    // ---- 模块 / 指针分析（独立窗口，不挤主布局）----
    // 模块列表是 900+ 条（Android 上 boot.oat/framework 一大堆），必须带过滤框。
    bool show_modules = false;
    bool show_pointer = false;
    /* ---- 地址簿（F4）----
     * auto 是"开着窗口时每 500ms 重读一遍"。默认关：几十条地址每轮几十次
     * wire 往返，让用户自己决定什么时候开始付这个代价（CE 也是手动/定时可选）。 */
    bool show_track = false;
    std::vector<track_row_t> tracks;
    bool track_auto = false;
    double t_track = 0.0;
    /* 手动添加（CE 的 Add Address Manually）：标签 + 表达式 + 类型。
     * 表达式可以是绝对地址，也可以是"模块+偏移链"，见 resolve_addr_expr。 */
    char track_new_label[64] = "";
    char track_new_expr[160] = "";
    int track_new_type = 2;
    /* F3 的 pointer_path（回溯到模块锚点）：每加一级就是一次全内存扫描，走异步；
     * 结果留成结构化行，才能「一键存成地址簿的链条目」而不是让人手抄偏移。 */
    std::vector<ptr_path_row_t> pp_chains;
    char pp_module[64] = "";
    int pp_depth = 2;
    int pp_lookback = 0x1000;
    int pp_type_idx = 0; /* 0 = qword（64 位进程默认） */
    /* 地址簿只在这些条件下才有意义：attach 了目标、没在跑长任务。
     * 刷新时机的判定写在 track_maybe_auto_refresh() 里，别在 draw 里散着判。 */
    std::vector<module_row_t> modules;
    char module_filter[64] = "";
    int module_sel = -1;
    // attach 换了目标进程后模块列表就过期了。用脏标记而不是"列表为空就拉"，
    // 否则拉失败会每帧重试一次。
    bool module_dirty = true;
    char ptr_addr[64] = "";
    int ptr_depth = 8;
    std::vector<std::string> analysis_out; // 指针链 / 符号解析的多行结果

    /* ---- 内存查看（F5，CE 的 Memory Viewer 最小版）----
     * 只做"按地址看一段、按元素类型解读、pointer 可继续跟随"这三件事：
     * 完整 hex dump + 反汇编要另配引擎，不是这一版的范围。 */
    bool show_view = false;
    char view_addr[64] = "";
    int view_etype = 0;  /* 0=int32 1=float32 2=pointer */
    int view_range = 16; /* 元素个数，设备端上限 512 */
    std::vector<view_el_t> view_els;
    std::string view_err; /* 读取失败原因（空 = 正常） */
    bool view_base_mapped = false;
    double view_t = 0.0; /* 上次读取时间，用于"自动跟随"节流 */
    bool view_auto = false;

    // ---- 与 AI 联动（协议见 server/shared_ctx.h）----
    // search_mode 是给人看的语义标签：手动搜索时 AI 只有知道"这是精确搜索还是
    // 区间搜索"，才能正确解释 value_input 里那个 "90-110" 到底是区间还是字面量。
    std::string search_mode = "none"; // none / exact / range / fuzzy
    std::string last_action = "";
    std::string applied_cmd_id; // 已执行的指令 id，防重复执行
    double t_pub = 0.0;         // 上次写 context.json
    double t_cmd = 0.0;         // 上次轮询 cmd.json
    double t_follow = 0.0;      // 上次比对设备侧结果数
    int64_t total_seen = -1;    // 本地已知的 result_count，用于识别外部改动
    bool ai_context = true;     // 是否对外提供上下文（关掉就不再写文件）
    int ai_cmds_done = 0;       // 已响应的 AI 指令数（顶栏显示）
    std::string ai_note;        // 顶栏提示：AI 刚做了什么
    double ai_note_t = 0.0;     // 提示的过期时间
};
/* 单页硬顶：与设备端一致（agentd/cmd_search.c: `if (limit > 10000) limit = 10000`）。
 * 曾经 UI 提供 20000 档，多出的部分被设备静默截断，而翻页仍按 page_limit 步进 ——
 * 3 万条结果时第 10001~20000 条永远翻不到（"第 X - Y" 行号也跟着错）。
 * 两侧用同一个数字，别各写一份。 */
inline constexpr int MAX_PAGE_LIMIT = 10000;
extern app_t g_app;
extern gg::async_runner_t g_runner;
extern const char *TYPE_NAMES[7];
extern const char *REGION_NAMES[3];
void logf(const char *fmt, ...);
