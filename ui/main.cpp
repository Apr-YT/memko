// memko-ui — PC 侧内存搜索界面（imgui + Win32 + D3D11）
//
// 设计取向：
//   - **零第三方运行时依赖**：imgui 源码内联，窗口/D3D11 全用系统库。
//   - **不碰 agentd 协议**：全部操作走 server 的 session_t::call_tool，与 MCP
//     客户端同一条路径 —— 协议改了这里不用跟着改。
//   - 配置读 configs/server.json，与 memko-mcp.exe 同源（含 adb/serial/wire_key）。
//
// 用法：在项目根目录运行 build\pc\memko-ui.exe（配置是相对路径）。
#include <windows.h>
#include <d3d11.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "session.h"

// 异步任务队列（P1-7）：阻塞的 call_tool 丢 worker 线程，UI 线程只做展示。
// 并发语义见该头文件注释与 tests/unit/test_async_runner.cpp。
#include "async_runner.h"

// UI <-> AI 的共享工作上下文（文件通道，见该头文件的说明）
#include "shared_ctx.h"

// ===========================================================================
// D3D11 设备
// ===========================================================================
static ID3D11Device *g_pd3dDevice = nullptr;
static ID3D11DeviceContext *g_pd3dDeviceContext = nullptr;
static IDXGISwapChain *g_pSwapChain = nullptr;
static ID3D11RenderTargetView *g_mainRenderTargetView = nullptr;

static void create_render_target() {
    ID3D11Texture2D *back = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
        g_pd3dDevice->CreateRenderTargetView(back, nullptr, &g_mainRenderTargetView);
        back->Release();
    }
}

static void cleanup_render_target() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

static bool create_device_d3d(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL got;
    const D3D_FEATURE_LEVEL levels[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    if (D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                      D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &got,
                                      &g_pd3dDeviceContext) != S_OK)
        return false;
    create_render_target();
    return true;
}

static void cleanup_device_d3d() {
    cleanup_render_target();
    if (g_pSwapChain) {
        g_pSwapChain->Release();
        g_pSwapChain = nullptr;
    }
    if (g_pd3dDeviceContext) {
        g_pd3dDeviceContext->Release();
        g_pd3dDeviceContext = nullptr;
    }
    if (g_pd3dDevice) {
        g_pd3dDevice->Release();
        g_pd3dDevice = nullptr;
    }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

static bool g_resize = false;
static LRESULT WINAPI wnd_proc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) g_resize = true;
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}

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

static app_t g_app;

// ---- 异步任务（P1-7）----
// 纪律：worker 线程只跑 job 的 run 段 —— 只能 call_tool 和写 job 自己的
// outcome 字段，**绝不许碰 g_app / logf / ui_publish**（那些是 UI 线程的）。
// apply 段由 drain_completed() 在 UI 线程执行。慢操作（搜索家族 / attach /
// connect / 进程列表 / 模块列表 / 指针三件套）走 post_*；快操作（单地址
// 读写/冻结、undo、翻页）保持同步 —— wire 往返 ms 级，异步只会增加状态面。
static gg::async_runner_t g_runner;

// 定义在下方"与 AI 的联动"一节；业务函数（do_connect / attach_pid / ...）
// 都在它之前，所以先声明。必须包在匿名 namespace 里 —— 定义在匿名 namespace
// 内，全局作用域的声明会是另一个实体（匿名 namespace 里所有同名块属于同一个）。
namespace {
void ui_publish(const char *action);
}

static void logf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_app.log.push_back(buf);
    printf("%s\n", buf);
    if (g_app.log.size() > 400) g_app.log.erase(g_app.log.begin(), g_app.log.begin() + 200);
}

// ===========================================================================
// 工具层：session_t::call_tool 返回 MCP 包装 {content:[{text:"<json>"}],isError}
// ===========================================================================
using json_t = nlohmann::json;

struct tool_result_t {
    bool ok = false;
    json_t data;
    std::string err;
};

static tool_result_t call_tool(gg::session_t *sess, const char *name, const json_t &args) {
    tool_result_t tr;
    json_t r = sess->call_tool(name, args);
    if (r.contains("isError") && r["isError"].is_boolean() && r["isError"].get<bool>()) {
        tr.err = r.contains("content") && r["content"].is_array() && !r["content"].empty()
                     ? r["content"][0].value("text", "unknown error")
                     : "unknown error";
        return tr;
    }
    if (!r.contains("content") || !r["content"].is_array() || r["content"].empty()) {
        tr.err = "empty response";
        return tr;
    }
    const std::string text = r["content"][0].value("text", "");
    try {
        tr.data = json_t::parse(text);
        if (tr.data.contains("error") && tr.data["error"].is_object()) {
            tr.err = tr.data["error"].value("message", "tool error");
            return tr;
        }
        tr.ok = true;
    } catch (const std::exception &e) {
        tr.err = std::string("bad json: ") + e.what();
    }
    return tr;
}

static const char *TYPE_NAMES[] = {"byte", "word", "dword", "qword", "float", "double", "bytes"};
static const char *REGION_NAMES[] = {"all", "anonymous", "writable"};

/* 原始位模式 → 可读值。GET_RESULTS 的 value 是 u64 十进制的**原始位**（agentd 一律
 * %llu 输出），float 1.0 到了这里就是 1065353216 —— 必须按结果集类型重解释，
 * 否则界面上看到的"值"根本不是内存里那个浮点数。整型原样返回。 */
static std::string format_bits(const std::string &raw, int type_idx) {
    if ((type_idx != 4 && type_idx != 5) || raw.empty()) return raw;
    const uint64_t bits = strtoull(raw.c_str(), nullptr, 10);
    char buf[48];
    if (type_idx == 4) {
        const uint32_t b32 = static_cast<uint32_t>(bits);
        float f;
        memcpy(&f, &b32, sizeof(f));
        snprintf(buf, sizeof(buf), "%.7g", static_cast<double>(f));
    } else {
        double d;
        memcpy(&d, &bits, sizeof(d));
        snprintf(buf, sizeof(buf), "%.10g", d);
    }
    return std::string(buf);
}

static int type_idx_from_name(const std::string &s) {
    for (int i = 0; i < 6; i++)
        if (s == TYPE_NAMES[i]) return i;
    return -1;
}
/* 单页硬顶：与设备端一致（agentd/cmd_search.c: `if (limit > 10000) limit = 10000`）。
 * 曾经 UI 提供 20000 档，多出的部分被设备静默截断，而翻页仍按 page_limit 步进 ——
 * 3 万条结果时第 10001~20000 条永远翻不到（"第 X - Y" 行号也跟着错）。
 * 两侧用同一个数字，别各写一份。 */
static constexpr int MAX_PAGE_LIMIT = 10000;

static bool parse_num(const char *s, uint64_t *out) {
    if (!s) return false;
    while (*s == ' ') s++;
    if (!*s) return false;
    char *end = nullptr;
    unsigned long long v;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        v = strtoull(s + 2, &end, 16);
    else
        v = strtoull(s, &end, 10);
    if (!end || *end != 0) return false;
    *out = v;
    return true;
}

/* 值输入的合法性：按类型分别判，不再一律按整数。
 *
 * 以前搜索/区间/写值全都用 parse_num 校验，结果浮点类型搜 "1.0" 当场判非法
 * （真机日志 [搜索] 值非法: 1.0）—— 搜 float 最常用的就是这个写法，等于把
 * float/double 搜索废掉。设备端本来就收字符串自己解析（memko_search /
 * memko_write 的 value 都是文本），UI 这里只需要拦明显手误，不该比设备更严。
 *   byte/word/dword/qword —— 十进制或 0x 十六进制整数
 *   float/double          —— strtod 能整段吃完即可（小数、科学计数、inf/nan）
 *   bytes                —— 十六进制串（长度奇偶与上限交给设备端报错） */
static bool value_syntax_ok(const char *s, int type_idx) {
    if (!s) return false;
    while (*s == ' ') s++;
    if (!*s) return false;
    if (type_idx == 4 || type_idx == 5) {
        char *end = nullptr;
        strtod(s, &end);
        return end && end != s && *end == 0;
    }
    if (type_idx == 6) {
        for (const char *p = s; *p; p++) {
            const char c = *p;
            const bool hex =
                (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) return false;
        }
        return true;
    }
    uint64_t v = 0;
    return parse_num(s, &v);
}

// ===========================================================================
// 业务
// ===========================================================================
static bool load_config(gg::server_config_t *cfg) {
    std::ifstream f("configs/server.json");
    if (!f) {
        logf("[配置] 找不到 configs/server.json —— 请在项目根目录运行本程序");
        return false;
    }
    json_t j;
    try {
        f >> j;
    } catch (const std::exception &e) {
        logf("[配置] 解析失败: %s", e.what());
        return false;
    }
    auto rd = [&](const char *k, std::string &dst) {
        if (j.contains(k) && j[k].is_string()) dst = j[k].get<std::string>();
    };
    rd("adb", cfg->adb);
    rd("serial", cfg->serial);
    rd("wire_key", cfg->wire_key);
    if (j.contains("agent_port") && j["agent_port"].is_number())
        cfg->agent_port = j["agent_port"].get<int>();
    cfg->transport = "none";
    return true;
}

/* 进程列表解析：exec（worker）与 apply（UI）共用，避免两处各写一份漂移。 */
static void parse_procs(const json_t &data, std::vector<proc_entry_t> *out) {
    out->clear();
    if (data.contains("processes") && data["processes"].is_array()) {
        for (const auto &p : data["processes"]) {
            proc_entry_t e;
            e.pid = p.value("pid", 0);
            e.comm = p.value("comm", std::string());
            e.name = p.value("name", std::string());
            if (e.name.empty()) e.name = e.comm;
            out->push_back(e);
        }
    }
}

struct procs_job_t {
    tool_result_t tr;
};
static void exec_refresh_procs(gg::session_t *sess, procs_job_t *j) {
    j->tr = call_tool(sess, "memko_list_processes", json_t::object());
}
static void apply_refresh_procs(procs_job_t *j) {
    if (!j->tr.ok) {
        logf("[进程] 获取失败: %s", j->tr.err.c_str());
        return;
    }
    parse_procs(j->tr.data, &g_app.procs);
    logf("[进程] 共 %zu 个", g_app.procs.size());
}
static void refresh_procs() {
    if (!g_app.sess) return;
    procs_job_t j;
    exec_refresh_procs(g_app.sess.get(), &j);
    apply_refresh_procs(&j);
}
static void post_refresh_procs() {
    if (!g_app.sess) return;
    auto j = std::make_shared<procs_job_t>();
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "刷新进程列表", [sess, j] { exec_refresh_procs(sess, j.get()); },
        [j] { apply_refresh_procs(j.get()); });
}

static void refresh_procs();
static void post_refresh_procs();

/* do_connect 拆 exec/apply：新建 session_t + device_info 在 worker 跑（adb
 * forward + wire 握手约 1~2s，设备不在时更久），swap 只在 UI 线程发生。
 * 所有权用 unique_ptr：worker 建好后放进 connect_job_t，UI 线程 move 给
 * g_app.sess（move 赋值顺带释放旧连接）。按钮在 busy 时禁用，不会有
 * worker 还持有旧指针。 */
struct connect_job_t {
    std::unique_ptr<gg::session_t> sess;
    tool_result_t tr;
};
static void exec_connect(const gg::server_config_t &cfg, connect_job_t *j) {
    j->sess = std::make_unique<gg::session_t>(cfg);
    j->tr = call_tool(j->sess.get(), "memko_device_info", json_t::object());
}
static void apply_connect(connect_job_t *j) {
    // move 赋值先释放旧的 g_app.sess，再接管新的；worker 已不再持有 j->sess。
    if (j->sess) g_app.sess = std::move(j->sess);
    if (!j->tr.ok) {
        g_app.connected = false;
        g_app.status = "连接失败";
        logf("[连接] 失败: %s", j->tr.err.c_str());
        return;
    }
    g_app.connected = true;
    g_app.driver_state = j->tr.data.value("drv_state", -1);
    g_app.status = j->tr.data.value("drv_state_str", std::string("?"));
    logf("[连接] 成功 driver_state=%d (%s)", g_app.driver_state, g_app.status.c_str());
    post_refresh_procs();
    ui_publish("connect");
}
static void do_connect() {
    gg::server_config_t cfg;
    if (!load_config(&cfg)) return;
    connect_job_t j;
    exec_connect(cfg, &j);
    apply_connect(&j);
}
static void post_connect() {
    gg::server_config_t cfg;
    if (!load_config(&cfg)) return;
    auto j = std::make_shared<connect_job_t>();
    g_runner.post(
        "连接设备", [cfg, j] { exec_connect(cfg, j.get()); }, [j] { apply_connect(j.get()); });
}

struct attach_job_t {
    tool_result_t tr;
    int pid = 0;
};
static void exec_attach(gg::session_t *sess, attach_job_t *j) {
    j->tr = call_tool(sess, "memko_attach", json_t{{"pid", j->pid}});
}
static void apply_attach(attach_job_t *j) {
    if (!j->tr.ok) {
        logf("[attach] pid=%d 失败: %s", j->pid, j->tr.err.c_str());
        return;
    }
    g_app.target_pid = j->pid;
    g_app.target_name = j->tr.data.value("name", std::string());
    g_app.hits.clear();
    g_app.hit_total = 0;
    g_app.hit_sel = -1;
    g_app.search_mode = "none"; // 换进程后旧搜索条件不再成立
    g_app.total_seen = 0;
    g_app.page_offset = 0;
    g_app.modules.clear(); // 模块列表属于上一个进程，必须重拉
    g_app.module_dirty = true;
    g_app.analysis_out.clear();
    logf("[attach] pid=%d %s", j->pid, g_app.target_name.c_str());
    ui_publish("attach");
}
static void attach_pid(int pid) {
    if (!g_app.sess || pid <= 0) return;
    attach_job_t j;
    j.pid = pid;
    exec_attach(g_app.sess.get(), &j);
    apply_attach(&j);
}
static void post_attach(int pid) {
    if (!g_app.sess || pid <= 0) return;
    auto j = std::make_shared<attach_job_t>();
    j->pid = pid;
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "attach 进程", [sess, j] { exec_attach(sess, j.get()); }, [j] { apply_attach(j.get()); });
}

static void refresh_results(int limit, bool quiet = false) {
    if (!g_app.sess) return;
    tool_result_t c = call_tool(g_app.sess.get(), "memko_result_count", json_t::object());
    if (c.ok) {
        g_app.hit_total = c.data.value("count", static_cast<int64_t>(0));
        /* 类型每次都重读：外部客户端换了结果集，这里能立刻跟上；
         * 没给 type（模糊态未物化 / 旧版 agentd）就置 -1，按原始位显示。 */
        g_app.results_type = -1;
        if (c.data.contains("type") && c.data["type"].is_string())
            g_app.results_type = type_idx_from_name(c.data["type"].get<std::string>());
    }

    // 结果数可能变小（refine / undo / 换搜索），offset 要夹回合法范围；
    // 否则会拉到空页，看起来像"结果没了"。
    if (limit <= 0) limit = 1000;
    if (limit > MAX_PAGE_LIMIT) limit = MAX_PAGE_LIMIT;
    /* offset 步进用的是 g_app.page_limit，请求用的是 limit —— 两者必须等大，
     * 否则翻页会跳过被设备截断的那一段。这里顺手把 page_limit 收进硬顶内。 */
    if (g_app.page_limit > MAX_PAGE_LIMIT) g_app.page_limit = MAX_PAGE_LIMIT;
    if (g_app.page_offset >= g_app.hit_total)
        g_app.page_offset = (g_app.hit_total > 0) ? ((g_app.hit_total - 1) / limit) * limit : 0;
    if (g_app.page_offset < 0) g_app.page_offset = 0;

    tool_result_t q = call_tool(g_app.sess.get(), "memko_get_results",
                                json_t{{"offset", g_app.page_offset}, {"limit", limit}});
    if (!q.ok) {
        logf("[结果] 拉取失败: %s", q.err.c_str());
        return;
    }

    /* 值变化高亮的基础：agentd 的 get_results 是**现场读值**（results_get_page
     * 逐条 memcpy 目标进程内存），所以同一页重拉一次就能看到值有没有动。
     * 用"地址 → 上次的值"做索引再逐条比：翻页/换结果集时地址整批不同，
     * 天然不会误标成"变了"。 */
    std::map<uint64_t, std::string> prev_val;
    uint64_t keep_sel_addr = 0;
    if (g_app.hit_sel >= 0 && g_app.hit_sel < static_cast<int>(g_app.hits.size()))
        keep_sel_addr = g_app.hits[g_app.hit_sel].addr;
    for (size_t i = 0; i < g_app.hits.size(); i++)
        prev_val[g_app.hits[i].addr] = g_app.hits[i].value;

    g_app.hits.clear();
    if (q.data.contains("results") && q.data["results"].is_array()) {
        for (const auto &it : q.data["results"]) {
            hit_row_t h;
            h.addr_hex = it.value("addr", std::string("0"));
            h.addr = strtoull(h.addr_hex.c_str(), nullptr, 0);
            h.value = it.value("value", std::string());
            h.value_hex = it.value("value_hex", std::string());
            h.disp = format_bits(h.value, g_app.results_type);
            auto pv = prev_val.find(h.addr);
            if (pv != prev_val.end() && !pv->second.empty() && pv->second != h.value) {
                h.prev_value = format_bits(pv->second, g_app.results_type);
                h.changed = true;
                /* 只有界面帧里才有 ImGui 上下文（首帧之前的 init 调用没有），
                 * 拿不到时间就从 0 起算 —— 高亮会显示到第一次刷新，不会崩。 */
                h.changed_t = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
            }
            g_app.hits.push_back(h);
        }
    }

    /* 选中行跟着地址走：自动刷新/手动重拉时不该把用户正在看的那一行清掉。
     * 地址不在新页里（翻页、refine 后被筛掉）才退回"无选中"。 */
    g_app.hit_sel = -1;
    if (keep_sel_addr) {
        for (size_t i = 0; i < g_app.hits.size(); i++) {
            if (g_app.hits[i].addr == keep_sel_addr) {
                g_app.hit_sel = static_cast<int>(i);
                break;
            }
        }
    }
    g_app.scroll_to_sel = false;        /* 换了页/换了结果集，别把上一页的滚动目标留给新页 */
    g_app.total_seen = g_app.hit_total; // 本地刚刷过，这个数字就是基准
    /* 自动刷新每秒一次，不能每秒往日志里塞一行（400 条的环形缓冲区会被它冲干净）。 */
    if (!quiet)
        logf("[结果] 总数 %lld，本页 %zu 条（offset=%lld）",
             static_cast<long long>(g_app.hit_total), g_app.hits.size(),
             static_cast<long long>(g_app.page_offset));
}

/* 搜索家族共享的 job：输入在 post 时快照 —— worker 跑的那 0.2s 里用户可能
 * 正在改输入框，直接读 g_app 就是数据竞争。 */
struct search_job_t {
    tool_result_t tr;
    char value[128] = "";
    int type_idx = 2;
    int region_idx = 0;
    std::string range_lo, range_hi; // range 用
    std::string refine_op;          // refine 用
};

static void exec_exact_search(gg::session_t *sess, search_job_t *j) {
    j->tr = call_tool(sess, "memko_search",
                      json_t{{"value", j->value},
                             {"type", TYPE_NAMES[j->type_idx]},
                             {"region", REGION_NAMES[j->region_idx]}});
}
static void apply_exact_search(search_job_t *j) {
    g_app.page_offset = 0; // 新结果从第一页看
    if (!j->tr.ok) {
        logf("[搜索] 失败: %s", j->tr.err.c_str());
        return;
    }
    g_app.search_mode = "exact";
    logf("[搜索] %s=%s -> %lld 条%s", TYPE_NAMES[j->type_idx], j->value,
         static_cast<long long>(j->tr.data.value("count", static_cast<int64_t>(0))),
         j->tr.data.value("truncated", false) ? "（已截断）" : "");
    refresh_results(g_app.page_limit);
    ui_publish("exact_search");
}
// 同步入口：AI 指令 / 启动 auto-* 用（行为与异步化之前一致）
static void do_exact_search() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[搜索] 先 attach 进程");
        return;
    }
    if (!value_syntax_ok(g_app.value_input, g_app.type_idx)) {
        logf("[搜索] 值非法: %s", g_app.value_input);
        return;
    }
    search_job_t j;
    snprintf(j.value, sizeof(j.value), "%s", g_app.value_input);
    j.type_idx = g_app.type_idx;
    j.region_idx = g_app.region_idx;
    exec_exact_search(g_app.sess.get(), &j);
    apply_exact_search(&j);
}
static void post_exact_search() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[搜索] 先 attach 进程");
        return;
    }
    if (!value_syntax_ok(g_app.value_input, g_app.type_idx)) {
        logf("[搜索] 值非法: %s", g_app.value_input);
        return;
    }
    auto j = std::make_shared<search_job_t>();
    snprintf(j->value, sizeof(j->value), "%s", g_app.value_input);
    j->type_idx = g_app.type_idx;
    j->region_idx = g_app.region_idx;
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "精确搜索", [sess, j] { exec_exact_search(sess, j.get()); },
        [j] { apply_exact_search(j.get()); });
}

static void exec_range_search(gg::session_t *sess, search_job_t *j) {
    j->tr = call_tool(sess, "memko_search_range",
                      json_t{{"min", j->range_lo},
                             {"max", j->range_hi},
                             {"type", TYPE_NAMES[j->type_idx]},
                             {"region", REGION_NAMES[j->region_idx]}});
}
static void apply_range_search(search_job_t *j) {
    g_app.page_offset = 0;
    if (!j->tr.ok) {
        logf("[区间] 失败: %s", j->tr.err.c_str());
        return;
    }
    g_app.search_mode = "range";
    logf("[区间] %s-%s -> %lld 条", j->range_lo.c_str(), j->range_hi.c_str(),
         static_cast<long long>(j->tr.data.value("count", static_cast<int64_t>(0))));
    refresh_results(g_app.page_limit);
    ui_publish("range_search");
}
// 解析 "90-110" 输入；成功填 job 并返回 true
static bool fill_range_job(search_job_t *j) {
    std::string s = g_app.value_input;
    size_t dash = s.find('-');
    if (dash == std::string::npos) {
        logf("[区间] 需要 \"min-max\"，例如 90-110");
        return false;
    }
    j->range_lo = s.substr(0, dash);
    j->range_hi = s.substr(dash + 1);
    if (!value_syntax_ok(j->range_lo.c_str(), g_app.type_idx) ||
        !value_syntax_ok(j->range_hi.c_str(), g_app.type_idx)) {
        logf("[区间] 数值非法: %s", s.c_str());
        return false;
    }
    j->type_idx = g_app.type_idx;
    j->region_idx = g_app.region_idx;
    return true;
}
static void do_range_search() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[区间] 先 attach 进程");
        return;
    }
    search_job_t j;
    if (!fill_range_job(&j)) return;
    exec_range_search(g_app.sess.get(), &j);
    apply_range_search(&j);
}
static void post_range_search() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[区间] 先 attach 进程");
        return;
    }
    auto j = std::make_shared<search_job_t>();
    if (!fill_range_job(j.get())) return;
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "区间搜索", [sess, j] { exec_range_search(sess, j.get()); },
        [j] { apply_range_search(j.get()); });
}

static void exec_unknown_init(gg::session_t *sess, search_job_t *j) {
    j->tr = call_tool(
        sess, "memko_search_unknown_init",
        json_t{{"type", TYPE_NAMES[j->type_idx]}, {"region", REGION_NAMES[j->region_idx]}});
}
static void apply_unknown_init(search_job_t *j) {
    g_app.page_offset = 0;
    if (!j->tr.ok) {
        logf("[模糊] 首次扫描失败: %s", j->tr.err.c_str());
        return;
    }
    logf("[模糊] 首次扫描完成，%lld 个元素 —— 改数值后点\"再次扫描\"",
         static_cast<long long>(j->tr.data.value("elements", static_cast<int64_t>(0))));
    g_app.hits.clear();
    g_app.hit_total = 0;
    ui_publish("fuzzy_init");
}
static void do_unknown_init() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[模糊] 先 attach 进程");
        return;
    }
    search_job_t j;
    j.type_idx = g_app.type_idx;
    j.region_idx = g_app.region_idx;
    exec_unknown_init(g_app.sess.get(), &j);
    apply_unknown_init(&j);
}
static void post_unknown_init() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[模糊] 先 attach 进程");
        return;
    }
    auto j = std::make_shared<search_job_t>();
    j->type_idx = g_app.type_idx;
    j->region_idx = g_app.region_idx;
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "模糊首次扫描", [sess, j] { exec_unknown_init(sess, j.get()); },
        [j] { apply_unknown_init(j.get()); });
}

static void exec_refine(gg::session_t *sess, search_job_t *j) {
    j->tr = call_tool(sess, "memko_search_refine", json_t{{"op", j->refine_op}});
}
static void apply_refine(search_job_t *j) {
    if (!j->tr.ok) {
        logf("[再次扫描 %s] 失败: %s", j->refine_op.c_str(), j->tr.err.c_str());
        return;
    }
    int64_t remain = j->tr.data.value("remaining", static_cast<int64_t>(0));
    logf("[再次扫描 %s] 剩余 %lld", j->refine_op.c_str(), static_cast<long long>(remain));
    ui_publish("refine");
    if (remain > 0 && remain <= 100000)
        refresh_results(g_app.page_limit);
    else {
        g_app.hits.clear();
        g_app.hit_total = remain;
    }
}
static void do_refine(const char *op) {
    if (!g_app.sess) return;
    search_job_t j;
    j.refine_op = op;
    exec_refine(g_app.sess.get(), &j);
    apply_refine(&j);
}
static void post_refine(const char *op) {
    if (!g_app.sess) return;
    auto j = std::make_shared<search_job_t>();
    j->refine_op = op;
    gg::session_t *sess = g_app.sess.get();
    char label[64];
    snprintf(label, sizeof(label), "再次扫描(%s)", op);
    g_runner.post(label, [sess, j] { exec_refine(sess, j.get()); }, [j] { apply_refine(j.get()); });
}

static void do_undo() {
    if (!g_app.sess) return;
    tool_result_t r = call_tool(g_app.sess.get(), "memko_search_undo", json_t::object());
    if (!r.ok) {
        logf("[撤销] 失败: %s", r.err.c_str());
        return;
    }
    logf("[撤销] 恢复到 %lld",
         static_cast<long long>(r.data.value("remaining", static_cast<int64_t>(0))));
    ui_publish("undo");
}

static void do_clear() {
    if (!g_app.sess) return;
    call_tool(g_app.sess.get(), "memko_clear_results", json_t::object());
    g_app.hits.clear();
    g_app.hit_total = 0;
    g_app.total_seen = 0;
    g_app.page_offset = 0;
    g_app.search_mode = "none";
    logf("[清空]");
    ui_publish("clear");
}

static void do_read_one(uint64_t addr) {
    if (!g_app.sess) return;
    char a[32];
    snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(addr));
    tool_result_t r = call_tool(g_app.sess.get(), "memko_read",
                                json_t{{"addr", a}, {"type", TYPE_NAMES[g_app.type_idx]}});
    if (!r.ok) {
        logf("[读] %s 失败: %s", a, r.err.c_str());
        return;
    }
    /* memko_read 的整数类型**返回 value_hex**（见 agentd/cmd_mem.c 里 send_ok 之前的
     * 那段：value 走 JSON double，qword ≥ 2^53 会丢低位，0xFFFFFFFFFFFFFFF0 会回成
     * 18446744073709552000）。所以整数一律以 value_hex 为准，抄地址才不会抄错。
     * 这里曾有一版注释断言"memko_read 没有 value_hex"，据此只打了 value —— 那句是错的，
     * 上面那段 hex 是 2026-12-07 审查补的，不是没有。 */
    const json_t v = r.data.contains("value") ? r.data["value"] : json_t(nullptr);
    const int nb = r.data.value("bytes", 0);
    const std::string vh = r.data.value("value_hex", std::string());
    if (!vh.empty() && g_app.type_idx <= 3) {
        logf("[读] %s = %llu (%s, %d 字节)", a, strtoull(vh.c_str(), nullptr, 0), vh.c_str(), nb);
    } else if (v.is_number_unsigned())
        logf("[读] %s = %llu (0x%llx, %d 字节)", a,
             static_cast<unsigned long long>(v.get<uint64_t>()),
             static_cast<unsigned long long>(v.get<uint64_t>()), nb);
    else if (v.is_number_integer())
        logf("[读] %s = %lld (0x%llx, %d 字节)", a, static_cast<long long>(v.get<int64_t>()),
             static_cast<unsigned long long>(static_cast<uint64_t>(v.get<int64_t>())), nb);
    else
        logf("[读] %s = %s (%d 字节)", a, v.dump().c_str(), nb);
}

static void do_write(uint64_t addr) {
    if (!g_app.sess) return;
    if (!value_syntax_ok(g_app.write_input, g_app.type_idx)) {
        logf("[写] 值非法: %s", g_app.write_input);
        return;
    }
    char a[32];
    snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(addr));
    tool_result_t r = call_tool(
        g_app.sess.get(), "memko_write",
        json_t{{"addr", a}, {"type", TYPE_NAMES[g_app.type_idx]}, {"value", g_app.write_input}});
    if (!r.ok) {
        logf("[写] %s 失败: %s", a, r.err.c_str());
        return;
    }
    logf("[写] %s <- %s（%d 字节）", a, g_app.write_input, r.data.value("bytes", 0));
}

static void do_freeze(uint64_t addr, const char *val) {
    if (!g_app.sess) return;
    char a[32];
    snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(addr));
    json_t args = {{"addr", a}, {"type", TYPE_NAMES[g_app.type_idx]}};
    if (val && *val) args["value"] = val;
    tool_result_t r = call_tool(g_app.sess.get(), "memko_freeze", args);
    if (!r.ok) {
        logf("[冻结] %s 失败: %s", a, r.err.c_str());
        return;
    }
    logf("[冻结] %s = %s", a, (val && *val) ? val : "(当前值)");
}

static void do_unfreeze(uint64_t addr) {
    if (!g_app.sess) return;
    char a[32];
    snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(addr));
    tool_result_t r = call_tool(g_app.sess.get(), "memko_unfreeze", json_t{{"addr", a}});
    if (!r.ok) {
        logf("[解冻] %s 失败: %s", a, r.err.c_str());
        return;
    }
    logf("[解冻] %s", a);
}

// ===========================================================================
// 地址簿（F4）—— CE 的 address list
// ===========================================================================
/* 复制到剪贴板统一走这里：imgui 的 SetClipboardText 由 Win32 后端落成
 * CF_UNICODETEXT，比自己开 OpenClipboard + GlobalAlloc 那套样板短，
 * 也不会因为别的进程占着剪贴板而静默失败。 */
static void copy_text(const std::string &s) {
    ImGui::SetClipboardText(s.c_str());
    logf("[复制] %s", s.c_str());
}
/* 为什么要有它：结果集是"这一次搜索的候选"，refine/undo/换搜索/翻页都会换掉整页，
 * 而真正要盯的那几个值（血量、金币、坐标）需要跨搜索一直留在手边。CE 的流程
 * 是"搜到 → 加入地址簿 → 之后只在地址簿里改/冻"，这边照同一套来。
 *
 * 落盘用 memko-ui.track（纯文本、一行一条），与 memko-ui.layout 同一个位置：
 * 仓库根，已被 .gitignore 忽略。格式 expr<TAB>label<TAB>type_idx：
 *   - 第一列是**表达式**，不是绝对地址：只有绝对地址的话，游戏一重启整本簿子
 *     全变野指针；"模块+偏移链"才能跨存档/重开继续指同一个成员（语法见
 *     resolve_addr_expr）。旧版文件第一列是不带 0x 的十六进制，读的时候补齐。
 *   - frozen 不落盘：冻结是会话态，重启后设备端那张表已经空了，
 *     存下来只会显示"冻结中"却其实没冻 —— 宁可显示真实状态。
 * 坏行（表达式解析不了 / 列数不够）整行跳过，不阻塞后面的行。 */
static const char *TRACK_PATH = "memko-ui.track";

static std::string str_trim(const std::string &s) {
    size_t a = 0, b = s.size();
    auto sp = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (a < b && sp(s[a])) a++;
    while (b > a && sp(s[b - 1])) b--;
    return s.substr(a, b - a);
}

/* 单个数值 token：0x 十六进制或十进制，必须整段吃完。 */
static bool parse_addr_token(const std::string &s, uint64_t *out) {
    if (s.empty()) return false;
    const char *p = s.c_str();
    int base = 10;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        base = 16;
    }
    if (!*p) return false;
    char *end = nullptr;
    const unsigned long long v = strtoull(p, &end, base);
    if (end == p || *end != '\0') return false;
    *out = static_cast<uint64_t>(v);
    return true;
}

/* 偏移可以是负数：CE 的 offset 就是带符号的，对象成员在堆对象里向左、
 * 或锚点取的是对象尾部时都会出现负偏移。地址本身不允许负，所以只在这里放开符号。 */
static bool parse_off_token(const std::string &s, int64_t *out) {
    std::string t = str_trim(s);
    if (t.empty()) return false;
    bool neg = false;
    if (t[0] == '+' || t[0] == '-') {
        neg = t[0] == '-';
        t = str_trim(t.substr(1));
    }
    uint64_t v = 0;
    if (!parse_addr_token(t, &v)) return false;
    *out = neg ? -static_cast<int64_t>(v) : static_cast<int64_t>(v);
    return true;
}

/* 是否"单个绝对地址"（没有模块名、没有解引用级）。只有它是 false 的行才需要
 * 每次刷新重新解析 —— 绝对地址在簿子里就该原样用，不必白跑一趟模块列表。 */
static bool expr_is_plain_addr(const std::string &expr) {
    const std::string s = str_trim(expr);
    uint64_t v = 0;
    return parse_addr_token(s, &v);
}

/* 模块列表 JSON → g_app.modules。F2 的异步路径与表达式解析的同步路径共用这一份，
 * 免得两处对字段的假设漂移（base 是字符串、size 是数字，name 缺失时取路径尾名）。 */
static uint64_t u64_from_json(const json_t &v) {
    if (v.is_string()) return strtoull(v.get<std::string>().c_str(), nullptr, 0);
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer()) return static_cast<uint64_t>(v.get<int64_t>());
    return 0;
}

static void take_modules_json(const json_t &data) {
    g_app.modules.clear();
    if (!data.contains("modules") || !data["modules"].is_array()) return;
    for (const auto &m : data["modules"]) {
        module_row_t x;
        x.base = u64_from_json(m.value("base", json_t()));
        x.size = u64_from_json(m.value("size", json_t()));
        x.name = m.value("name", std::string());
        x.path = m.value("path", std::string());
        if (x.name.empty()) {
            const size_t slash = x.path.find_last_of('/');
            x.name = (slash == std::string::npos) ? x.path : x.path.substr(slash + 1);
        }
        g_app.modules.push_back(x);
    }
}

/* 解析表达式时可能还没开过 F2，模块列表是空的 —— 现拉一次。
 * 不走 async：调用点是"用户点了添加/刷新"，几十毫秒的同步等待比一个半成品
 * 状态机简单；失败就明确说拿不到，不留下"解析成功但地址是 0"的假象。 */
static bool load_modules_sync() {
    if (!g_app.modules.empty()) return true;
    if (!g_app.sess || g_app.target_pid == 0) return false;
    tool_result_t r = call_tool(g_app.sess.get(), "memko_module_list", json_t::object());
    if (!r.ok) {
        logf("[模块] 拉取失败: %s", r.err.c_str());
        return false;
    }
    take_modules_json(r.data);
    return !g_app.modules.empty();
}

/* session 层把工具的 error 对象原样回成 JSON 文本，直接塞进 tooltip 或 96 字节的
 * err 缓冲只会剩半截花括号。这里取 message；不是 JSON 就原样用（有些错误本来就是
 * 纯文本）。 */
static std::string err_text(const std::string &err) {
    try {
        const json_t j = json_t::parse(err);
        if (j.contains("error") && j["error"].is_object()) return j["error"].value("message", err);
        if (j.contains("message") && j["message"].is_string())
            return j["message"].get<std::string>();
    } catch (const std::exception &) {
    }
    return err;
}

/* ---- 地址表达式（CE 的 pointer path）----
 * 语法只留一种写法，别的都拒绝，避免"看起来像支持的"歧义：
 *   0x7ff6a1b2c3d4                       绝对地址（等价于旧格式）
 *   libil2cpp.so+0x1a2b3c, 0x18, 0x2c0   模块内偏移 → 解引用 + 偏移 → 解引用 + 偏移
 * 语义与 CE 一致：base+off0 是**指针位置**，读 8 字节得 p1，p1+off1 是下一个
 * 指针位置……最后一级加完偏移得到的地址就是值本身（不再解引用）。
 * 首段省略模块名、只给绝对地址时，后面的偏移同样按"读指针再加偏移"走。
 * 失败必须给出人能看懂的层级信息（第几级、是读不到还是空指针），否则地址簿
 * 里只会留下一个 — 和一句"解析失败"，等于让人猜。 */
static bool resolve_addr_expr(const std::string &expr_in, uint64_t *out_addr, std::string *err) {
    const std::string expr = str_trim(expr_in);
    if (expr.empty()) {
        *err = "表达式为空";
        return false;
    }
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        const size_t comma = expr.find(',', start);
        parts.push_back(str_trim(
            expr.substr(start, comma == std::string::npos ? std::string::npos : comma - start)));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    if (parts.empty() || parts[0].empty()) {
        *err = "表达式为空";
        return false;
    }

    uint64_t cur = 0;
    if (!parse_addr_token(parts[0], &cur)) {
        const size_t plus = parts[0].rfind('+');
        if (plus == std::string::npos) {
            *err = "首段既不是地址也不是「模块+偏移」";
            return false;
        }
        const std::string mod = str_trim(parts[0].substr(0, plus));
        uint64_t off = 0;
        if (mod.empty() || !parse_addr_token(str_trim(parts[0].substr(plus + 1)), &off)) {
            *err = "「模块+偏移」写法不对";
            return false;
        }
        if (!load_modules_sync()) {
            *err = "拿不到模块列表（先连接并 attach 目标进程）";
            return false;
        }
        const module_row_t *hit = nullptr;
        for (const auto &m : g_app.modules)
            if (m.name == mod) {
                hit = &m;
                break;
            }
        if (!hit) /* 退一步做子串匹配：libil2cpp 这种带前缀/后缀的写法太常见 */
            for (const auto &m : g_app.modules)
                if (m.name.find(mod) != std::string::npos) {
                    hit = &m;
                    break;
                }
        if (!hit) {
            *err = "模块未找到: " + mod;
            return false;
        }
        cur = hit->base + off;
    }

    for (size_t i = 1; i < parts.size(); i++) {
        int64_t off = 0;
        if (!parse_off_token(parts[i], &off)) {
            *err = "第 " + std::to_string(i) + " 级偏移不是数值";
            return false;
        }
        char a[32];
        snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(cur));
        tool_result_t r =
            call_tool(g_app.sess.get(), "memko_read", json_t{{"addr", a}, {"type", "qword"}});
        if (!r.ok) {
            *err = "第 " + std::to_string(i) + " 级读指针失败: " + err_text(r.err);
            return false;
        }
        uint64_t p = 0;
        if (r.data.contains("value_hex") && r.data["value_hex"].is_string())
            p = strtoull(r.data["value_hex"].get<std::string>().c_str(), nullptr, 0);
        else if (r.data.contains("value"))
            p = u64_from_json(r.data["value"]);
        if (p == 0) {
            *err = "第 " + std::to_string(i) + " 级指针为空（上一级地址可能已变）";
            return false;
        }
        /* 负数偏移按补码回绕相加：p - 0x20 用 uint64 运算就是 p + (uint64)-0x20，
         * 与设备端 offset 的 int64 语义一致，不另做饱和处理。 */
        cur = p + static_cast<uint64_t>(off);
    }
    if (cur == 0) {
        *err = "解析结果为空地址";
        return false;
    }
    *out_addr = cur;
    return true;
}

static void track_save() {
    FILE *f = fopen(TRACK_PATH, "w");
    if (!f) {
        logf("[地址簿] 保存失败（%s 不可写）", TRACK_PATH);
        return;
    }
    auto flat = [](std::string s) {
        for (size_t k = 0; k < s.size(); k++)
            if (s[k] == '\t' || s[k] == '\n' || s[k] == '\r') s[k] = ' ';
        return s;
    };
    for (size_t i = 0; i < g_app.tracks.size(); i++) {
        const track_row_t &t = g_app.tracks[i];
        const std::string expr = t.expr[0] ? t.expr : t.addr_hex;
        fprintf(f, "%s\t%s\t%d\n", flat(expr).c_str(), flat(t.label).c_str(), t.type_idx);
    }
    fclose(f);
}

static void track_load() {
    FILE *f = fopen(TRACK_PATH, "r");
    if (!f) return; /* 首次运行：地址簿空着是正常状态 */
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p1 = strchr(line, '\t');
        if (!p1) continue;
        *p1 = '\0';
        char *p2 = strchr(p1 + 1, '\t');
        if (!p2) continue;
        *p2 = '\0';
        std::string expr = str_trim(line);
        if (expr.empty()) continue;
        /* 旧格式（2026-12-07 之前）：第一列是裸十六进制地址。新格式一律带 0x 或
         * 写成模块+偏移，所以"既没有 0x 也没有运算符"的只可能是旧行。 */
        if (expr.find('+') == std::string::npos && expr.find(',') == std::string::npos &&
            !(expr.size() > 1 && expr[0] == '0' && (expr[1] == 'x' || expr[1] == 'X')))
            expr = "0x" + expr;

        track_row_t t;
        snprintf(t.expr, sizeof(t.expr), "%s", expr.c_str());
        t.chained = !expr_is_plain_addr(expr);
        uint64_t addr = 0;
        if (!t.chained && parse_addr_token(expr, &addr)) {
            t.addr = addr;
            char hex[32];
            snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(addr));
            t.addr_hex = hex;
        } else if (!t.chained) {
            continue; /* 0 地址 / 解析不了：保留也没法读 */
        }
        snprintf(t.label, sizeof(t.label), "%s", p1 + 1);
        int ty = atoi(p2 + 1);
        if (ty < 0 || ty > 5) ty = 2; /* 只支持定长整型/浮点；越界一律按 dword */
        t.type_idx = ty;
        g_app.tracks.push_back(t);
    }
    fclose(f);
    if (!g_app.tracks.empty()) logf("[地址簿] 载入 %zu 条（%s）", g_app.tracks.size(), TRACK_PATH);
}

static int track_find(uint64_t addr) {
    for (size_t i = 0; i < g_app.tracks.size(); i++)
        if (g_app.tracks[i].addr == addr) return static_cast<int>(i);
    return -1;
}

static int track_find_expr(const std::string &expr) {
    for (size_t i = 0; i < g_app.tracks.size(); i++)
        if (expr == g_app.tracks[i].expr) return static_cast<int>(i);
    return -1;
}

static bool track_read_one(int idx); /* 定义在下面；入簿后要立刻读一次 */

static void track_add(uint64_t addr, const char *label, int type_idx, const char *value,
                      const char *expr = nullptr) {
    if (addr == 0) return;
    if (track_find(addr) >= 0) {
        logf("[地址簿] 0x%llx 已在簿中", static_cast<unsigned long long>(addr));
        return;
    }
    if (g_app.tracks.size() >= 64) {
        logf("[地址簿] 已满 64 条 —— 先删掉不再看的");
        return;
    }
    track_row_t t;
    t.addr = addr;
    char hex[32];
    snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(addr));
    t.addr_hex = hex;
    if (type_idx < 0 || type_idx > 5) type_idx = 2;
    t.type_idx = type_idx;
    snprintf(t.label, sizeof(t.label), "%s", (label && *label) ? label : "");
    /* 没给表达式就是绝对地址：落盘时也写绝对地址，语义与"从结果表加入"一致 */
    snprintf(t.expr, sizeof(t.expr), "%s", (expr && *expr) ? expr : hex);
    t.chained = !expr_is_plain_addr(t.expr);
    if (value) {
        snprintf(t.value, sizeof(t.value), "%s", value);
        snprintf(t.edit, sizeof(t.edit), "%s", value);
        t.ok = true;
    }
    g_app.tracks.push_back(t);
    track_save();
    logf("[地址簿] 加入 %s%s%s", t.addr_hex.c_str(), t.label[0] ? " · " : "", t.label);
    ui_publish("track_add");
}

/* 手动添加（CE 的 Add Address Manually，含 pointer path）：
 * 绝对地址只校验格式；链条目当场解析一次，解析不通就不入簿 —— 存一条永远
 * 读不出来的"僵尸地址"比拒绝更糟。入簿后立刻读一次值，值列不是空的。 */
static void track_add_expr(const char *expr_in, const char *label, int type_idx) {
    const std::string expr = str_trim(expr_in ? expr_in : "");
    if (expr.empty()) {
        logf("[地址簿] 表达式为空");
        return;
    }
    if (g_app.tracks.size() >= 64) {
        logf("[地址簿] 已满 64 条 —— 先删掉不再看的");
        return;
    }
    const bool plain = expr_is_plain_addr(expr);
    if (track_find_expr(expr) >= 0) {
        logf("[地址簿] 表达式已在簿中: %s", expr.c_str());
        return;
    }
    uint64_t addr = 0;
    if (plain) {
        if (!parse_addr_token(expr, &addr) || addr == 0) {
            logf("[地址簿] 地址无效: %s", expr.c_str());
            return;
        }
        if (track_find(addr) >= 0) {
            logf("[地址簿] 0x%llx 已在簿中", static_cast<unsigned long long>(addr));
            return;
        }
    } else {
        if (!g_app.sess || g_app.target_pid == 0) {
            logf("[地址簿] 链条目要先连接并 attach（模块基址与指针都要现场读）");
            return;
        }
        std::string err;
        if (!resolve_addr_expr(expr, &addr, &err)) {
            logf("[地址簿] 解析失败: %s", err.c_str());
            return;
        }
        if (track_find(addr) >= 0) {
            logf("[地址簿] 解析到 0x%llx，已在簿中", static_cast<unsigned long long>(addr));
            return;
        }
    }

    track_row_t t;
    t.addr = addr;
    char hex[32];
    snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(addr));
    t.addr_hex = hex;
    t.type_idx = (type_idx < 0 || type_idx > 5) ? 2 : type_idx;
    snprintf(t.label, sizeof(t.label), "%s", (label && *label) ? label : "");
    snprintf(t.expr, sizeof(t.expr), "%s", expr.c_str());
    t.chained = !plain;
    g_app.tracks.push_back(t);
    const int idx = static_cast<int>(g_app.tracks.size()) - 1;
    track_save();
    if (plain)
        logf("[地址簿] 加入 %s%s%s", t.addr_hex.c_str(), t.label[0] ? " · " : "", t.label);
    else
        logf("[地址簿] 加入链条目 %s → 0x%llx%s%s", t.expr, static_cast<unsigned long long>(addr),
             t.label[0] ? " · " : "", t.label);
    track_read_one(idx);
    ui_publish("track_add");
}

static void track_remove(int idx) {
    if (idx < 0 || idx >= static_cast<int>(g_app.tracks.size())) return;
    /* 删之前先解冻：簿里删掉却让它继续被冻着，是最容易"改了没效果"的坑 */
    if (g_app.tracks[idx].frozen) do_unfreeze(g_app.tracks[idx].addr);
    char hex[32];
    snprintf(hex, sizeof(hex), "%s", g_app.tracks[idx].addr_hex.c_str());
    g_app.tracks.erase(g_app.tracks.begin() + idx);
    track_save();
    logf("[地址簿] 移除 %s", hex);
}

/* 地址 → 结果页里的行：地址簿与结果表之间的那条线。
 * hits 只是分页拉下来的一页，所以这里只认当前页；找不到就明说"不在本页"，
 * 不要装作定位成功（用户会以为选中没生效）。 */
static void locate_in_results(uint64_t addr) {
    for (size_t i = 0; i < g_app.hits.size(); i++) {
        if (g_app.hits[i].addr != addr) continue;
        g_app.hit_sel = static_cast<int>(i);
        g_app.scroll_to_sel = true;
        logf("[定位] 0x%llx → 结果页第 %zu 行（offset=%lld）",
             static_cast<unsigned long long>(addr), i + 1,
             static_cast<long long>(g_app.page_offset));
        return;
    }
    logf("[定位] 0x%llx 不在当前结果页（offset=%lld，本页 %zu 条）—— 先翻页或重新拉取",
         static_cast<unsigned long long>(addr), static_cast<long long>(g_app.page_offset),
         g_app.hits.size());
}

/* 结果表 → 地址簿的批量入口：把当前页前 n 条一次装进簿子。
 * 为什么不复用 track_add：那条会每条都写一次文件 + 刷一行日志，装 64 条就是
 * 64 次落盘、64 行噪音。这里走同一套构造逻辑，最后统一 save、只打一行汇总。
 * 容量 64 是硬上限 —— 簿子是给人盯的，不是海量容器。 */
static void add_page_to_track(int n) {
    const int cap = 64;
    int space = cap - static_cast<int>(g_app.tracks.size());
    if (space <= 0) {
        logf("[地址簿] 已满 64 条 —— 先删掉不再看的");
        return;
    }
    if (n > space) n = space;
    if (n > static_cast<int>(g_app.hits.size())) n = static_cast<int>(g_app.hits.size());
    if (n <= 0) return;
    const int ty = (g_app.results_type >= 0) ? g_app.results_type : g_app.type_idx;
    int added = 0, dup = 0;
    for (int i = 0; i < n; i++) {
        const hit_row_t &h = g_app.hits[i];
        if (track_find(h.addr) >= 0) {
            dup++;
            continue;
        }
        track_row_t t;
        t.addr = h.addr;
        t.addr_hex = h.addr_hex;
        snprintf(t.expr, sizeof(t.expr), "%s", h.addr_hex.c_str());
        t.type_idx = ty;
        snprintf(t.value, sizeof(t.value), "%s", h.disp.c_str());
        snprintf(t.edit, sizeof(t.edit), "%s", h.disp.c_str());
        t.ok = !h.disp.empty();
        g_app.tracks.push_back(t);
        added++;
    }
    track_save();
    logf("[地址簿] 入簿 %d 条，跳过已在簿 %d 条（现 %zu/64）", added, dup, g_app.tracks.size());
    ui_publish("track_add");
}

/* 链条目每次刷新都要重算：模块基址每次启动都不同，缓存的绝对地址过一夜就是
 * 野指针。失败原因写进 t.err（给 tooltip），不要只写一行日志 —— 自动刷新时
 * 日志是刷屏的，值列上的 — 需要能自己解释清楚。 */
static bool track_resolve(track_row_t &t) {
    if (!t.chained) return true;
    if (!g_app.sess || g_app.target_pid == 0) {
        snprintf(t.err, sizeof(t.err), "%s", "未连接 / 未 attach，链无法解析");
        return false;
    }
    std::string err;
    uint64_t addr = 0;
    if (!resolve_addr_expr(t.expr, &addr, &err)) {
        snprintf(t.err, sizeof(t.err), "%s", err.c_str());
        return false;
    }
    t.addr = addr;
    char hex[32];
    snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(addr));
    t.addr_hex = hex;
    t.err[0] = '\0';
    return true;
}

/* 单行读值（同步）。地址簿条数在 64 以内，单次 wire 往返 ms 级，
 * 不值得为它引入一个 job —— 慢的是"全刷"，那也还是同步循环。 */
static bool track_read_one(int idx) {
    if (!g_app.sess || idx < 0 || idx >= static_cast<int>(g_app.tracks.size())) return false;
    track_row_t &t = g_app.tracks[idx];
    if (!track_resolve(t)) {
        t.ok = false;
        return false;
    }
    tool_result_t r = call_tool(g_app.sess.get(), "memko_read",
                                json_t{{"addr", t.addr_hex}, {"type", TYPE_NAMES[t.type_idx]}});
    if (!r.ok) {
        t.ok = false;
        snprintf(t.err, sizeof(t.err), "%s", err_text(r.err).c_str());
        return false;
    }
    const json_t v = r.data.contains("value") ? r.data["value"] : json_t(nullptr);
    char now[48];
    now[0] = '\0';
    t.hex[0] = '\0';
    const std::string vh = r.data.value("value_hex", std::string());
    /* qword 的 JSON value 被降成 double，超过 2^53 就不是原值（真机上 0x7e47...
     * 直接变成 1.516816e+19）。整型一律以 value_hex 为准，十进制只是给人看的。 */
    if (!vh.empty() && t.type_idx <= 3) {
        snprintf(t.hex, sizeof(t.hex), "%s", vh.c_str());
        snprintf(now, sizeof(now), "%llu", strtoull(vh.c_str(), nullptr, 0));
    } else if (v.is_number_unsigned()) {
        snprintf(now, sizeof(now), "%llu", static_cast<unsigned long long>(v.get<uint64_t>()));
    } else if (v.is_number_integer()) {
        snprintf(now, sizeof(now), "%lld", static_cast<long long>(v.get<int64_t>()));
    } else if (v.is_number_float()) {
        snprintf(now, sizeof(now), "%.7g", v.get<double>());
    } else {
        snprintf(now, sizeof(now), "%s", v.is_null() ? "?" : v.dump().c_str());
    }
    t.changed = t.ok && strcmp(now, t.value) != 0; /* 首次读到值不算"变了" */
    snprintf(t.value, sizeof(t.value), "%s", now);
    /* 输入缓冲只在"用户没改过"时才跟着走：把 edit 当成可编辑的输入框，
     * 每次刷新都覆盖会让人打字打到一半被冲掉。 */
    if (!t.edit[0]) snprintf(t.edit, sizeof(t.edit), "%s", now);
    t.err[0] = '\0';
    t.ok = true;
    return true;
}

/* 自动刷新走分片。全量一轮的代价是「条数 ×（链长 + 1）」次**同步** wire 往返：
 * 64 条三级链 = 192 次，0.5 秒一次全甩在同一帧上，界面会一顿一顿，而且这些往返
 * 发生在 UI 线程里，没有任何东西能让它让路。分片把同样的请求摊到多帧：
 * 每批 8 条，64 条约 4 秒走完一轮，够"看着值在变"，单帧最多 8×(链长+1) 次往返。
 * 手动「刷新全部」仍是全量——那是用户显式点的，宁可等，也要一次看齐。 */
static size_t g_track_cursor = 0;

static void track_refresh_slice(size_t n) {
    const size_t total = g_app.tracks.size();
    if (total == 0) return;
    const size_t cnt = n < total ? n : total;
    for (size_t k = 0; k < cnt; k++)
        track_read_one(static_cast<int>((g_track_cursor + k) % total));
    g_track_cursor = (g_track_cursor + cnt) % total;
}

/* quiet = 自动刷新：0.5 秒一轮的日志会把有用信息顶没，失败原因留在 t.err 上 */
static void track_refresh_all(bool quiet = false) {
    if (!g_app.sess) {
        logf("[地址簿] 先连接");
        return;
    }
    if (g_app.target_pid == 0) {
        logf("[地址簿] 先 attach 进程");
        return;
    }
    int ok = 0, bad = 0;
    for (size_t i = 0; i < g_app.tracks.size(); i++) {
        if (track_read_one(static_cast<int>(i))) {
            ok++;
        } else {
            bad++;
            /* 只点名前三条：64 条全挂时（比如换了进程）重复 64 行没有信息量 */
            if (!quiet && bad <= 3)
                logf("[地址簿] %s%s%s 失败: %s", g_app.tracks[i].addr_hex.c_str(),
                     g_app.tracks[i].label[0] ? " · " : "", g_app.tracks[i].label,
                     g_app.tracks[i].err);
        }
    }
    if (!quiet)
        logf("[地址簿] 刷新 %d/%zu 条（失败 %d 条，值列显示 —）", ok, g_app.tracks.size(), bad);
}

static void track_toggle_freeze(int idx) {
    if (!g_app.sess || idx < 0 || idx >= static_cast<int>(g_app.tracks.size())) return;
    track_row_t &t = g_app.tracks[idx];
    if (t.frozen) {
        do_unfreeze(t.addr);
        t.frozen = false;
        return;
    }
    json_t args = {{"addr", t.addr_hex}, {"type", TYPE_NAMES[t.type_idx]}};
    /* memko_freeze 的 value 是必填（服务端 schema required: addr+value），
     * 而"锁住当前值"是地址簿里最常用的语义 —— 没填就现读一次再冻，
     * 不能把空值传下去让服务端报参数错。 */
    if (!t.edit[0] && !track_read_one(idx)) {
        logf("[地址簿] %s 冻结前读值失败（未 attach 或地址失效）", t.addr_hex.c_str());
        return;
    }
    if (!t.edit[0]) {
        logf("[地址簿] %s 读到的值不可用，冻结跳过", t.addr_hex.c_str());
        return;
    }
    args["value"] = std::string(t.edit);
    tool_result_t r = call_tool(g_app.sess.get(), "memko_freeze", args);
    if (!r.ok) {
        logf("[地址簿] 冻结 %s 失败: %s", t.addr_hex.c_str(), r.err.c_str());
        return;
    }
    t.frozen = true;
    logf("[地址簿] 冻结 %s%s%s = %s", t.addr_hex.c_str(), t.label[0] ? " · " : "", t.label, t.edit);
}

static void track_write(int idx) {
    if (!g_app.sess || idx < 0 || idx >= static_cast<int>(g_app.tracks.size())) return;
    track_row_t &t = g_app.tracks[idx];
    if (!t.edit[0]) {
        logf("[地址簿] 写入值不能为空");
        return;
    }
    tool_result_t r = call_tool(
        g_app.sess.get(), "memko_write",
        json_t{{"addr", t.addr_hex}, {"type", TYPE_NAMES[t.type_idx]}, {"value", t.edit}});
    if (!r.ok) {
        logf("[地址簿] 写 %s 失败: %s", t.addr_hex.c_str(), r.err.c_str());
        return;
    }
    logf("[地址簿] %s <- %s（%d 字节）", t.addr_hex.c_str(), t.edit, r.data.value("bytes", 0));
    track_read_one(idx); /* 写完立刻读回，值列与设备端对齐 */
}

static void track_unfreeze_all() {
    int n = 0;
    for (size_t i = 0; i < g_app.tracks.size(); i++) {
        if (!g_app.tracks[i].frozen) continue;
        do_unfreeze(g_app.tracks[i].addr);
        g_app.tracks[i].frozen = false;
        n++;
    }
    logf("[地址簿] 已解冻 %d 条", n);
}

// ===========================================================================
// 内存查看（F5）
// ===========================================================================
/* memko_view_memory 一次就能把 addr 起的 N 个元素按类型解析好，还替我们算好
 * pointer 的映射标注（设备端用一次 process_maps）。所以这一版不自己拼字节：
 * 只做"看一段 + 跟随指针"，hex dump 与反汇编留给以后。
 * 元素个数上限 512 是设备端硬顶（schema 同值），这里也夹住，避免请求被拒。 */
static const char *VIEW_ETYPES[] = {"int32", "float32", "pointer"};

static void do_view() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[内存] 先连接并 attach 进程");
        return;
    }
    if (!g_app.view_addr[0]) {
        logf("[内存] 先在地址框里填 0x...");
        return;
    }
    int rng = g_app.view_range;
    if (rng < 1) rng = 1;
    if (rng > 512) rng = 512;
    g_app.view_range = rng;
    tool_result_t r = call_tool(g_app.sess.get(), "memko_view_memory",
                                json_t{{"addr", std::string(g_app.view_addr)},
                                       {"range", rng},
                                       {"element_type", VIEW_ETYPES[g_app.view_etype]}});
    g_app.view_els.clear();
    g_app.view_err.clear();
    if (!r.ok) {
        g_app.view_err = r.err;
        logf("[内存] %s 读取失败: %s", g_app.view_addr, r.err.c_str());
        return;
    }
    g_app.view_base_mapped = r.data.value("base_mapped", false);
    if (r.data.contains("error") && r.data["error"].is_string())
        g_app.view_err = r.data["error"].get<std::string>();
    if (!r.data.contains("elements") || !r.data["elements"].is_array()) return;
    for (const auto &it : r.data["elements"]) {
        view_el_t e;
        e.addr_hex = it.value("addr", std::string("0"));
        e.addr = strtoull(e.addr_hex.c_str(), nullptr, 0);
        e.hex = it.value("hex", std::string());
        if (it.contains("pointer") && it["pointer"].is_string()) {
            /* pointer：设备端给的就是 0x%016llx 格式化好的串，别再 snprintf 一次 */
            e.val = it["pointer"].get<std::string>();
            e.ptr = strtoull(e.val.c_str(), nullptr, 0);
            e.mapped = it.value("mapped", false);
            e.region = it.value("region", std::string());
            e.perms = it.value("region_perms", std::string());
        } else if (it.contains("value") && it["value"].is_number()) {
            char buf[48];
            if (g_app.view_etype == 1)
                snprintf(buf, sizeof(buf), "%.7g", it["value"].get<double>());
            else
                snprintf(buf, sizeof(buf), "%lld",
                         static_cast<long long>(it["value"].get<double>()));
            e.val = buf;
        }
        g_app.view_els.push_back(e);
    }
    logf("[内存] %s · %s × %d → %zu 个元素%s", g_app.view_addr, VIEW_ETYPES[g_app.view_etype], rng,
         g_app.view_els.size(), g_app.view_base_mapped ? "" : "（基址未映射）");
}

/* 自动跟随：每 1 秒重读一次同一段（看指针/计数在变）。只在窗口开着时跑。 */
static void view_maybe_auto_refresh() {
    if (!g_app.view_auto || !g_app.show_view || !g_app.sess) return;
    if (g_app.view_els.empty() || g_app.target_pid == 0) return;
    if (g_runner.busy()) return;
    const double now = ImGui::GetTime();
    if (now - g_app.view_t < 1.0) return;
    g_app.view_t = now;
    do_view();
}

/* 自动刷新：只在窗口开着、连着、没有长任务在跑时，每 500ms 刷一批。
 * 放在这里而不是 draw 里，是为了让"什么时候不发请求"只有一处判断。 */
static void track_maybe_auto_refresh() {
    if (!g_app.track_auto || !g_app.show_track || !g_app.sess) return;
    if (g_app.tracks.empty() || g_app.target_pid == 0) return;
    if (g_runner.busy()) return;
    const double now = ImGui::GetTime();
    if (now - g_app.t_track < 0.5) return;
    g_app.t_track = now;
    track_refresh_slice(8);
}

/* 结果页自动刷新：CE 看"值在变"就是靠反复读。1 秒一次整页现场读，
 * 页大时是每秒 N 次 memcpy，所以默认关、由用户勾选；跑长任务时让路（
 * 搜索一旦开始，结果集马上换，这时读到的旧页没有意义）。 */
static void results_maybe_auto_refresh() {
    if (!g_app.auto_results || !g_app.sess || g_app.target_pid == 0) return;
    if (g_app.hits.empty() || g_runner.busy()) return;
    const double now = ImGui::GetTime();
    if (now - g_app.t_results < 1.0) return;
    g_app.t_results = now;
    refresh_results(g_app.page_limit, /*quiet=*/true);
}

/* 批量冻结 / 批量写入的共享 job。
 *
 * 两条执行路径：
 *   1. bulk=true  —— 一次 call_tool 走设备端 offset+limit（memko_freeze_results /
 *      memko_set_results all=true），N 条只一次 wire 往返。
 *   2. bulk=false —— 逐条 call_tool（旧路径）。**必须保留**：offset 只有在
 *      "本地这一页确实对应设备结果集同一段"时才可信，外部客户端改了结果集、
 *      或页起点对不上时只能逐条（地址来自本地 hits，不依赖设备端下标）。
 *
 * 地址与值都在投递时快照：worker 绝不读 g_app（纪律同其它 post_*）。 */
struct batch_job_t {
    std::vector<uint64_t> addrs;
    char value[128] = "";
    int type_idx = 2;
    bool write = false; // true = memko_write / memko_set_results，false = memko_freeze /
                        // memko_freeze_results
    int ok = 0;
    int short_n = 0; // 只读页 short write 计数（仅 write 用）
    // ---- 设备端批量路径 ----
    bool bulk = false;
    int64_t offset = 0;      // 结果集起点（= 页面 offset）
    int limit = 0;           // 本次处理条数（从 offset 起算）
    int skipped = 0;         // 设备端回报的失败/跳过条数
    int truncated = 0;       // 冻结表容量不足，未处理的条数
    std::string err;         // 批量调用整体失败原因（不发逐条回退）
    bool fell_back = false;  // 页起点核对失败 → 本次退回逐条
    std::vector<int> failed; // 失败条目在本 job 内的下标（用于把地址列出来）
};

static void exec_batch_per_item(gg::session_t *sess, batch_job_t *j) {
    for (size_t i = 0; i < j->addrs.size(); i++) {
        char a[32];
        snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(j->addrs[i]));
        tool_result_t r =
            call_tool(sess, j->write ? "memko_write" : "memko_freeze",
                      json_t{{"addr", a}, {"type", TYPE_NAMES[j->type_idx]}, {"value", j->value}});
        if (r.ok)
            j->ok++;
        else {
            if (j->write && r.err.find("short write") != std::string::npos) j->short_n++;
            j->failed.push_back(static_cast<int>(i));
        }
    }
}

/* 批量成功但回报了 skipped：对同一批地址再逐条跑一遍，只为了把**哪几条**失败
 * 指出来（计数看不出地址）。这一遍对写/冻结都是幂等的（同一个值再写一次），
 * 不会改变最终结果；只在设备已确认地址窗口的前提下执行。 */
static void probe_batch_failures(gg::session_t *sess, batch_job_t *j) {
    for (size_t i = 0; i < j->addrs.size(); i++) {
        char a[32];
        snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(j->addrs[i]));
        tool_result_t r =
            call_tool(sess, j->write ? "memko_write" : "memko_freeze",
                      json_t{{"addr", a}, {"type", TYPE_NAMES[j->type_idx]}, {"value", j->value}});
        if (!r.ok) {
            if (j->write && r.err.find("short write") != std::string::npos) j->short_n++;
            j->failed.push_back(static_cast<int>(i));
        }
    }
}

/* 批量前的一次核对：设备结果集第 offset 条的地址必须就是本地这一页的首条。
 * 只比总数不够 —— 外部客户端"换一次搜索"可以做到条数相同而内容全变，
 * 此时按设备下标批量写/冻就会打到界面上没显示的地址上。 */
static bool bulk_window_matches(gg::session_t *sess, const batch_job_t *j) {
    if (j->addrs.empty()) return false;
    tool_result_t r =
        call_tool(sess, "memko_get_results", json_t{{"offset", j->offset}, {"limit", 1}});
    if (!r.ok || !r.data.contains("results") || !r.data["results"].is_array() ||
        r.data["results"].empty())
        return false;
    const std::string a = r.data["results"][0].value("addr", std::string());
    return strtoull(a.c_str(), nullptr, 0) == j->addrs[0];
}

static void exec_batch(gg::session_t *sess, batch_job_t *j) {
    /* 页起点对不上就退回逐条：逐条打的是"界面上这一页的地址"，
     * 这才是用户实际想操作的目标；设备端下标只在这个前提下才等价。 */
    if (j->bulk && !bulk_window_matches(sess, j)) {
        j->bulk = false;
        j->fell_back = true;
    }
    if (!j->bulk) {
        exec_batch_per_item(sess, j);
        return;
    }
    tool_result_t r = j->write ? call_tool(sess, "memko_set_results",
                                           json_t{{"all", true},
                                                  {"value", j->value},
                                                  {"offset", j->offset},
                                                  {"limit", j->limit},
                                                  {"type", TYPE_NAMES[j->type_idx]}})
                               : call_tool(sess, "memko_freeze_results",
                                           json_t{{"value", j->value},
                                                  {"offset", j->offset},
                                                  {"limit", j->limit},
                                                  {"type", TYPE_NAMES[j->type_idx]}});
    if (!r.ok) {
        j->err = r.err;
        return;
    }
    j->ok = j->write ? r.data.value("written", 0) : r.data.value("frozen_new", 0);
    j->skipped = r.data.value("skipped", 0);
    j->truncated = r.data.value("truncated", 0);
    if (j->skipped > 0) probe_batch_failures(sess, j);
}

/* 把失败的条目地址列出来（最多 20 个，其余用 … 收尾）。
 * "只报总数"没法排查：404 条里失败的到底是哪几条，决定了要不要换类型/重搜。 */
static void log_batch_failures(const batch_job_t *j) {
    if (j->failed.empty()) return;
    std::string s;
    char buf[32];
    const size_t MAX_LIST = 20;
    for (size_t k = 0; k < j->failed.size() && k < MAX_LIST; k++) {
        snprintf(buf, sizeof(buf), " 0x%llx",
                 static_cast<unsigned long long>(j->addrs[static_cast<size_t>(j->failed[k])]));
        s += buf;
    }
    if (j->failed.size() > MAX_LIST) s += " …";
    logf("[批量%s] 失败 %zu 条：%s", j->write ? "写" : "冻结", j->failed.size(), s.c_str());
}

/* offset 路径只有在"页起点可信"时才能用：
 *   - 结果总数没有被外部改动（total_seen 是最后一次本地刷新/跟随轮询的基准）；
 *   - 本地这一页的条数正好等于设备端 [offset, offset+n) 应有的条数。
 * 任一条不成立就退回逐条路径 —— 拿本地地址逐条操作，不依赖设备端下标。 */
static bool batch_offset_trusted(int n) {
    if (n <= 0 || g_app.hit_total <= 0 || g_app.page_offset < 0) return false;
    if (g_app.total_seen != g_app.hit_total) return false;
    const int64_t expect = g_app.hit_total - g_app.page_offset;
    return expect == static_cast<int64_t>(g_app.hits.size()) && expect >= static_cast<int64_t>(n);
}

static void apply_batch(batch_job_t *j) {
    const int n = static_cast<int>(j->addrs.size());
    const char *what = j->write ? "写" : "冻结";
    if (!j->err.empty()) {
        /* 整体失败（如 offset 越界 = 结果集已缩短）：不回退逐条 —— 本地地址对应
         * 的页可能已经变了，按旧地址写比报错危险得多。 */
        logf("[批量%s] 失败：%s（结果集可能已被外部改动，先刷新结果页再试）", what, j->err.c_str());
        return;
    }
    if (j->bulk) {
        logf("[批量%s] 第 %lld-%lld 条：成功 %d/%d（值=%s）%s", what,
             static_cast<long long>(j->offset) + 1, static_cast<long long>(j->offset) + n, j->ok, n,
             j->value, j->write && j->short_n ? "（有只读页 short write，属正常）" : "");
    } else {
        std::string note;
        if (j->fell_back) note += "（页起点与设备结果集不一致，已逐条处理）";
        if (j->write && j->short_n) note += "（有只读页 short write，属正常）";
        logf("[批量%s] %d/%d 成功（值=%s）%s", what, j->ok, n, j->value, note.c_str());
    }
    if (j->truncated > 0) {
        /* 冻结表上限 256：尾部这些条确实没冻上，必须点名（否则以为全冻住了） */
        const size_t from = static_cast<size_t>(n) - static_cast<size_t>(j->truncated);
        std::string s;
        char buf[32];
        for (size_t k = from; k < static_cast<size_t>(n) && k < from + 10; k++) {
            snprintf(buf, sizeof(buf), " 0x%llx", static_cast<unsigned long long>(j->addrs[k]));
            s += buf;
        }
        if (static_cast<size_t>(j->truncated) > 10) s += " …";
        logf("[批量冻结] 冻结表已满（上限 256），%d 条未冻结：%s", j->truncated, s.c_str());
    }
    log_batch_failures(j);
    if (!j->write) return;
    refresh_results(g_app.page_limit);
    ui_publish("write_all");
}

/* 当前页前 N 条地址 + 值/类型快照。cap<=0 表示除 freeze_limit 外不额外设上限
 * （冻结没有 500 硬顶，写入有 —— 与异步化之前一致）。 */
static std::shared_ptr<batch_job_t> make_batch_job(bool write, int cap) {
    auto j = std::make_shared<batch_job_t>();
    int n = static_cast<int>(g_app.hits.size());
    if (n > g_app.freeze_limit) n = g_app.freeze_limit;
    if (cap > 0 && n > cap) n = cap;
    j->addrs.reserve(n);
    for (int i = 0; i < n; i++) j->addrs.push_back(g_app.hits[i].addr);
    snprintf(j->value, sizeof(j->value), "%s", g_app.write_input);
    j->type_idx = g_app.type_idx;
    j->write = write;
    j->bulk = batch_offset_trusted(n);
    j->offset = g_app.page_offset;
    j->limit = n;
    return j;
}

static void run_batch_now(const std::shared_ptr<batch_job_t> &j) {
    exec_batch(g_app.sess.get(), j.get());
    apply_batch(j.get());
}

static void post_batch(const std::shared_ptr<batch_job_t> &j, const char *label) {
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(label, [sess, j] { exec_batch(sess, j.get()); }, [j] { apply_batch(j.get()); });
}

// 批量冻结：搜索结果往往是"同一个值的多个副本"，真正要冻的是全部。
// 逐个 freeze（驱动侧一条命令一次），带上限防止误点把设备冻死。
// do_* 是同步入口（CLI --write-all / AI 指令用），post_* 是界面按钮用的。
static void do_freeze_all() {
    if (!g_app.sess || g_app.hits.empty()) {
        logf("[批量冻结] 没有结果");
        return;
    }
    if (!g_app.write_input[0]) {
        logf("[批量冻结] 先在\"写入值\"里填目标值");
        return;
    }
    run_batch_now(make_batch_job(false, 0));
}
static void post_freeze_all() {
    if (!g_app.sess || g_app.hits.empty()) {
        logf("[批量冻结] 没有结果");
        return;
    }
    if (!g_app.write_input[0]) {
        logf("[批量冻结] 先在\"写入值\"里填目标值");
        return;
    }
    post_batch(make_batch_job(false, 0), "批量冻结");
}

// 导出结果：搜到地址之后通常要拿去别处用（脚本、CE、自己的分析工具）。
// 两种格式：
//   csv —— 地址,值,hex（带表头，Excel 直接开）
//   纯地址 —— 每行一个 0x...（喂给批量读/批量写脚本最方便）
static void do_export(bool csv) {
    if (g_app.hits.empty()) {
        logf("[导出] 没有结果");
        return;
    }
    const char *path = csv ? "gg-results.csv" : "gg-results.txt";
    FILE *f = fopen(path, "w");
    if (!f) {
        logf("[导出] 打不开 %s", path);
        return;
    }
    if (csv) fprintf(f, "addr,value,value_hex\n");
    for (const auto &h : g_app.hits)
        fprintf(f, csv ? "0x%llx,%s,%s\n" : "0x%llx\n", static_cast<unsigned long long>(h.addr),
                h.value.c_str(), h.value_hex.c_str());
    fclose(f);
    logf("[导出] %zu 条 -> %s", g_app.hits.size(), path);
}

// 复制全部地址到剪贴板（imgui 的 backend 已接管剪贴板，跨进程可用）
static void do_copy_addrs() {
    if (g_app.hits.empty()) {
        logf("[复制] 没有结果");
        return;
    }
    std::string out;
    out.reserve(g_app.hits.size() * 14);
    char buf[32];
    for (const auto &h : g_app.hits) {
        snprintf(buf, sizeof(buf), "0x%llx\n", static_cast<unsigned long long>(h.addr));
        out += buf;
    }
    ImGui::SetClipboardText(out.c_str());
    logf("[复制] %zu 个地址已进剪贴板", g_app.hits.size());
}

// 批量写入：把**当前页**前 N 条改成同一个值。
//
// 比批量冻结更危险：冻结还能解冻，值写错了不可逆（尤其对运行中的进程）。
// 所以做了三层限制：
//   1. 只作用于当前页已加载的 hits，不是全部结果
//   2. 上限 min(页内条数, freeze_limit, 500) —— 500 是硬顶，防手滑拖到 5000
//   3. UI 侧强制二次确认（红色按钮，3 秒不点自动取消）
// 写完后自动 refresh_results，能直接看到值变没变。
static void do_write_all() {
    if (!g_app.sess || g_app.hits.empty()) {
        logf("[批量写] 没有结果");
        return;
    }
    if (!value_syntax_ok(g_app.write_input, g_app.type_idx)) {
        logf("[批量写] 值非法或为空: \"%s\"", g_app.write_input);
        return;
    }
    run_batch_now(make_batch_job(true, 500));
}
static void post_write_all() {
    if (!g_app.sess || g_app.hits.empty()) {
        logf("[批量写] 没有结果");
        return;
    }
    if (!value_syntax_ok(g_app.write_input, g_app.type_idx)) {
        logf("[批量写] 值非法或为空: \"%s\"", g_app.write_input);
        return;
    }
    post_batch(make_batch_job(true, 500), "批量写入");
}

// ===========================================================================
// 模块与指针分析
//
// 这两块原本只能通过 MCP 工具做（要拼 JSON 看返回），但"搜到值 -> 找谁指向它
// -> 追到模块基址"是最高频的一条链，放在 UI 里能省掉大量手工。
// 做成独立窗口而不是塞进主布局：主布局已经排满，这两个面板也是"需要时才开"。
// ===========================================================================
namespace {

struct modules_job_t {
    tool_result_t tr;
};
static void exec_refresh_modules(gg::session_t *sess, modules_job_t *j) {
    j->tr = call_tool(sess, "memko_module_list", json_t::object());
}
static void apply_refresh_modules(modules_job_t *j) {
    if (!j->tr.ok) {
        logf("[模块] 失败: %s", j->tr.err.c_str());
        return;
    }
    /* 解析规则只有一份（take_modules_json）：地址簿的链条目也会走同步拉取，
     * 两处各写一遍迟早对不上。 */
    take_modules_json(j->tr.data);
    g_app.module_sel = -1;
    logf("[模块] %zu 个", g_app.modules.size());
}
/* 模块列表只走异步：它的两个入口（F2 刷新按钮 / dirty 自动拉）都在绘制
 * 路径里，同步版没有调用者。 */
static void post_refresh_modules() {
    if (!g_app.sess || !g_app.target_pid) {
        logf("[模块] 先 attach 进程");
        return;
    }
    auto j = std::make_shared<modules_job_t>();
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "模块列表", [sess, j] { exec_refresh_modules(sess, j.get()); },
        [j] { apply_refresh_modules(j.get()); });
}

/* 追加一行分析结果。只留最近 400 行：指针扫描一次能出几千条，
 * 全存着会一直涨，而人真正会看完的不会超过一屏。 */
static void push_analysis(const std::string &line) {
    g_app.analysis_out.push_back(line);
    if (g_app.analysis_out.size() > 400)
        g_app.analysis_out.erase(g_app.analysis_out.begin(), g_app.analysis_out.begin() + 100);
}

/* 指针三件套共享 job：addr 快照（worker 期间用户可能在编辑地址框）。 */
struct ptr_job_t {
    tool_result_t tr;
    char addr[64] = "";
    int depth = 8;
};

static void exec_resolve_symbol(gg::session_t *sess, ptr_job_t *j) {
    j->tr = call_tool(sess, "memko_resolve_symbol", json_t{{"addr", j->addr}});
}
static void apply_resolve_symbol(ptr_job_t *j) {
    if (!j->tr.ok) {
        logf("[解析] 失败: %s", j->tr.err.c_str());
        return;
    }
    g_app.analysis_out.clear();
    const auto &d = j->tr.data;
    const bool mapped = d.value("mapped", false);
    const std::string mod_raw = d.value("module", std::string());
    const std::string mod =
        !mapped ? "（该地址未映射）" : (mod_raw.empty() ? "（不在任何模块内，匿名映射）" : mod_raw);
    const std::string off = d.value("module_offset", std::string(""));
    const std::string off_s = off.empty() ? "-" : off;
    const std::string mb = d.value("module_base", std::string("?"));
    const std::string sym = d.value("symbol", std::string(""));
    char line[512];
    snprintf(
        line, sizeof(line), "%s\n  模块: %s (base %s)  偏移: %s\n  权限: %s\n  区域: %s%s%s",
        j->addr, mod.c_str(), mb.c_str(), off_s.c_str(), d.value("perms", std::string("?")).c_str(),
        d.value("region", std::string("?")).c_str(), sym.empty() ? "" : "\n  符号: ", sym.c_str());
    push_analysis(line);
    logf("[解析] %s -> %s%s%s", j->addr, mod.c_str(), off.empty() ? "" : " +", off.c_str());
}
static void do_resolve_symbol() {
    if (!g_app.sess) return;
    if (!g_app.ptr_addr[0]) {
        logf("[解析] 先填地址");
        return;
    }
    ptr_job_t j;
    snprintf(j.addr, sizeof(j.addr), "%s", g_app.ptr_addr);
    exec_resolve_symbol(g_app.sess.get(), &j);
    apply_resolve_symbol(&j);
}
static void post_resolve_symbol() {
    if (!g_app.sess) return;
    if (!g_app.ptr_addr[0]) {
        logf("[解析] 先填地址");
        return;
    }
    auto j = std::make_shared<ptr_job_t>();
    snprintf(j->addr, sizeof(j->addr), "%s", g_app.ptr_addr);
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "解析符号", [sess, j] { exec_resolve_symbol(sess, j.get()); },
        [j] { apply_resolve_symbol(j.get()); });
}

static void exec_pointer_chain(gg::session_t *sess, ptr_job_t *j) {
    j->tr =
        call_tool(sess, "memko_pointer_chain", json_t{{"addr", j->addr}, {"max_depth", j->depth}});
}
static void apply_pointer_chain(ptr_job_t *j) {
    if (!j->tr.ok) {
        logf("[指针链] 失败: %s", j->tr.err.c_str());
        return;
    }
    g_app.analysis_out.clear();
    const auto &d = j->tr.data;
    if (d.contains("levels") && d["levels"].is_array()) {
        for (const auto &lv : d["levels"]) {
            char line[512];
            /* mapped 说的是【解引用出来的指针指向哪里】，不是这一级的地址本身。
             * 之前写成 "(未映射) <addr>" 会让人以为起点没映射 —— 现场就误解过一次：
             * 0x2d54fc8 存的值是 100，解引用到 0x64，当然不在映射里，链正常结束。 */
            const std::string mo = lv.value("module_offset", std::string());
            const bool mapped = lv.value("mapped", false);
            std::string tail;
            if (!mapped) {
                tail = "  -> 目标未映射（该处存的不是指针，链到此为止）";
            } else {
                const std::string mod = lv.value("module", std::string());
                if (!mod.empty())
                    tail = "  -> " + mod + (mo.empty() ? "" : (" +" + mo));
                else
                    tail = "  -> " + lv.value("region", std::string("(anonymous)"));
            }
            if (lv.value("at_base", false)) tail += "   <- 区域起点（可能是基址）";
            snprintf(line, sizeof(line), "[%d] %s  ptr=%s%s", lv.value("depth", 0),
                     lv.value("addr", std::string("?")).c_str(),
                     lv.value("pointer", std::string("?")).c_str(), tail.c_str());
            push_analysis(line);
        }
    }
    /* 停止原因是新手最容易误解的地方：
     *   unmapped     —— 这一级读到的值不是指针（最常见，不是错误）
     *   null_pointer —— 读到 0
     *   read_failed  —— 该地址读不出来
     *   cycle        —— 指针自指
     *   max_depth    —— 到达深度上限，链可能还有后续
     * 只写英文原词会被当成失败，所以附一句中文。 */
    const std::string stop = d.value("stopped", std::string("?"));
    const char *stop_zh = stop == "unmapped"       ? "该处存的不是指针（正常结束，不是错误）"
                          : stop == "null_pointer" ? "读到空指针"
                          : stop == "read_failed"  ? "该地址读不出 8 字节（可能已释放/无权限）"
                          : stop == "cycle"        ? "指针自指，已断开"
                          : stop == "max_depth"    ? "到达深度上限，链可能还没走完（调大深度再试）"
                          : stop == "ok"           ? "正常走完"
                                                   : "未知";
    logf("[指针链] %s 深度 %d，结束: %s（%s）", j->addr, j->depth, stop.c_str(), stop_zh);
}
static void do_pointer_chain() {
    if (!g_app.sess) return;
    if (!g_app.ptr_addr[0]) {
        logf("[指针链] 先填地址");
        return;
    }
    ptr_job_t j;
    snprintf(j.addr, sizeof(j.addr), "%s", g_app.ptr_addr);
    j.depth = g_app.ptr_depth;
    if (j.depth < 1) j.depth = 1;
    if (j.depth > 32) j.depth = 32;
    exec_pointer_chain(g_app.sess.get(), &j);
    apply_pointer_chain(&j);
}
static void post_pointer_chain() {
    if (!g_app.sess) return;
    if (!g_app.ptr_addr[0]) {
        logf("[指针链] 先填地址");
        return;
    }
    auto j = std::make_shared<ptr_job_t>();
    snprintf(j->addr, sizeof(j->addr), "%s", g_app.ptr_addr);
    j->depth = g_app.ptr_depth;
    if (j->depth < 1) j->depth = 1;
    if (j->depth > 32) j->depth = 32;
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "追踪指针链", [sess, j] { exec_pointer_chain(sess, j.get()); },
        [j] { apply_pointer_chain(j.get()); });
}

/* 指针扫描：在可写区找"值等于当前某条结果地址"的指针。依赖搜索结果，
 * 没结果时直接提示 —— 静默返回空数组会让人以为"没有指针指向"。
 * 全内存扫描，是三件套里最慢的，异步收益最大。 */
static void exec_pointer_scan(gg::session_t *sess, ptr_job_t *j) {
    j->tr = call_tool(sess, "memko_pointer_scan", json_t{{"type", "qword"}, {"cap", 5000}});
}
static void apply_pointer_scan(ptr_job_t *j) {
    if (!j->tr.ok) {
        logf("[指针扫描] 失败: %s", j->tr.err.c_str());
        return;
    }
    g_app.analysis_out.clear();
    /* 字段名以 agentd/main.c::h_pointer_scan 为准：
     *   {hits: [{container, target, ptype}]}
     * container = 存指针的地址，target = 它指向的目标（当前结果集里的某个地址）。
     * 之前这里猜成 pointers/results，是错的 —— 猜字段名不如看实现。 */
    json_t arr = j->tr.data.contains("hits") ? j->tr.data["hits"] : json_t::array();
    int n = 0;
    if (arr.is_array()) {
        for (const auto &p : arr) {
            char line[256];
            snprintf(line, sizeof(line), "%s   ->   %s",
                     p.value("container", std::string("?")).c_str(),
                     p.value("target", std::string("?")).c_str());
            push_analysis(line);
            if (++n >= 200) {
                push_analysis("...（只显示前 200 条；cap 默认 5000）");
                break;
            }
        }
    }
    logf("[指针扫描] %d 个容器指向当前结果集；首个容器已填进地址框，可直接追链", n);
    /* 顺手把第一个容器填进地址框：扫描的目的就是要追它，省一次手抄 */
    if (n > 0 && arr[0].is_object()) {
        snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "%s",
                 arr[0].value("container", std::string("")).c_str());
    }
}
static void do_pointer_scan() {
    if (!g_app.sess) return;
    if (g_app.hit_total <= 0) {
        logf("[指针扫描] 先搜出结果再扫（扫的是当前结果集的地址）");
        return;
    }
    ptr_job_t j;
    exec_pointer_scan(g_app.sess.get(), &j);
    apply_pointer_scan(&j);
}
static void post_pointer_scan() {
    if (!g_app.sess) return;
    if (g_app.hit_total <= 0) {
        logf("[指针扫描] 先搜出结果再扫（扫的是当前结果集的地址）");
        return;
    }
    auto j = std::make_shared<ptr_job_t>();
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "指针扫描（全内存）", [sess, j] { exec_pointer_scan(sess, j.get()); },
        [j] { apply_pointer_scan(j.get()); });
}

/* ---- pointer_path：从目标地址逐级回溯，直到落进模块段 ----
 * 单级 pointer_scan 只能回答"谁指向它"，可堆地址每次启动都变；只有把链拉到
 * 模块锚点（基址稳定）才值得存。每级一次全内存扫描，2 级就可能十几秒 —— 必须
 * 异步。结果留成结构化行，而不是一段文本：下一步就是「一键存成地址簿的链条目」，
 * 手抄 6 级偏移不是人干的事。 */
struct pp_job_t {
    tool_result_t tr;
    char addr[64] = "";
    char module[64] = "";
    char type[8] = "qword";
    int depth = 2;
    int lookback = 0x1000;
    bool autosave = false; /* 从结果表发起：完成后自动挑一条链入簿 */
};

static void snapshot_pp(pp_job_t *j) {
    snprintf(j->addr, sizeof(j->addr), "%s", g_app.ptr_addr);
    snprintf(j->module, sizeof(j->module), "%s", g_app.pp_module);
    snprintf(j->type, sizeof(j->type), "%s", g_app.pp_type_idx == 0 ? "qword" : "dword");
    j->depth = g_app.pp_depth < 1 ? 1 : (g_app.pp_depth > 6 ? 6 : g_app.pp_depth);
    int lb = g_app.pp_lookback;
    if (lb < 0) lb = 0;
    if (lb > 0x10000) lb = 0x10000;
    j->lookback = lb;
}

static void exec_pointer_path(gg::session_t *sess, pp_job_t *j) {
    json_t a{{"addr", j->addr},
             {"type", j->type},
             {"depth", j->depth},
             {"lookback", j->lookback},
             {"cap", 200}};
    if (j->module[0]) a["module"] = j->module;
    j->tr = call_tool(sess, "memko_pointer_path", a);
}

static std::string file_basename(const std::string &p) {
    const size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

static void pp_save_to_track(const ptr_path_row_t &c); /* 定义在下面（apply 要用） */

/* agentd 回的 offset 是 "+24"/"-32" 这种带符号十进制；nodes 的 addr/value 是十六进制。
 * 字段名以 agentd/cmd_analyze.c::h_pointer_path 为准：
 *   {chains:[{depth, module, anchor, module_offset, expr, nodes:[{addr,value,offset}]}], ...}
 *
 * 一个必须纠正的细节：agentd 的 module_offset 是"锚点 - 该映射段起点"，而锚点
 * 常常落在 .data/.bss —— 段起点比模块基址高出整个 LOAD 偏移，直接拿它拼
 * "模块+偏移"会整条链跑偏。所以这里用 anchor 减模块基址重算；模块列表拿不到时
 * 保留段内偏移并把 offset_exact 置 false（UI 标红、拒绝入簿），不静默存一条歪链。 */
static void apply_pointer_path(pp_job_t *j) {
    g_app.pp_chains.clear();
    if (!j->tr.ok) {
        logf("[路径] 失败: %s", j->tr.err.c_str());
        return;
    }
    const auto &d = j->tr.data;
    const bool have_mods = d.contains("chains") && d["chains"].is_array() && load_modules_sync();
    if (d.contains("chains") && d["chains"].is_array()) {
        for (const auto &c : d["chains"]) {
            ptr_path_row_t row;
            row.path = c.value("module", std::string());
            row.module = file_basename(row.path);
            row.anchor = strtoull(c.value("anchor", std::string("0")).c_str(), nullptr, 0);
            row.module_offset =
                strtoull(c.value("module_offset", std::string("0")).c_str(), nullptr, 0);
            row.offset_exact = false;
            if (have_mods && !row.module.empty()) {
                for (const auto &m : g_app.modules)
                    if (m.name == row.module && m.base && row.anchor >= m.base) {
                        row.module_offset = row.anchor - m.base;
                        row.offset_exact = true;
                        break;
                    }
            }
            row.depth = c.value("depth", 0);
            if (row.depth > 6) row.depth = 6;
            if (c.contains("nodes") && c["nodes"].is_array()) {
                int k = 0;
                for (const auto &nd : c["nodes"]) {
                    if (k >= 6) break;
                    row.offsets[k++] = static_cast<int64_t>(
                        strtoll(nd.value("offset", std::string("0")).c_str(), nullptr, 0));
                }
            }
            g_app.pp_chains.push_back(row);
        }
    }
    const std::string warn = d.value("warning", std::string());
    size_t approx = 0;
    for (const auto &c : g_app.pp_chains)
        if (!c.offset_exact) approx++;
    logf("[路径] %s 深度 %d → %zu 条链（锚点 %lld 个，lookback 0x%x）%s", j->addr, j->depth,
         g_app.pp_chains.size(), static_cast<long long>(d.value("anchors", 0)),
         static_cast<unsigned>(j->lookback), warn.empty() ? "" : "；结果被 cap 截断");
    if (approx)
        logf("[路径] %zu 条链拿不到模块基址（模块列表未就绪），这些只显示、不许入簿", approx);

    /* 从结果表发起的：自动把第一条"偏移相对模块基址"的链存进地址簿。
     * 只挑第一条 —— 一次回溯可能几十条，替用户猜第三条没有意义；不合意的
     * 可以去 F3 表里手动选。没有可用锚点时要说明，而不是静默什么都不做。 */
    if (j->autosave) {
        const ptr_path_row_t *pick = nullptr;
        for (const auto &c : g_app.pp_chains)
            if (!c.module.empty() && c.offset_exact) {
                pick = &c;
                break;
            }
        if (pick)
            pp_save_to_track(*pick);
        else
            logf("[路径] 没找到模块锚点（值可能只被堆/匿名段引用），只能在 F3 里看逐级结果");
    }
}

/* 把一条链拼成本项目地址簿的表达式：模块+段内偏移, off0, off1, ...
 * 与 resolve_addr_expr 的语义一一对应：base+off0 处读指针，逐级加偏移。 */
static std::string pp_expr(const ptr_path_row_t &c) {
    char buf[40];
    std::string s = c.module;
    snprintf(buf, sizeof(buf), "+0x%llx", static_cast<unsigned long long>(c.module_offset));
    s += buf;
    for (int k = 0; k < c.depth; k++) {
        if (c.offsets[k] >= 0)
            snprintf(buf, sizeof(buf), ", 0x%llx", static_cast<unsigned long long>(c.offsets[k]));
        else
            snprintf(buf, sizeof(buf), ", -0x%llx", static_cast<unsigned long long>(-c.offsets[k]));
        s += buf;
    }
    return s;
}

/* 存进地址簿：直接走 track_add_expr —— 它当场解析一遍，解析不通就不入簿，
 * 所以「存进去的链条目一定可读」。值类型沿用当前搜索类型（链指向的就是那个值）。 */
static void pp_save_to_track(const ptr_path_row_t &c) {
    if (c.module.empty()) {
        logf("[路径] 没有模块锚点（匿名段不能当链终点）");
        return;
    }
    if (!c.offset_exact) {
        logf("[路径] 这条链的偏移不是相对模块基址算的，存下去会跑偏（先开 F2 刷新模块列表再回溯）");
        return;
    }
    const std::string expr = pp_expr(c);
    /* 先解析出这条链指向的**值地址**，再看簿子里有没有它。注意不能用 c.anchor：
     * 锚点是模块里那个指针槽，不是链终点；地址簿里存的是终点。 */
    uint64_t resolved = 0;
    std::string err;
    if (!resolve_addr_expr(expr, &resolved, &err)) {
        logf("[路径] 链条目解析失败，不入簿: %s", err.c_str());
        return;
    }
    /* 这个地址已经在簿里（多半是"加入地址簿"时的绝对地址）：直接升级成链，
     * 而不是回一句"已在簿中"。同一个地址，链严格优于绝对地址 —— 重启后还活着。 */
    const int old = track_find(resolved);
    if (old >= 0) {
        track_row_t &t = g_app.tracks[static_cast<size_t>(old)];
        snprintf(t.expr, sizeof(t.expr), "%s", expr.c_str());
        t.chained = !expr_is_plain_addr(t.expr);
        t.err[0] = '\0';
        track_save();
        logf("[地址簿] %s 升级为链条目 %s", t.addr_hex.c_str(), expr.c_str());
        track_read_one(old);
        ui_publish("track_upgrade");
        return;
    }
    track_add_expr(expr.c_str(), "", g_app.type_idx);
}

/* 结果表右键「回溯并存为链条目」和 F3 的按钮共用同一条回溯路径，
 * 只是这里带了 autosave：完成时自动挑一条链入簿。 */
static void post_path_for_addr(uint64_t addr, bool autosave) {
    if (!g_app.sess || addr == 0) return;
    auto j = std::make_shared<pp_job_t>();
    snprintf(j->addr, sizeof(j->addr), "0x%llx", static_cast<unsigned long long>(addr));
    snprintf(j->module, sizeof(j->module), "%s", g_app.pp_module);
    snprintf(j->type, sizeof(j->type), "%s", g_app.pp_type_idx == 0 ? "qword" : "dword");
    j->depth = g_app.pp_depth < 1 ? 1 : (g_app.pp_depth > 6 ? 6 : g_app.pp_depth);
    j->lookback =
        g_app.pp_lookback < 0 ? 0 : (g_app.pp_lookback > 0x10000 ? 0x10000 : g_app.pp_lookback);
    j->autosave = autosave;
    gg::session_t *sess = g_app.sess.get();
    const std::string addr_s = j->addr;
    g_runner.post(
        "回溯并存为链条目 " + addr_s, [sess, j] { exec_pointer_path(sess, j.get()); },
        [j] { apply_pointer_path(j.get()); });
}

static void do_pointer_path() {
    if (!g_app.sess) return;
    if (!g_app.ptr_addr[0]) {
        logf("[路径] 先填地址");
        return;
    }
    pp_job_t j;
    snapshot_pp(&j);
    exec_pointer_path(g_app.sess.get(), &j);
    apply_pointer_path(&j);
}
static void post_pointer_path() {
    if (!g_app.sess) return;
    if (!g_app.ptr_addr[0]) {
        logf("[路径] 先填地址");
        return;
    }
    auto j = std::make_shared<pp_job_t>();
    snapshot_pp(j.get());
    gg::session_t *sess = g_app.sess.get();
    const std::string addr = j->addr;
    g_runner.post(
        "回溯指针路径 " + addr, [sess, j] { exec_pointer_path(sess, j.get()); },
        [j] { apply_pointer_path(j.get()); });
}

static void draw_modules_window() {
    if (!g_app.show_modules) return;
    ImGui::SetNextWindowSize(ImVec2(620, 440), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(360, 140), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("模块列表 (F2)", &g_app.show_modules)) {
        ImGui::End();
        return;
    }

    if (g_app.module_dirty && g_app.target_pid > 0 && g_app.connected) {
        g_app.module_dirty = false;
        post_refresh_modules();
    }
    if (ImGui::Button("刷新")) post_refresh_modules();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(180);
    ImGui::InputTextWithHint("##mf", "过滤（名字/路径）", g_app.module_filter,
                             sizeof(g_app.module_filter));
    ImGui::SameLine();
    ImGui::TextDisabled("共 %zu 个 · 双击行=填进指针地址框", g_app.modules.size());

    if (ImGui::BeginTable("mods", 3,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("基址", ImGuiTableColumnFlags_WidthFixed, 120);
        ImGui::TableSetupColumn("大小", ImGuiTableColumnFlags_WidthFixed, 90);
        ImGui::TableSetupColumn("模块 / 路径", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        const std::string flt = g_app.module_filter;
        for (int i = 0; i < static_cast<int>(g_app.modules.size()); i++) {
            const module_row_t &m = g_app.modules[i];
            if (!flt.empty() && m.name.find(flt) == std::string::npos &&
                m.path.find(flt) == std::string::npos)
                continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            char b[32];
            snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(m.base));
            ImGui::PushID(i);
            if (ImGui::Selectable(b, g_app.module_sel == i,
                                  ImGuiSelectableFlags_SpanAllColumns |
                                      ImGuiSelectableFlags_AllowDoubleClick)) {
                g_app.module_sel = i;
                if (ImGui::IsMouseDoubleClicked(0)) {
                    snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "0x%llx",
                             static_cast<unsigned long long>(m.base));
                    logf("[模块] 选中 %s base=0x%llx", m.name.c_str(),
                         static_cast<unsigned long long>(m.base));
                }
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextDisabled("%llu KB", static_cast<unsigned long long>(m.size / 1024));
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(m.name.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", m.path.c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

static void draw_pointer_window() {
    if (!g_app.show_pointer) return;
    ImGui::SetNextWindowSize(ImVec2(680, 460), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(420, 180), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("指针 / 符号 (F3)", &g_app.show_pointer)) {
        ImGui::End();
        return;
    }

    ImGui::SetNextItemWidth(200);
    ImGui::InputTextWithHint("##pa", "地址 0x...", g_app.ptr_addr, sizeof(g_app.ptr_addr));
    ImGui::SameLine();
    /* 一键取当前选中行 —— 最常见的一步：搜到值，想知道谁指向它 */
    ImGui::BeginDisabled(g_app.hit_sel < 0 || g_app.hit_sel >= static_cast<int>(g_app.hits.size()));
    if (ImGui::Button("取选中行")) {
        snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "0x%llx",
                 static_cast<unsigned long long>(g_app.hits[g_app.hit_sel].addr));
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    ImGui::DragInt("深度", &g_app.ptr_depth, 1.0f, 1, 32);

    /* 「回溯到模块」与上面的手动追链是两件事：那个从地址往下解引用，这个从地址
     * 往上找"谁指向它"，直到落进模块段。参数各管各的，不共用输入。 */
    ImGui::SetNextItemWidth(140);
    ImGui::InputTextWithHint("##ppm", "模块过滤（可空）", g_app.pp_module, sizeof(g_app.pp_module));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100);
    ImGui::DragInt("回溯级数", &g_app.pp_depth, 1.0f, 1, 6);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100);
    ImGui::DragInt("lookback", &g_app.pp_lookback, 16.0f, 0, 0x10000, "0x%x");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80);
    ImGui::Combo("##ppt", &g_app.pp_type_idx, "qword\0dword\0");

    ImGui::BeginDisabled(g_runner.busy());
    if (ImGui::Button("解析符号")) post_resolve_symbol();
    ImGui::SameLine();
    if (ImGui::Button("追踪指针链")) post_pointer_chain();
    ImGui::SameLine();
    ImGui::BeginDisabled(g_app.hit_total <= 0);
    if (ImGui::Button("扫描谁指向结果集")) post_pointer_scan();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("回溯到模块")) post_pointer_path();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("清空")) {
        g_app.analysis_out.clear();
        g_app.pp_chains.clear();
    }

    ImGui::TextDisabled("扫描依赖当前搜索结果（%lld 条），先搜再扫。"
                        "结果格式：容器地址 -> 它指向的结果地址。",
                        static_cast<long long>(g_app.hit_total));

    /* 回溯结果单独一屏：这是唯一能「存成长期可用条目」的产物，混在纯文本
     * 分析日志里就没法点。 */
    if (!g_app.pp_chains.empty()) {
        ImGui::Separator();
        ImGui::TextDisabled("%zu 条链落在模块段内 —— 「入簿」会当场解析，读不通不入簿",
                            g_app.pp_chains.size());
        if (ImGui::BeginTable("ppchain", 4,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                              ImVec2(0, 150))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("模块", ImGuiTableColumnFlags_WidthFixed, 150);
            ImGui::TableSetupColumn("段内偏移", ImGuiTableColumnFlags_WidthFixed, 110);
            ImGui::TableSetupColumn("级", ImGuiTableColumnFlags_WidthFixed, 36);
            ImGui::TableSetupColumn("表达式 / 入簿", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < g_app.pp_chains.size(); i++) {
                const ptr_path_row_t &c = g_app.pp_chains[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (!c.offset_exact)
                    ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.35f, 1.0f), "%s (段内偏移)",
                                       c.module.empty() ? "(无锚点)" : c.module.c_str());
                else
                    ImGui::TextUnformatted(c.module.empty() ? "(无锚点)" : c.module.c_str());
                if (ImGui::IsItemHovered()) {
                    if (!c.path.empty())
                        ImGui::SetTooltip("%s", c.path.c_str());
                    else if (!c.offset_exact)
                        ImGui::SetTooltip("拿不到模块基址，只能显示、不能入簿");
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("+0x%llx", static_cast<unsigned long long>(c.module_offset));
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%d", c.depth);
                ImGui::TableSetColumnIndex(3);
                const std::string expr = pp_expr(c);
                ImGui::TextUnformatted(expr.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", expr.c_str());
                ImGui::SameLine();
                ImGui::BeginDisabled(c.module.empty() || !c.offset_exact);
                if (ImGui::SmallButton("入簿")) pp_save_to_track(c);
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }
    ImGui::Separator();

    ImGui::BeginChild("anout", ImVec2(0, 0), ImGuiChildFlags_Borders);
    for (const auto &line : g_app.analysis_out) ImGui::TextUnformatted(line.c_str());
    ImGui::EndChild();
    ImGui::End();
}

} // namespace

// ===========================================================================
// 与 AI 的联动
//
// agentd 的 g_eng 是全局的，所以「我在这边搜」和「AI 在那边搜」用的是同一份
// 结果集。要补的只是"对方在干什么"，走 build/gg-shared/ 下的两个文件：
//
//   context.json  ← 我写（attach / 搜索 / 选中 / 每 400ms 心跳）
//   cmd.json      → 我读（AI 下发的动作，执行完删除并回 cmd_result.json）
// ===========================================================================
namespace {

static int type_from_name(const std::string &s) {
    for (int i = 0; i < static_cast<int>(sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0])); i++)
        if (s == TYPE_NAMES[i]) return i;
    return 2; // dword
}

static int region_from_name(const std::string &s) {
    for (int i = 0; i < static_cast<int>(sizeof(REGION_NAMES) / sizeof(REGION_NAMES[0])); i++)
        if (s == REGION_NAMES[i]) return i;
    return 0; // all
}

// 把当前状态写出去。action 非空时同时更新 last_action（AI 靠它判断人刚做了什么）。
void ui_publish(const char *action) {
    if (!g_app.ai_context) return;
    if (action) g_app.last_action = action;

    json_t c;
    c["schema"] = 1;
    c["ts"] = gg::ctx::now_secs();
    c["ui_pid"] = static_cast<int>(GetCurrentProcessId());
    c["connected"] = g_app.connected;
    c["drv_state"] = g_app.driver_state;
    c["last_action"] = g_app.last_action;

    c["target"] = json_t{{"pid", g_app.target_pid}, {"name", g_app.target_name}};

    // search.value 是用户输入框里的原文；mode 说明怎么解释它
    // （range 时它是 "90-110" 这样的区间写法，不是字面量）。
    c["search"] = json_t{{"mode", g_app.search_mode},
                         {"value", std::string(g_app.value_input)},
                         {"type", TYPE_NAMES[g_app.type_idx]},
                         {"region", REGION_NAMES[g_app.region_idx]}};

    c["results"] =
        json_t{{"total", g_app.hit_total}, {"loaded", static_cast<int64_t>(g_app.hits.size())}};

    if (g_app.hit_sel >= 0 && g_app.hit_sel < static_cast<int>(g_app.hits.size())) {
        const hit_row_t &h = g_app.hits[g_app.hit_sel];
        char a[32];
        snprintf(a, sizeof(a), "0x%llx", static_cast<unsigned long long>(h.addr));
        c["selected"] =
            json_t{{"addr", std::string(a)}, {"value", h.value}, {"value_hex", h.value_hex}};
    } else {
        c["selected"] = nullptr;
    }

    // 日志尾部：AI 读这几行就知道人遇到过什么报错，比自己复现快。
    json_t lt = json_t::array();
    const size_t keep = 8;
    for (size_t i = g_app.log.size() > keep ? g_app.log.size() - keep : 0; i < g_app.log.size();
         ++i)
        lt.push_back(g_app.log[i]);
    c["log_tail"] = lt;

    gg::ctx::save(c);
}

// 执行一条 AI 下发的指令。返回的 json_t 会写进 cmd_result.json。
static json_t ui_run_cmd(const json_t &cmd) {
    const std::string op = cmd.value("op", "");
    const json_t a =
        cmd.contains("args") && cmd["args"].is_object() ? cmd["args"] : json_t::object();
    json_t out;
    out["id"] = cmd.value("id", std::string());
    out["op"] = op;

    auto need_session = [&]() -> bool {
        if (!g_app.sess || !g_app.connected) {
            out["ok"] = false;
            out["err"] = "memko-ui 尚未连接设备";
            return false;
        }
        return true;
    };

    if (op == "attach") {
        if (!need_session()) return out;
        const int pid = a.value("pid", 0);
        if (pid <= 0) {
            out["ok"] = false;
            out["err"] = "args.pid 必须是正整数";
            return out;
        }
        attach_pid(pid);
        out["ok"] = g_app.target_pid == pid;
        out["data"] = json_t{{"pid", g_app.target_pid}, {"name", g_app.target_name}};
        if (!out["ok"].get<bool>()) out["err"] = "attach 失败（见日志）";
        ui_publish("ai_attach");
        return out;
    }

    if (op == "search" || op == "search_range") {
        if (!need_session()) return out;
        if (g_app.target_pid == 0) {
            out["ok"] = false;
            out["err"] = "还没 attach 目标进程";
            return out;
        }
        // 参数写进输入框再走已有函数：这样界面上的值也跟着变，人能看到 AI 搜了什么。
        const std::string v = a.value(
            "value", a.contains("min")
                         ? (a.value("min", std::string()) + "-" + a.value("max", std::string()))
                         : std::string());
        if (v.empty()) {
            out["ok"] = false;
            out["err"] = "args.value 不能为空";
            return out;
        }
        snprintf(g_app.value_input, sizeof(g_app.value_input), "%s", v.c_str());
        g_app.type_idx = type_from_name(a.value("type", std::string("dword")));
        g_app.region_idx = region_from_name(a.value("region", std::string("all")));
        if (op == "search_range" || a.contains("min"))
            do_range_search();
        else
            do_exact_search();
        out["ok"] = true;
        out["data"] =
            json_t{{"total", g_app.hit_total}, {"loaded", static_cast<int64_t>(g_app.hits.size())}};
        ui_publish(op == "search_range" ? "ai_range_search" : "ai_exact_search");
        return out;
    }

    if (op == "fuzzy_init") {
        if (!need_session()) return out;
        if (g_app.target_pid == 0) {
            out["ok"] = false;
            out["err"] = "还没 attach 目标进程";
            return out;
        }
        g_app.type_idx = type_from_name(a.value("type", std::string("dword")));
        g_app.region_idx = region_from_name(a.value("region", std::string("all")));
        do_unknown_init();
        out["ok"] = true;
        out["data"] = json_t{{"total", g_app.hit_total}};
        ui_publish("ai_fuzzy_init");
        return out;
    }

    if (op == "refine") {
        if (!need_session()) return out;
        const std::string r = a.value("op", std::string("unchanged"));
        do_refine(r.c_str());
        out["ok"] = true;
        out["data"] = json_t{{"total", g_app.hit_total}};
        ui_publish("ai_refine");
        return out;
    }

    if (op == "select") {
        const std::string as = a.value("addr", std::string());
        uint64_t want = 0;
        if (!parse_num(as.c_str(), &want)) {
            out["ok"] = false;
            out["err"] = "args.addr 必须是数值或 0x 字符串";
            return out;
        }
        int found = -1;
        for (int i = 0; i < static_cast<int>(g_app.hits.size()); ++i)
            if (g_app.hits[i].addr == want) {
                found = i;
                break;
            }
        if (found < 0) {
            out["ok"] = false;
            out["err"] = "该地址不在当前已加载的结果页里（可以先用 memko_ui_command op=search 让 "
                         "UI 重新搜）";
            return out;
        }
        g_app.hit_sel = found;
        out["ok"] = true;
        out["data"] = json_t{{"addr", as}, {"value", g_app.hits[found].value}};
        ui_publish("ai_select");
        return out;
    }

    if (op == "read") {
        if (!need_session()) return out;
        const std::string as = a.value("addr", std::string());
        uint64_t addr = 0;
        if (!parse_num(as.c_str(), &addr)) {
            out["ok"] = false;
            out["err"] = "args.addr 必须是数值或 0x 字符串";
            return out;
        }
        do_read_one(addr);
        out["ok"] = true;
        out["data"] = json_t{{"addr", as}};
        ui_publish("ai_read");
        return out;
    }

    if (op == "export") {
        do_export(a.value("csv", true));
        out["ok"] = true;
        out["data"] = json_t{{"file", a.value("csv", true) ? "gg-results.csv" : "gg-results.txt"}};
        ui_publish("ai_export");
        return out;
    }

    if (op == "refresh") {
        if (!need_session()) return out;
        refresh_procs();
        if (g_app.target_pid) refresh_results(g_app.page_limit);
        out["ok"] = true;
        ui_publish("ai_refresh");
        return out;
    }

    out["ok"] = false;
    out["err"] = "未知 op: " + op;
    return out;
}

// 主循环每帧调用。三个节拍分开，避免一次做三件重活：
//   400ms 心跳（写 ts，让 AI 知道我还活着）
//   200ms 取指令（人等着看结果，要紧一点）
//   900ms 跟随（比对设备侧结果数，发现 AI 改过就自动刷新）
/* 跟随探测 job：只查设备侧 result_count，发现外部改动才拉页。
 *
 * 为什么必须异步：UI 线程直接发这条查询时，只要 worker 或**别的客户端**（AI 的
 * MCP server）正在跑长操作，界面就跟着冻 —— session_t::call_tool 整段持会话锁，
 * 而 agentd 侧的 RESULT_COUNT 也不在快速通道里（要排 g_eng.mtx，见 agentd/main.c
 * 的 fast-path 分支）。实测外部 pointer_scan 期间 UI 心跳出现过 0.8s 停顿。
 * 改成 job 后 UI 线程只做 apply，不再等锁。 */
struct follow_job_t {
    tool_result_t tr;
};

static void exec_follow_count(gg::session_t *sess, follow_job_t *j) {
    j->tr = call_tool(sess, "memko_result_count", json_t::object());
}

static void apply_follow_count(follow_job_t *j) {
    if (!j->tr.ok) return;
    const int64_t remote = j->tr.data.value("count", static_cast<int64_t>(0));
    if (g_app.total_seen >= 0 && remote != g_app.total_seen) {
        g_app.ai_note = "结果集被外部改动（" + std::to_string(g_app.total_seen) + " → " +
                        std::to_string(remote) + "），已同步";
        g_app.ai_note_t = ImGui::GetTime();
        logf("[同步] 结果集外部变化 %lld -> %lld，自动刷新",
             static_cast<long long>(g_app.total_seen), static_cast<long long>(remote));
        /* 这里仍是同步拉页（评估第 5 条，本轮不动）：只在"确实变了"时才走，
         * 不像 count 查询那样每 0.9s 一次。 */
        refresh_results(g_app.page_limit);
    }
    g_app.total_seen = remote;
    g_app.hit_total = remote; // 顶上显示的数字也跟着对
}

static void ui_tick() {
    const double now = ImGui::GetTime();

    if (now - g_app.t_pub > 0.4) {
        g_app.t_pub = now;
        ui_publish(nullptr);
    }

    if (now - g_app.t_cmd > 0.2) {
        g_app.t_cmd = now;
        json_t cmd;
        if (gg::ctx::load_cmd(&cmd)) {
            const std::string id = cmd.value("id", std::string());
            // 30 秒前的指令不执行：UI 可能刚被打开，队列里躺着上一次会话的遗留。
            const long long age = gg::ctx::now_secs() - cmd.value("ts", static_cast<long long>(0));
            if (id != g_app.applied_cmd_id && age <= 30) {
                g_app.applied_cmd_id = id;
                json_t res = ui_run_cmd(cmd);
                gg::ctx::save_result(res);
                g_app.ai_cmds_done++;
                g_app.ai_note = "AI 下发了 " + cmd.value("op", std::string("?")) +
                                (res.value("ok", false) ? "（已执行）" : "（失败）");
                g_app.ai_note_t = now;
                logf("[AI] 执行 %s%s", cmd.value("op", "?").c_str(),
                     res.value("ok", false) ? "" : " —— 失败");
            }
            gg::ctx::remove_file(gg::ctx::cmd_path());
        }
    }

    // 自动跟随：AI 那边搜过之后设备侧结果集会变，我这边不刷新就还是旧表格 ——
    // 人会以为 AI 没干活。只比对数字，不主动拉全量（拉 1000 条要几十毫秒）。
    //
    // 查询本身投给 worker（exec_follow_count），UI 线程只做 apply。
    // 仍然保留 busy() 跳过：自己刚发的搜索正在跑时投递这条 count 没有意义 ——
    // 它只会在 job 结束后拿到一个马上要被覆盖的数字，等于再白拉一页。
    // 跳过时不动 t_follow，job 一结束下一帧立刻补一次跟随：空闲时行为不变。
    if (g_app.connected && g_app.sess && !g_runner.busy() && now - g_app.t_follow > 0.9) {
        g_app.t_follow = now;
        auto j = std::make_shared<follow_job_t>();
        gg::session_t *sess = g_app.sess.get();
        g_runner.post(
            "结果集跟随", [sess, j] { exec_follow_count(sess, j.get()); },
            [j] { apply_follow_count(j.get()); });
    }
}

} // namespace

// ===========================================================================
// 地址簿窗口（F4）
// ===========================================================================
/* 布局刻意做成"每行自包含"：标签 / 地址 / 类型 / 当前值 / 冻结 / 写入，
 * 一行内就能完成 CE 里最常用的三个动作（改值、冻结、删）。跨视图的跳转放行右键，
 * 因为一行已经 6 个控件，再塞按钮就挤不下了。
 * 每行 PushID(i) 是必须的：ImGui 的控件 ID 由"窗口 + ID 栈"决定，
 * 不加就会让 64 行的同名输入框互相抢焦点。 */
static void draw_track_window() {
    if (!g_app.show_track) return;
    ImGui::SetNextWindowSize(ImVec2(780, 470), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(400, 170), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("地址簿 (F4)", &g_app.show_track)) {
        ImGui::End();
        return;
    }

    const bool ready = g_app.sess && g_app.target_pid != 0;
    ImGui::BeginDisabled(!ready || g_app.tracks.empty());
    if (ImGui::Button("刷新全部")) track_refresh_all();
    ImGui::SameLine();
    if (ImGui::Button("全部解冻")) track_unfreeze_all();
    ImGui::SameLine();
    if (ImGui::Button("清空")) {
        track_unfreeze_all();
        g_app.tracks.clear();
        track_save();
        logf("[地址簿] 已清空");
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("自动 500ms", &g_app.track_auto);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("窗口开着、已 attach、没有长任务在跑时，每 0.5 秒重读一遍全部地址。\n"
                          "条数多时每次刷新 = 条数 × 一次 wire 往返，按需再开。");
    ImGui::SameLine();
    ImGui::TextDisabled("共 %zu / 64", g_app.tracks.size());

    static const char *SHORT_TYPES[] = {"byte", "word", "dword", "qword", "float", "double"};

    /* ---- 手动添加（CE 的 Add Address Manually）----
     * 绝对地址只用来补一条手抄的地址；真正有用的是"模块+偏移链"：搜到一次、
     * 存成链，游戏重开 / 换存档后刷新一下又指回同一个成员。链条目当场解析，
     * 解析不通就不入簿 —— 存一条永远读不出来的僵尸地址比拒绝更糟。 */
    ImGui::SetNextItemWidth(120);
    ImGui::InputTextWithHint("##nlab", "标签（可选）", g_app.track_new_label,
                             sizeof(g_app.track_new_label));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(320);
    const bool expr_enter = ImGui::InputTextWithHint(
        "##nexpr", "0x.. 或 libGame.so+0x1a2b, 0x18, 0x2c0", g_app.track_new_expr,
        sizeof(g_app.track_new_expr), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    ImGui::Combo("##nty", &g_app.track_new_type, SHORT_TYPES, 6);
    ImGui::SameLine();
    ImGui::BeginDisabled(g_app.track_new_expr[0] == '\0');
    if (ImGui::Button("添加") || expr_enter) {
        track_add_expr(g_app.track_new_expr, g_app.track_new_label, g_app.track_new_type);
        /* 地址清掉、标签留着：同一块结构体上常常连着添好几个成员 */
        g_app.track_new_expr[0] = '\0';
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "表达式：绝对地址，或「模块+偏移, 偏移, ...」指针链（CE pointer path）。\n"
            "链每次刷新重新解析，游戏重开 / 换存档后仍然有效。");

    if (!ready) {
        ImGui::TextColored(ImVec4(0.9f, 0.6f, 0.35f, 1.0f),
                           "连接并 attach 进程后才能读值 / 写值 / 冻结");
    }

    int pending_del = -1;

    if (ImGui::BeginTable("track", 6,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("标签", ImGuiTableColumnFlags_WidthFixed, 150);
        ImGui::TableSetupColumn("地址", ImGuiTableColumnFlags_WidthFixed, 120);
        ImGui::TableSetupColumn("类型", ImGuiTableColumnFlags_WidthFixed, 90);
        ImGui::TableSetupColumn("当前值", ImGuiTableColumnFlags_WidthFixed, 120);
        ImGui::TableSetupColumn("冻结", ImGuiTableColumnFlags_WidthFixed, 54);
        ImGui::TableSetupColumn("写入 / 操作", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        for (int i = 0; i < static_cast<int>(g_app.tracks.size()); i++) {
            track_row_t &t = g_app.tracks[i];
            ImGui::TableNextRow();
            ImGui::PushID(i);

            ImGui::TableSetColumnIndex(0);
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputTextWithHint("##lab", "标签", t.label, sizeof(t.label),
                                         ImGuiInputTextFlags_EnterReturnsTrue)) {
                track_save();
            } else if (ImGui::IsItemDeactivatedAfterEdit()) {
                track_save();
            }

            ImGui::TableSetColumnIndex(1);
            /* 链条目地址前打 *：一列全是 0x 时，分不清哪些是"跟着模块走、重开还有效"
             * 的，哪些是一夜就死的绝对地址。未解析出来时直接说明是链、不是坏值。 */
            if (t.chained) {
                ImGui::Text("*%s", t.addr_hex.empty() ? "(待解析)" : t.addr_hex.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("指针链：%s\n%s\n双击 = 填进指针窗口的地址框并复制", t.expr,
                                      t.err[0] ? t.err : "当前解析成功");
                    if (ImGui::IsMouseDoubleClicked(0) && !t.addr_hex.empty()) {
                        snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "%s", t.addr_hex.c_str());
                        copy_text(t.addr_hex);
                    }
                }
            } else {
                ImGui::TextUnformatted(t.addr_hex.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("双击 = 填进指针窗口的地址框并复制");
                    if (ImGui::IsMouseDoubleClicked(0)) {
                        snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "%s", t.addr_hex.c_str());
                        copy_text(t.addr_hex);
                    }
                }
            }
            /* 行右键：簿子 ↔ 结果表 ↔ 内存 三个视图之间的跳转、链条目的重解析
             * 都挂在这里，不再往行里塞更多按钮（一行已经 6 个控件）。 */
            if (ImGui::BeginPopupContextItem("##trctx")) {
                ImGui::TextDisabled("%s%s%s", t.addr_hex.empty() ? "(待解析)" : t.addr_hex.c_str(),
                                    t.label[0] ? " · " : "", t.label);
                if (t.chained) {
                    ImGui::TextDisabled("链: %s", t.expr);
                    if (t.err[0]) ImGui::TextColored(ImVec4(0.9f, 0.5f, 0.45f, 1.0f), "%s", t.err);
                }
                ImGui::Separator();
                /* 未解析出来的链条目没有地址：这三个动作对 0 地址没有意义，
                 * 禁用而不是让它去打一次必然失败的读。 */
                ImGui::BeginDisabled(t.addr == 0);
                if (ImGui::MenuItem("定位到结果表")) locate_in_results(t.addr);
                if (ImGui::MenuItem("看内存")) {
                    snprintf(g_app.view_addr, sizeof(g_app.view_addr), "%s", t.addr_hex.c_str());
                    g_app.show_view = true;
                    do_view();
                }
                if (ImGui::MenuItem("复制地址")) copy_text(t.addr_hex);
                ImGui::EndDisabled();
                if (t.chained) {
                    ImGui::Separator();
                    if (ImGui::MenuItem("重新解析")) {
                        const std::string before = t.addr_hex;
                        if (track_resolve(t))
                            logf("[地址簿] %s 解析成功 → %s", t.expr, t.addr_hex.c_str());
                        else
                            logf("[地址簿] %s 解析失败: %s（原地址 %s 保留）", t.expr, t.err,
                                 before.c_str());
                    }
                    if (ImGui::MenuItem("复制表达式")) copy_text(t.expr);
                }
                ImGui::EndPopup();
            }

            ImGui::TableSetColumnIndex(2);
            ImGui::SetNextItemWidth(-1);
            if (ImGui::Combo("##ty", &t.type_idx, SHORT_TYPES, 6)) track_save();

            ImGui::TableSetColumnIndex(3);
            if (!t.ok) {
                ImGui::TextColored(ImVec4(0.75f, 0.4f, 0.4f, 1.0f), "—");
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s",
                                      t.err[0] ? t.err : "还没读到值（未 attach / 地址失效）");
            } else if (t.changed) {
                ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.32f, 1.0f), "%s", t.value);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("上次刷新时值变了%s%s", t.hex[0] ? "\n" : "",
                                      t.hex[0] ? t.hex : "");
            } else {
                ImGui::TextUnformatted(t.value);
                if (t.hex[0] && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", t.hex);
            }

            ImGui::TableSetColumnIndex(4);
            ImGui::BeginDisabled(!ready);
            if (t.frozen) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.5f, 0.45f, 1.0f));
                if (ImGui::Button("解冻")) track_toggle_freeze(i);
                ImGui::PopStyleColor();
            } else {
                if (ImGui::Button("冻结")) track_toggle_freeze(i);
            }
            ImGui::EndDisabled();


            ImGui::TableSetColumnIndex(5);
            ImGui::SetNextItemWidth(90);
            ImGui::InputTextWithHint("##val", "写入值", t.edit, sizeof(t.edit),
                                     ImGuiInputTextFlags_EnterReturnsTrue);
            const bool commit = ImGui::IsItemDeactivatedAfterEdit();
            ImGui::SameLine();
            ImGui::BeginDisabled(!ready);
            if (ImGui::Button("写") || commit) track_write(i);
            ImGui::SameLine();
            if (ImGui::Button("读")) track_read_one(i);
            ImGui::SameLine();
            if (ImGui::Button("删")) pending_del = i;
            ImGui::EndDisabled();

            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (pending_del >= 0) track_remove(pending_del);
    ImGui::End();
}

// ===========================================================================
// 界面
// ===========================================================================
/* SameLine 不会换行：当前行剩下的宽度放不下 need_w 就另起一行，别让控件被窗口
 * 右缘裁掉。纯摆位判断，不读也不写任何界面状态。 */
static bool same_line_or_wrap(float need_w) {
    const ImGuiStyle &st = ImGui::GetStyle();
    const float right = ImGui::GetItemRectMax().x + st.ItemSpacing.x + need_w;
    if (right <= ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - st.WindowPadding.x) {
        ImGui::SameLine();
        return true;
    }
    return false;
}

/* ---- 可拖分隔条的尺寸持久化 ----
 * 存 memko-ui.layout，与 memko-ui.ini 同目录的独立小文件。为什么不用
 * ImGuiSettingsHandler 挂进同一个 ini：那要写 ReadLine/WriteAll 两个回调 +
 * 注册，约 40 行，收益只是"少一个文件"；独立文件还能白拿一条好处 ——
 * **旧 ini 里没有这些键，天然不存在"旧值覆盖新字段"的冲突**：
 * 文件不存在就用默认值（300 / 280 / 116、左栏展开），升级零迁移。
 * 读失败/值越界一律夹回合法区间，坏文件最坏也就是恢复默认。 */
static const char *LAYOUT_PATH = "memko-ui.layout";

static void save_layout() {
    FILE *f = fopen(LAYOUT_PATH, "w");
    if (!f) return;
    fprintf(f, "left %.1f\n", g_app.left_w);
    fprintf(f, "detail %.1f\n", g_app.detail_w);
    fprintf(f, "log %.1f\n", g_app.log_h);
    fclose(f);
}

static void load_layout() {
    FILE *f = fopen(LAYOUT_PATH, "r");
    if (!f) return; /* 首次运行 / 从旧版本升上来：保持默认 */
    char key[32];
    float v = 0;
    while (fscanf(f, "%31s %f", key, &v) == 2) {
        if (!strcmp(key, "left")) {
            if (v > 800.0f) v = 800.0f;
            if (v < 0.0f) v = 0.0f;
            g_app.left_w = v;
            if (v > 0) g_app.left_mem = v;
        } else if (!strcmp(key, "detail")) {
            if (v > 800.0f) v = 800.0f;
            if (v < 0.0f) v = 0.0f;
            g_app.detail_w = v;
            if (v > 0) g_app.detail_mem = v;
        } else if (!strcmp(key, "log")) {
            if (v > 600.0f) v = 600.0f;
            if (v < 0.0f) v = 0.0f;
            g_app.log_h = v;
        }
    }
    fclose(f);
}

/* 折叠/展开左栏：0 与"上次宽度"之间切换。F1 与顶栏按钮共用这一条路径。 */
static void toggle_left_panel() {
    if (g_app.left_w > 0.5f) g_app.left_mem = g_app.left_w;
    g_app.left_w =
        (g_app.left_w > 0.5f) ? 0.0f : (g_app.left_mem > 60.0f ? g_app.left_mem : 300.0f);
}

/* 竖向分隔条：拖动改宽度。sign=+1 往右变宽（左栏），sign=-1 往右变窄（右栏）。 */
static void splitter_v(const char *id, float *w, float h, float sign, float def_w, float max_w) {
    const float t = 6.0f;
    ImGui::InvisibleButton(id, ImVec2(t, h));
    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();
    if (hovered || active) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    if (active) {
        float v = *w + ImGui::GetIO().MouseDelta.x * sign;
        if (v < 0.0f) v = 0.0f;
        if (v > max_w) v = max_w;
        *w = v;
    }
    /* 松手时吸附：0 = 折叠，否则不小于 140（3px 的栏位既没法看也没法点）。
     * 只在松手时吸附，拖动过程中不会被"吸"回去。 */
    if (ImGui::IsItemDeactivated()) {
        if (*w < 140.0f) *w = 0.0f;
        save_layout();
    }
    if (hovered && ImGui::IsMouseDoubleClicked(0)) {
        *w = def_w;
        save_layout();
    }
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const float cx = (a.x + b.x) * 0.5f;
    const ImU32 col = active ? IM_COL32(240, 200, 80, 255)
                             : (hovered ? IM_COL32(150, 150, 150, 255) : IM_COL32(64, 64, 70, 255));
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(cx - 1.0f, a.y), ImVec2(cx + 1.0f, b.y), col);
}

/* 横向分隔条：拖动改日志区高度（往上拖变高）。拖到 0 = 收起日志，条本身常驻，
 * 所以随时能再拖回来；双击复位。 */
static void splitter_h(const char *id, float *h_var, float w, float def_h, float max_h) {
    const float t = 6.0f;
    ImGui::InvisibleButton(id, ImVec2(w, t));
    const bool active = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();
    if (hovered || active) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    if (active) {
        float v = *h_var - ImGui::GetIO().MouseDelta.y;
        if (v < 0.0f) v = 0.0f;
        if (v > max_h) v = max_h;
        *h_var = v;
    }
    if (ImGui::IsItemDeactivated()) {
        if (*h_var < 32.0f) *h_var = 0.0f;
        save_layout();
    }
    if (hovered && ImGui::IsMouseDoubleClicked(0)) {
        *h_var = def_h;
        save_layout();
    }
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const float cy = (a.y + b.y) * 0.5f;
    const ImU32 col = active ? IM_COL32(240, 200, 80, 255)
                             : (hovered ? IM_COL32(150, 150, 150, 255) : IM_COL32(64, 64, 70, 255));
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x, cy - 1.0f), ImVec2(b.x, cy + 1.0f), col);
}

static void draw_view_window() {
    if (!g_app.show_view) return;
    ImGui::SetNextWindowSize(ImVec2(720, 430), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(430, 190), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("内存查看 (F5)", &g_app.show_view)) {
        ImGui::End();
        return;
    }

    ImGui::SetNextItemWidth(150);
    ImGui::InputTextWithHint("##vaddr", "0x 地址", g_app.view_addr, sizeof(g_app.view_addr),
                             ImGuiInputTextFlags_EnterReturnsTrue);
    const bool committed = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100);
    ImGui::Combo("##vtype", &g_app.view_etype, VIEW_ETYPES, 3);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::DragInt("##vrange", &g_app.view_range, 1.0f, 1, 512, "N=%d");
    ImGui::SameLine();
    ImGui::BeginDisabled(!g_app.sess || g_app.target_pid == 0);
    if (ImGui::Button("读取") || committed) do_view();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("自动 1s", &g_app.view_auto);
    ImGui::SameLine();
    /* 从结果表带地址进来：省掉手抄，也是"右键看内存"的落地方式。 */
    ImGui::BeginDisabled(g_app.hit_sel < 0 || g_app.hit_sel >= static_cast<int>(g_app.hits.size()));
    if (ImGui::Button("用选中地址")) {
        snprintf(g_app.view_addr, sizeof(g_app.view_addr), "%s",
                 g_app.hits[g_app.hit_sel].addr_hex.c_str());
        do_view();
    }
    ImGui::EndDisabled();

    /* 状态：基址是否映射、读取错误。未映射时整段大多读成 0，
     * 不标出来会被当成"内存里就是 0"。 */
    if (!g_app.view_err.empty())
        ImGui::TextColored(ImVec4(0.9f, 0.45f, 0.4f, 1.0f), "读取失败: %s", g_app.view_err.c_str());
    else if (!g_app.view_els.empty())
        ImGui::TextDisabled("基址%s · %zu 个元素 · %s",
                            g_app.view_base_mapped ? "已映射" : "未映射", g_app.view_els.size(),
                            VIEW_ETYPES[g_app.view_etype]);
    else
        ImGui::TextDisabled("填地址后点读取（pointer 类型双击值列 = 跟随指针）");

    int follow_idx = -1;
    if (ImGui::BeginTable("view", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("地址", ImGuiTableColumnFlags_WidthFixed, 155);
        ImGui::TableSetupColumn("值", ImGuiTableColumnFlags_WidthFixed, 150);
        ImGui::TableSetupColumn("原始位", ImGuiTableColumnFlags_WidthFixed, 130);
        ImGui::TableSetupColumn("映射区域", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_app.view_els.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                const view_el_t &e = g_app.view_els[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(e.addr_hex.c_str());
                ImGui::TableSetColumnIndex(1);
                if (e.ptr != 0 || g_app.view_etype == 2) {
                    /* pointer 行：能跟随才有意义 —— 双击把目标地址填回地址框重读。
                     * 未映射的目标用暗红色，一眼看出"这根指针是空的/野的"。 */
                    const ImVec4 col = e.mapped ? ImVec4(0.75f, 0.85f, 0.95f, 1.0f)
                                                : ImVec4(0.85f, 0.45f, 0.4f, 1.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, col);
                    ImGui::Selectable(e.val.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick);
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("双击 = 跟随这根指针（以 %s 为基址重读）", e.val.c_str());
                        if (ImGui::IsMouseDoubleClicked(0) && e.ptr != 0) follow_idx = i;
                    }
                } else {
                    ImGui::TextUnformatted(e.val.c_str());
                }
                ImGui::TableSetColumnIndex(2);
                ImGui::TextDisabled("%s", e.hex.c_str());
                ImGui::TableSetColumnIndex(3);
                if (g_app.view_etype == 2) {
                    if (e.mapped)
                        ImGui::TextDisabled("%s %s", e.region.c_str(), e.perms.c_str());
                    else
                        ImGui::TextDisabled("（未映射）");
                } else {
                    ImGui::TextDisabled("—");
                }
            }
        }
        ImGui::EndTable();
    }
    /* 跟随放在表外做：表内改地址会让本帧的 elements 与行号错位。 */
    if (follow_idx >= 0) {
        snprintf(g_app.view_addr, sizeof(g_app.view_addr), "%s",
                 g_app.view_els[follow_idx].val.c_str());
        do_view();
    }
    ImGui::End();
}

static void draw_top_bar() {
    ImGui::TextUnformatted("GG-UI");
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::BeginDisabled(g_runner.busy());
    if (ImGui::Button("连接 / 重连")) post_connect();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (g_runner.busy()) {
        /* busy 指示：旋转字符 + 当前任务名。imgui 没有现成 spinner，
         * 用帧数切字符就够了 —— 重点是让人知道"有个搜索在跑，按钮灰着"。 */
        static const char SPIN[] = "-\\|/";
        const char s = SPIN[static_cast<int>(ImGui::GetTime() * 10) % 4];
        ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.0f), "%c %s ...", s,
                           g_runner.current_label().c_str());
    } else if (g_app.connected) {
        ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.4f, 1.0f), "● %s", g_app.status.c_str());
    } else {
        ImGui::TextColored(ImVec4(0.9f, 0.4f, 0.35f, 1.0f), "● 未连接");
    }
    ImGui::SameLine();
    if (g_app.target_pid) {
        ImGui::TextDisabled("目标: %s (%d)", g_app.target_name.c_str(), g_app.target_pid);
    } else {
        ImGui::TextDisabled("目标: 未选择");
    }

    // AI 联动开关。开着的时候每次搜索/选中都会写进 build/gg-shared/context.json，
    // AI 那边调 memko_context 就能读到"人搜的是什么"。关掉会删文件，AI 立刻看不到。
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    if (g_app.ai_context) {
        ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.4f, 1.0f), "AI 联动 开");
    } else {
        ImGui::TextDisabled("AI 联动 关");
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("共享当前目标 / 搜索值 / 选中行给 AI（build/gg-shared/context.json），"
                          "AI 用 memko_context 读、memko_ui_command 反向驱动本窗口。\n点击切换。");
    if (ImGui::IsItemClicked()) {
        g_app.ai_context = !g_app.ai_context;
        if (g_app.ai_context) {
            ui_publish("toggle_on");
            logf("[AI] 联动已开启 —— AI 现在能读到你搜的值和选中的行");
        } else {
            gg::ctx::remove_file(gg::ctx::context_path());
            logf("[AI] 联动已关闭（context.json 已删除，AI 读到的是\"未运行\"）");
        }
    }
    if (g_app.ai_cmds_done > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled("(已响应 %d 条)", g_app.ai_cmds_done);
    }

    /* 右对齐按钮组：起点由"这组按钮的实际宽度"算出来，不再写死 -250。
     * 放不下就整组换到下一行 —— 窄窗下宁可多一行，也不压住左边的目标/状态文字。 */
    {
        const ImGuiStyle &st = ImGui::GetStyle();
        const float bw = ImGui::CalcTextSize("模块").x + st.FramePadding.x * 2.0f +
                         ImGui::CalcTextSize("指针").x + st.FramePadding.x * 2.0f +
                         ImGui::CalcTextSize("地址簿 (F4)").x + st.FramePadding.x * 2.0f +
                         ImGui::CalcTextSize("内存 (F5)").x + st.FramePadding.x * 2.0f +
                         ImGui::CalcTextSize("进程 (F1)").x + st.FramePadding.x * 2.0f +
                         ImGui::CalcTextSize("刷新进程列表").x + st.FramePadding.x * 2.0f +
                         st.ItemSpacing.x * 5.0f;
        const float right_x = ImGui::GetWindowWidth() - st.WindowPadding.x - bw;
        if (ImGui::GetItemRectMax().x + st.ItemSpacing.x < right_x) ImGui::SameLine(right_x);
    }
    if (ImGui::Button("模块")) g_app.show_modules = true;
    ImGui::SameLine();
    if (ImGui::Button("指针")) g_app.show_pointer = true;
    ImGui::SameLine();
    /* 地址簿入口常驻顶栏：F4 是熟手路径，按钮是生手路径，两条都得有。
     * 按钮上带条数，不用开窗也知道簿里攒了多少。 */
    {
        char lbl[64];
        if (g_app.tracks.empty())
            snprintf(lbl, sizeof(lbl), "地址簿 (F4)");
        else
            snprintf(lbl, sizeof(lbl), "地址簿 (F4) %zu", g_app.tracks.size());
        if (ImGui::Button(lbl)) g_app.show_track = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("内存 (F5)")) g_app.show_view = true;
    ImGui::SameLine();
    /* F1 的真身：与顶栏按钮共用 toggle_left_panel()，不是只画个字样。
     * 这是左栏拖到 0 之后的第一个回入口（第二个是常驻分隔条）。 */
    if (ImGui::Button("进程 (F1)")) toggle_left_panel();
    ImGui::SameLine();
    ImGui::BeginDisabled(g_runner.busy());
    if (ImGui::Button("刷新进程列表")) post_refresh_procs();
    ImGui::EndDisabled();

    /* ---- 第 2 行：状态带 ----
     * 结果计数 / 翻页 / 显示上限 / 操作提示 全部集中到这里（原先散在结果表标题行，
     * 每行都从表格高度里扣；搬上来后中列只剩表，能多出约 5 行可见）。
     * 右侧放近场提示（ai_note）：AI 干了什么、结果集被外部改了 —— 视线不用来回跳，
     * 也不像弹窗那样打断操作，6 秒后自己消失。 */
    ImGui::Text("结果 %lld 条", static_cast<long long>(g_app.hit_total));
    if (g_app.hit_total > 0) {
        ImGui::SameLine();
        ImGui::TextDisabled(
            "| 第 %lld - %lld", static_cast<long long>(g_app.page_offset) + 1,
            static_cast<long long>(g_app.page_offset + static_cast<int64_t>(g_app.hits.size())));
        ImGui::SameLine();
        ImGui::BeginDisabled(g_app.page_offset <= 0);
        if (ImGui::Button("< 上页")) {
            g_app.page_offset -= g_app.page_limit;
            refresh_results(g_app.page_limit);
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(g_app.page_offset + g_app.page_limit >= g_app.hit_total);
        if (ImGui::Button("下页 >")) {
            g_app.page_offset += g_app.page_limit;
            refresh_results(g_app.page_limit);
        }
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    /* 上限 10000 = 设备端硬顶（见 MAX_PAGE_LIMIT），输出改这一行时同步 agentd。 */
    {
        const char *limits[] = {"200", "500", "1000", "5000", "10000"};
        const int limit_vals[] = {200, 500, 1000, 5000, MAX_PAGE_LIMIT};
        int li = 2;
        for (int i = 0; i < 5; i++)
            if (limit_vals[i] == g_app.page_limit) li = i;
        if (ImGui::Combo("##lim", &li, limits, 5)) g_app.page_limit = limit_vals[li];
    }
    ImGui::SameLine();
    ImGui::TextDisabled("显示上限");
    same_line_or_wrap(260.0f);
    ImGui::TextDisabled("（单击选中 · 双击读值 · ↑↓ 选行 · 回车读值 · 右键菜单）");

    if (!g_app.ai_note.empty() && ImGui::GetTime() - g_app.ai_note_t < 6.0) {
        /* 右对齐，但只在真放得下时才跳过去 —— 长提示在窄窗下宁可跟在后面，
         * 也别压到左边的计数/翻页上。 */
        const ImGuiStyle &st = ImGui::GetStyle();
        const float need = ImGui::CalcTextSize(g_app.ai_note.c_str()).x + 60.0f;
        const float right_x = ImGui::GetWindowWidth() - need - st.WindowPadding.x;
        if (ImGui::GetItemRectMax().x + st.ItemSpacing.x < right_x)
            ImGui::SameLine(right_x);
        else
            ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.32f, 1.0f), "提示: %s", g_app.ai_note.c_str());
    }
}

static void draw_proc_panel() {
    ImGui::BeginChild("procs", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::InputTextWithHint("##filter", "过滤进程名 / pid", g_app.proc_filter,
                             sizeof(g_app.proc_filter));
    ImGui::Separator();
    const std::string filt = g_app.proc_filter;
    if (ImGui::BeginTable("proc_tbl", 2,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("pid", ImGuiTableColumnFlags_WidthFixed, 56);
        ImGui::TableSetupColumn("进程", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        int shown = 0;
        for (int i = 0; i < static_cast<int>(g_app.procs.size()) && shown < 4000; i++) {
            const proc_entry_t &e = g_app.procs[i];
            char pidbuf[16];
            snprintf(pidbuf, sizeof(pidbuf), "%d", e.pid);
            bool match = filt.empty() || e.comm.find(filt) != std::string::npos ||
                         e.name.find(filt) != std::string::npos || std::string(pidbuf) == filt;
            if (!match) continue;
            shown++;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(pidbuf);
            ImGui::TableSetColumnIndex(1);
            ImGui::PushID(e.pid);
            bool sel = (g_app.proc_sel == e.pid);
            if (ImGui::Selectable(e.comm.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns)) {
                g_app.proc_sel = e.pid;
                /* attach 进队列而不是禁用：搜索跑着的时候换目标，排在搜索后面
                 * 生效（搜索跑完才 attach）。禁用的话用户点了没反应会更困惑。 */
                post_attach(e.pid);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

static void draw_search_panel() {
    ImGui::SetNextItemWidth(200);
    ImGui::InputTextWithHint("##value", "值（支持 0x 前缀；区间用 90-110）", g_app.value_input,
                             sizeof(g_app.value_input));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##type", &g_app.type_idx, TYPE_NAMES, IM_ARRAYSIZE(TYPE_NAMES));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##region", &g_app.region_idx, REGION_NAMES, IM_ARRAYSIZE(REGION_NAMES));
    ImGui::SameLine();
    /* 搜索家族在 busy 时整体禁用（P1-7）：搜索中再点搜索会无意义排队，
     * 而"搜索完成前界面活着"正是异步化的目的 —— 用户此时可以去翻结果页、
     * 看日志，只是不能再发起第二个慢操作。 */
    ImGui::BeginDisabled(g_runner.busy());
    if (ImGui::Button("精确搜索")) post_exact_search();
    ImGui::SameLine();
    if (ImGui::Button("区间搜索")) post_range_search();
    /* 一行大约 1200px：窄窗放不下就把 refine 那组整体折下去，而不是裁掉。 */
    same_line_or_wrap(470.0f);
    if (ImGui::Button("模糊首次扫描")) post_unknown_init();
    ImGui::SameLine();
    ImGui::TextDisabled("然后改数值，再点：");
    ImGui::SameLine();
    if (ImGui::Button("变")) post_refine("changed");
    ImGui::SameLine();
    if (ImGui::Button("不变")) post_refine("unchanged");
    ImGui::SameLine();
    if (ImGui::Button("增")) post_refine("increased");
    ImGui::SameLine();
    if (ImGui::Button("减")) post_refine("decreased");
    ImGui::EndDisabled();

    same_line_or_wrap(150.0f);
    if (ImGui::Button("撤销")) do_undo();
    ImGui::SameLine();
    if (ImGui::Button("清空结果")) do_clear();
}

static void draw_results() {
    // 计数 / 翻页 / 显示上限 / 操作提示都搬到顶栏状态带了（draw_top_bar 第 2 行），
    // 这里只剩表本身：每一行标题都是从中列高度里扣的。

    /* 键盘导航（CE 里手是不离开键盘的：上下选行、回车读值）。
     * 只在"焦点不在任何输入框"时生效 —— 否则在写入值框里按上键会被吃掉，
     * 变成"光标没动但选中行跳了"这种诡异体验。 */
    const int n_rows = static_cast<int>(g_app.hits.size());
    if (!ImGui::GetIO().WantTextInput && n_rows > 0) {
        int delta = 0;
        /* Home/End 直接跳首尾：一页 1000 条时按 20 行一步翻太慢。 */
        if (ImGui::IsKeyPressed(ImGuiKey_Home)) {
            g_app.hit_sel = 0;
            g_app.scroll_to_sel = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_End)) {
            g_app.hit_sel = n_rows - 1;
            g_app.scroll_to_sel = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) delta = 1;
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) delta = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) delta = 20;
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) delta = -20;
        if (delta != 0) {
            int sel = g_app.hit_sel;
            if (sel < 0)
                sel = delta > 0 ? 0 : n_rows - 1;
            else
                sel += delta;
            if (sel < 0) sel = 0;
            if (sel > n_rows - 1) sel = n_rows - 1;
            if (sel != g_app.hit_sel) {
                g_app.hit_sel = sel;
                g_app.scroll_to_sel = true;
            }
        }
        if (g_app.hit_sel >= 0 &&
            (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)))
            do_read_one(g_app.hits[g_app.hit_sel].addr);
    }

    if (ImGui::BeginTable("hits", 3,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                              ImGuiTableFlags_NoHostExtendX)) {
        ImGui::TableSetupColumn("地址", ImGuiTableColumnFlags_WidthFixed, 170);
        /* 列头带上类型：值列现在是按结果集类型解释过的，类型不同显示规则不同
         * （float 是 1.0，整型是 1065353216 的位），不标出来会让人以为数错了。
         * 用 static 缓冲：TableSetupColumn 保存的是指针，栈上的串活不过这一帧之后的引用。 */
        {
            static char val_hdr[48];
            if (g_app.results_type >= 0)
                snprintf(val_hdr, sizeof(val_hdr), "值（%s）", TYPE_NAMES[g_app.results_type]);
            else
                snprintf(val_hdr, sizeof(val_hdr), "值（原始位）");
            ImGui::TableSetupColumn(val_hdr, ImGuiTableColumnFlags_WidthFixed, 140);
        }
        ImGui::TableSetupColumn("hex", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        /* 键盘选中的行可能在视口外（clipper 根本不会画它），所以滚动要在这里主动做：
         * 行高按"一行文字 + 单元格内边距"算，超出上下边界就把它拉到中间。
         * 只在 scroll_to_sel 那一帧算一次，用户自己滚滚轮不会被拽回去。 */
        const float row_h = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2.0f;
        if (g_app.scroll_to_sel && g_app.hit_sel >= 0) {
            g_app.scroll_to_sel = false;
            const float y = g_app.hits.empty() ? 0.0f : g_app.hit_sel * row_h;
            const float top = ImGui::GetScrollY();
            const float view = ImGui::GetWindowHeight() - row_h; /* 减掉表头 */
            if (y < top || y + row_h > top + view) {
                float target = y - view * 0.5f;
                if (target < 0.0f) target = 0.0f;
                ImGui::SetScrollY(target);
            }
        }

        /* 只画可见行：一页最多 10000 条，逐行 TableNextRow+Text 是每帧 O(n) 的
         * 布局与顶点生成（万级行 = 每帧几万个 widget），而屏幕上一屏只看得见
         * 二三十行。地址列用 refresh_results 预算好的 addr_hex，不再每帧 snprintf。 */
        ImGuiListClipper clipper;
        clipper.Begin(n_rows);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                const hit_row_t &h = g_app.hits[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushID(i);
                bool sel = (g_app.hit_sel == i);
                /* 行本身不吃 imgui 的键盘导航：本文件自己处理上下键（见函数开头），
                 * 两套一起吃会让选中行一次跳两行。右键菜单在弹窗里，不受这个标志影响。 */
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                const bool clicked = ImGui::Selectable(h.addr_hex.c_str(), sel,
                                                       ImGuiSelectableFlags_SpanAllColumns |
                                                           ImGuiSelectableFlags_AllowDoubleClick);
                ImGui::PopItemFlag();
                if (clicked) {
                    g_app.hit_sel = i;
                    if (ImGui::IsMouseDoubleClicked(0)) do_read_one(h.addr);
                }
                ImGui::TableSetColumnIndex(1);
                /* 值变化高亮（CE 的 changed）：刷新时比对得出，亮 3 秒后回落。
                 * 颜色而不是加符号，是为了不改变列宽 —— 值列是定宽的 140。
                 * 贴的是 disp（按结果集类型解释过的），不是原始位串。 */
                const bool hot =
                    h.changed && (h.changed_t <= 0.0 || ImGui::GetTime() - h.changed_t < 3.0);
                if (hot)
                    ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.32f, 1.0f), "%s", h.disp.c_str());
                else
                    ImGui::TextUnformatted(h.disp.c_str());
                if (h.changed && ImGui::IsItemHovered())
                    ImGui::SetTooltip("上次 = %s（本行值在上次刷新时变过）", h.prev_value.c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(h.value_hex.c_str());

                /* 右键菜单：挂在行上而不是全局，右键点哪行就是哪行 —— 先把选中行
                 * 设成被点的行，后面所有动作（写/冻/加入簿）都作用在同一行，
                 * 不会出现"右键 A 行、按钮却打了 B 行"的错配。 */
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) g_app.hit_sel = i;
                if (ImGui::BeginPopupContextItem("##rowctx")) {
                    ImGui::TextDisabled("0x%llx", static_cast<unsigned long long>(h.addr));
                    ImGui::Separator();
                    if (ImGui::MenuItem("读值")) do_read_one(h.addr);
                    ImGui::BeginDisabled(!g_app.write_input[0]);
                    if (ImGui::MenuItem("写入（右栏的值）")) do_write(h.addr);
                    if (ImGui::MenuItem("冻结（右栏的值）")) do_freeze(h.addr, g_app.write_input);
                    ImGui::EndDisabled();
                    if (ImGui::MenuItem("解冻")) do_unfreeze(h.addr);
                    ImGui::Separator();
                    if (ImGui::MenuItem("加入地址簿")) {
                        /* 类型以结果集为准（results_type），不是搜索框里的选择：
                         * 结果集可能是别的客户端搜的，带着错类型进簿子，之后冻结/写入
                         * 都会按错宽度写。 */
                        const int ty =
                            (g_app.results_type >= 0) ? g_app.results_type : g_app.type_idx;
                        track_add(h.addr, "", ty, h.disp.empty() ? nullptr : h.disp.c_str());
                        g_app.show_track = true;
                    }
                    /* 绝对地址只活到这次运行；同一个地址回溯成"模块+偏移"才跨重启。
                     * 慢操作（每级全内存扫描），点了先入队，日志会说结果。 */
                    if (ImGui::MenuItem("回溯并存为链条目")) post_path_for_addr(h.addr, true);
                    if (ImGui::MenuItem("复制地址")) copy_text(h.addr_hex);
                    if (ImGui::MenuItem("复制值")) copy_text(h.disp);
                    if (ImGui::MenuItem("复制 hex")) copy_text(h.value_hex);
                    if (ImGui::MenuItem("查看内存")) {
                        snprintf(g_app.view_addr, sizeof(g_app.view_addr), "%s",
                                 h.addr_hex.c_str());
                        g_app.show_view = true;
                        do_view();
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("关闭")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

/* 详情 / 操作栏（右列）—— 从原来"搜索与结果之间那一行"整体搬过来。
 *
 * 拆成三块竖排（单点 / 批量 / 结果页）：原来那一行是 >900px 的不换行横排，
 * SameLine 不会自动折行，窄窗下必然溢出；竖排后每行都不超过 300px 的列宽。
 * 纯布局搬迁 —— 每个按钮调的函数、禁用条件、二次确认逻辑都没动。 */
static void draw_single_actions() {
    const bool has_sel =
        (g_app.hit_sel >= 0 && g_app.hit_sel < static_cast<int>(g_app.hits.size()));
    const uint64_t sel_addr = has_sel ? g_app.hits[g_app.hit_sel].addr : 0;

    ImGui::TextDisabled("选中:");
    ImGui::SameLine();
    if (has_sel)
        ImGui::Text("0x%llx", static_cast<unsigned long long>(sel_addr));
    else
        ImGui::TextDisabled("（无）");

    ImGui::SetNextItemWidth(150);
    ImGui::InputTextWithHint("##wv", "写入/冻结的值", g_app.write_input, sizeof(g_app.write_input));

    ImGui::BeginDisabled(!has_sel);
    if (ImGui::Button("写入")) do_write(sel_addr);
    ImGui::SameLine();
    if (ImGui::Button("冻结")) do_freeze(sel_addr, g_app.write_input);
    ImGui::SameLine();
    if (ImGui::Button("解冻")) do_unfreeze(sel_addr);
    ImGui::SameLine();
    if (ImGui::Button("读值")) do_read_one(sel_addr);
    ImGui::EndDisabled();

    /* CE 的核心动作"选中 → 加入地址簿"：把选中行的地址 + 当前搜索用的类型 +
     * 该行已读到的值一起带进簿里，省掉手抄地址。值取 hits 里的 value 文本，
     * 拿不到就留空，等第一次"刷新全部"时填。 */
    ImGui::BeginDisabled(!has_sel);
    if (ImGui::Button("★ 加入地址簿")) {
        const hit_row_t &h = g_app.hits[g_app.hit_sel];
        const int ty = (g_app.results_type >= 0) ? g_app.results_type : g_app.type_idx;
        track_add(h.addr, "", ty, h.disp.empty() ? nullptr : h.disp.c_str());
        g_app.show_track = true;
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("把选中地址加入地址簿（F4），之后可在簿里改名/改类型/冻结/写值");
    ImGui::EndDisabled();
}

static void draw_batch_actions() {
    ImGui::TextDisabled("批量（当前页前 N 条）");

    /* busy 时连批量也禁用：它们已经是 job，允许排队就会一次点出两批同地址冻结/写入。 */
    ImGui::BeginDisabled(g_app.hits.empty() || g_runner.busy());
    if (ImGui::Button("批量冻结前 N 条")) post_freeze_all();
    ImGui::EndDisabled();

    ImGui::BeginDisabled(g_app.hits.empty() || !g_app.write_input[0] || g_runner.busy());
    if (g_app.confirm_write_all) {
        int n = static_cast<int>(g_app.hits.size());
        if (n > g_app.freeze_limit) n = g_app.freeze_limit;
        if (n > 500) n = 500;
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "确认写 %d 条？", n);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.24f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.32f, 0.26f, 1.0f));
        if (ImGui::Button(lbl)) {
            post_write_all();
            g_app.confirm_write_all = false;
        }
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        if (ImGui::Button("取消##wa")) g_app.confirm_write_all = false;
        if (ImGui::GetTime() - g_app.confirm_t > 3.0) g_app.confirm_write_all = false;
    } else {
        if (ImGui::Button("批量写入前 N 条")) {
            g_app.confirm_write_all = true;
            g_app.confirm_t = ImGui::GetTime();
        }
    }
    ImGui::EndDisabled();

    ImGui::SetNextItemWidth(90);
    ImGui::DragInt("##fl", &g_app.freeze_limit, 10.0f, 1, 5000, "N=%d");

    /* 结果表 → 地址簿：N 沿用上面这个 N=，但簿子容量只有 64，超出的由
     * add_page_to_track 自己夹住并回报"跳过几条"，不在这里静默截断。 */
    ImGui::BeginDisabled(g_app.hits.empty());
    if (ImGui::Button("入簿前 N 条")) add_page_to_track(g_app.freeze_limit);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("把当前页前 N 条加入地址簿（F4，容量 64）；已在簿里的会跳过");
}

/* 结果页工具：原先钉在结果表标题行右侧（SameLine(GetWindowWidth() - 400)），
 * 靠硬编码像素定位 —— 中列变窄后必然压住左边的计数/翻页文字，所以搬到这一列。 */
static void draw_result_tools() {
    ImGui::TextDisabled("结果页");
    if (ImGui::Button("重新拉取")) refresh_results(g_app.page_limit);
    ImGui::SameLine();
    if (ImGui::Button("复制地址")) do_copy_addrs();
    if (ImGui::Button("导出 CSV")) do_export(true);
    ImGui::SameLine();
    if (ImGui::Button("导出地址")) do_export(false);
    /* 值变化要看得见，就得反复读；这一项是 CE 里 F5-ish 的"刷新"自动化。 */
    ImGui::Checkbox("自动 1s 刷新", &g_app.auto_results);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("每秒重读当前页的值，变了的那行值列亮 3 秒。\n"
                          "一页 N 条 = 每秒 N 次现场读，页大时按需再开。");
}

static void draw_log(float height) {
    ImGui::BeginChild("log", ImVec2(0, height), ImGuiChildFlags_Borders);
    for (const auto &l : g_app.log) ImGui::TextUnformatted(l.c_str());
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

static void draw_ui() {
    // 快捷键：窗口标题里写了 F2/F3，这里必须真的响应，否则是虚假承诺。
    if (ImGui::IsKeyPressed(ImGuiKey_F2)) g_app.show_modules = !g_app.show_modules;
    if (ImGui::IsKeyPressed(ImGuiKey_F3)) g_app.show_pointer = !g_app.show_pointer;
    /* F4 = 地址簿。CE 里的人一天要开无数次地址簿，给它一个跟 F2/F3 同级的键。 */
    if (ImGui::IsKeyPressed(ImGuiKey_F4)) g_app.show_track = !g_app.show_track;
    /* F5 = 内存查看（CE 里是 Ctrl+G / Memory Viewer 的入口）。 */
    if (ImGui::IsKeyPressed(ImGuiKey_F5)) g_app.show_view = !g_app.show_view;
    /* F1 = 收起/展开进程栏。与顶栏"进程 (F1)"按钮同一条路径，
     * 保证左栏被拖到 0 之后至少有两条明确回入口。 */
    if (ImGui::IsKeyPressed(ImGuiKey_F1)) {
        toggle_left_panel();
        save_layout();
    }

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::Begin("##root", nullptr, flags);

    draw_top_bar();
    ImGui::Separator();

    /* 搜索带占满整宽：它是"输入"，三栏是"浏览/操作"，把输入压在某一栏里只会让那一栏
     * 变矮。计数/翻页/显示上限已经搬进顶栏第 2 行（状态带），这里只剩搜索本身。 */
    draw_search_panel();
    ImGui::Separator();

    /* attach 成功后自动收起进程栏：换完目标，这一栏在接下来的搜索/改值流程里
     * 一直是死重，而收起后中列能多出 300px 给结果。人再点"进程 (F1)"就回来。 */
    if (g_app.target_pid != g_app.seen_target_pid) {
        g_app.seen_target_pid = g_app.target_pid;
        if (g_app.target_pid && g_app.left_w > 0.5f) {
            g_app.left_mem = g_app.left_w;
            g_app.left_w = 0.0f;
        }
    }

    const float sp = ImGui::GetStyle().ItemSpacing.x;
    const float sph = 6.0f; /* 分隔条厚度 */
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float avail_h = ImGui::GetContentRegionAvail().y;
    if (g_app.log_h > avail_h - 220.0f) g_app.log_h = (avail_h > 260.0f) ? avail_h - 220.0f : 0.0f;

    /* 三栏宽度：**必须在画任何子窗之前**把可用总宽量下来（画完一栏再取
     * GetContentRegionAvail() 会带上光标状态，实测把中列算宽、把右列推到窗外）。 */
    float left_w = g_app.left_w;
    float detail_w = g_app.detail_w;
    /* 窗口放不下时只压缩"有效宽度"，不改用户存的值（下次窗口变宽自动还原）。
     * 中列保底 240：地址 170 + 值 140 是固定宽，再窄 hex 列就没了。 */
    {
        float spare = avail_w - left_w - detail_w - sph * 2.0f - sp * 4.0f;
        if (spare < 240.0f) {
            float need = 240.0f - spare;
            const float cut_d = detail_w < need ? detail_w : need;
            detail_w -= cut_d;
            need -= cut_d;
            if (need > 0) left_w = (left_w > need) ? left_w - need : 0.0f;
        }
    }

    const ImVec2 p0 = ImGui::GetCursorPos(); /* 内容区左上角（窗口坐标） */
    const float content_h = avail_h - g_app.log_h - sph - sp * 2.0f;
    float x = p0.x;

    if (left_w > 0.5f) {
        ImGui::SetCursorPos(ImVec2(x, p0.y));
        ImGui::BeginChild("left", ImVec2(left_w, content_h), ImGuiChildFlags_None);
        draw_proc_panel();
        ImGui::EndChild();
        x += left_w + sp;
    }

    /* 中列宽度 = 总量 - 已占 - 后面还要占的分隔条与详情列 */
    const float mid_w =
        avail_w - (x - p0.x) - (sph + sp) - (detail_w > 0.5f ? detail_w + sp : 0.0f);
    ImGui::SetCursorPos(ImVec2(x, p0.y));
    splitter_v("##sp_left", &g_app.left_w, content_h, +1.0f, g_app.left_mem, 800.0f);
    x += sph + sp;

    ImGui::SetCursorPos(ImVec2(x, p0.y));
    ImGui::BeginChild("right", ImVec2(mid_w > 240.0f ? mid_w : 240.0f, content_h),
                      ImGuiChildFlags_None);
    draw_results();
    ImGui::EndChild();
    x += (mid_w > 240.0f ? mid_w : 240.0f) + sp;

    ImGui::SetCursorPos(ImVec2(x, p0.y));
    splitter_v("##sp_detail", &g_app.detail_w, content_h, -1.0f, g_app.detail_mem, 800.0f);
    x += sph + sp;

    /* 详情列画在结果表之后：hit_sel / 选中地址在 draw_results 里才更新，
     * 这样"选中"与按钮可用状态当帧就对得上（原先 draw_actions 在前，晚一帧）。 */
    if (detail_w > 0.5f) {
        ImGui::SetCursorPos(ImVec2(x, p0.y));
        ImGui::BeginChild("detail", ImVec2(detail_w, content_h), ImGuiChildFlags_None);
        draw_single_actions();
        ImGui::Separator();
        draw_batch_actions();
        ImGui::Separator();
        draw_result_tools();
        ImGui::EndChild();
    }

    /* 日志区：分隔条常驻（拖到 0 也还在），双击复位。 */
    float max_log = avail_h - 220.0f;
    if (max_log < 0.0f) max_log = 0.0f; /* 窗口极矮时别把上限算成负数 */
    ImGui::SetCursorPos(ImVec2(p0.x, p0.y + content_h + sp));
    splitter_h("##sp_log", &g_app.log_h, avail_w, 116.0f, max_log);
    if (g_app.log_h > 0.5f) draw_log(g_app.log_h);

    ImGui::End();

    /* 独立窗口要画在 root 之后：root 是 NoBringToFrontOnFocus 的全屏窗口，
     * 先画它再画这两个，它们才会浮在上面。 */
    draw_modules_window();
    draw_pointer_window();
    draw_track_window();
    draw_view_window();
    track_maybe_auto_refresh();
    view_maybe_auto_refresh();
    results_maybe_auto_refresh();
}

// ===========================================================================
// main
// ===========================================================================
static const char *g_font_loaded = "(none)";

static void load_fonts() {
    ImGuiIO &io = ImGui::GetIO();
    // 中文必须显式加载字体：imgui 内置的 ProggyClean 只有 ASCII，中文全是方块。
    // 字体文件优先用 build/ 下的副本（本机直接读 C:\Windows\Fonts 的 ttc 会失败）。
    const char *candidates[] = {
        "build\\msyh.ttc",
        "build\\Deng.ttf",
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\Deng.ttf",
        "C:\\Windows\\Fonts\\simfang.ttf",
    };

    // 字形范围用 Builder 手动构建：Latin 基础集 + 界面里出现的所有中文。
    // 不直接用 GetGlyphRangesChineseSimplifiedCommon()：imgui 1.93 下实测
    // 传这个指针 glyph 没被烘进图集，界面仍旧全是方块；Builder 这条路不依赖
    // 那个 API 的内部行为。ranges 必须 static —— AddFont 之后到 Build 之间
    // 才读它，局部变量会悬垂。
    static const char *UI_ZH =
        "连接重连未目标选择刷新进程列表过滤名值支持前缀区间用精确搜索模糊首次扫描"
        "然后改数再点变不增减撤销清空结果显示上限地址冻结解冻写入读批量前条选中"
        "无日志帮助中文字体位加载失败已断开始正在结果本页总数命中截断错误非法需"
        "要先格式例如当前可用驱动状态中请稍候成功恢复剩余元素个数字节内存地址"
        "进程名可读写匿名区域全部值是设置操作取消确认";
    static ImVector<ImWchar> ranges;
    if (ranges.empty()) {
        ImFontGlyphRangesBuilder b;
        b.AddRanges(io.Fonts->GetGlyphRangesDefault());
        // 再把"常用 2500 字"整段加进来：手写 UI_ZH 必然漏字（第一版就漏了
        // "模糊/首次/进程"里的字，界面上是方块）。2500 字 @17px 的图集约
        // 2048x2048，D3D11 完全吃得下。
        b.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        b.AddText(UI_ZH);
        b.BuildRanges(&ranges);
    }

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    for (const char *path : candidates) {
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        ImFont *f = io.Fonts->AddFontFromFileTTF(path, 17.0f, &cfg, ranges.Data);
        if (f) {
            g_font_loaded = path;
            printf("[字体] %s (glyph ranges=%d)\n", path, static_cast<int>(ranges.Size));
            return;
        }
    }
    io.Fonts->AddFontDefault();
    printf("[字体] 未找到中文字体，界面中文会显示为方块\n");
}

/* 无窗口模式（--track-add / --pointer-path）共用：建会话 + attach。
 * 失败时已经打印原因，调用方直接按退出码返回即可。 */
static bool headless_attach(int pid) {
    if (pid <= 0) {
        printf("需要 --pid <目标进程>\n");
        return false;
    }
    gg::server_config_t cfg;
    if (!load_config(&cfg)) return false;
    g_app.ai_context = false; /* 本进程没有界面，别让 AI 误判"界面在跑" */
    g_app.sess = std::make_unique<gg::session_t>(cfg);
    const tool_result_t at = call_tool(g_app.sess.get(), "memko_attach", json_t{{"pid", pid}});
    if (!at.ok) {
        printf("[attach] pid=%d 失败: %s\n", pid, err_text(at.err).c_str());
        return false;
    }
    g_app.target_pid = pid;
    g_app.target_name = at.data.value("name", std::string());
    printf("[attach] pid=%d %s\n", pid, g_app.target_name.c_str());
    return true;
}

int main(int argc, char **argv) {
    SetProcessDPIAware();

    // 命令行：--pid <n>  启动即 attach（省得每次在列表里找）；
    //         带上 --search 时再自动按当前值/类型搜一次，方便脚本化验证。
    int auto_pid = 0;
    int auto_page = 0;
    bool auto_search = false;
    bool auto_write_all = false; // 配合 --write-value；危险操作，见下方注释
    bool auto_analyze = false;   // --analyze：打开的指针窗口跑一次分析
    char auto_track_expr[160] = "";
    char auto_track_label[64] = "";
    int auto_track_type = 2;
    char auto_path_addr[64] = ""; /* --pointer-path：回溯到模块锚点并打印各条链 */
    int auto_path_save = -1;      /* --path-save N：把第 N 条链存进地址簿 */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--pid") && i + 1 < argc)
            auto_pid = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--page") && i + 1 < argc)
            auto_page = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--write-value") && i + 1 < argc)
            snprintf(g_app.write_input, sizeof(g_app.write_input), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--write-all"))
            auto_write_all = true;
        else if (!strcmp(argv[i], "--modules"))
            g_app.show_modules = true;
        else if (!strcmp(argv[i], "--track"))
            g_app.show_track = true;
        else if (!strcmp(argv[i], "--pointer"))
            g_app.show_pointer = true;
        else if (!strcmp(argv[i], "--ptr-addr") && i + 1 < argc) {
            snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "%s", argv[++i]);
            g_app.show_pointer = true;
        } else if (!strcmp(argv[i], "--analyze"))
            auto_analyze = true;
        else if (!strcmp(argv[i], "--track-add") && i + 1 < argc)
            snprintf(auto_track_expr, sizeof(auto_track_expr), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--track-label") && i + 1 < argc)
            snprintf(auto_track_label, sizeof(auto_track_label), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--track-type") && i + 1 < argc) {
            for (int t = 0; t < static_cast<int>(sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0])); t++)
                if (!strcmp(argv[i + 1], TYPE_NAMES[t])) {
                    auto_track_type = t;
                    break;
                }
            i++;
        } else if (!strcmp(argv[i], "--search"))
            auto_search = true;
        else if (!strcmp(argv[i], "--pointer-path") && i + 1 < argc)
            snprintf(auto_path_addr, sizeof(auto_path_addr), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--path-depth") && i + 1 < argc)
            g_app.pp_depth = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--path-lookback") && i + 1 < argc)
            g_app.pp_lookback = static_cast<int>(strtol(argv[++i], nullptr, 0));
        else if (!strcmp(argv[i], "--path-module") && i + 1 < argc)
            snprintf(g_app.pp_module, sizeof(g_app.pp_module), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--path-type") && i + 1 < argc)
            g_app.pp_type_idx = !strcmp(argv[i + 1], "dword") ? 1 : 0;
        else if (!strcmp(argv[i], "--path-save") && i + 1 < argc)
            auto_path_save = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--value") && i + 1 < argc)
            snprintf(g_app.value_input, sizeof(g_app.value_input), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--type") && i + 1 < argc) {
            for (int t = 0; t < static_cast<int>(sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0])); t++)
                if (!strcmp(argv[i + 1], TYPE_NAMES[t])) {
                    g_app.type_idx = t;
                    break;
                }
            i++;
        }
    }

    /* --pointer-path：回溯到模块锚点，打印每条链拼出的地址表达式；配合
     * --path-save N 直接把第 N 条存进地址簿。与 --track-add 同理：F3 的
     * 「回溯到模块 → 入簿」是 GUI 操作，回归验证要能不开窗口跑。 */
    if (auto_path_addr[0]) {
        if (!headless_attach(auto_pid)) {
            fflush(stdout);
            return 2;
        }
        /* 先把现有地址簿读进来：无窗口模式也要"在真簿子上操作"。
         * 不读的话 track_save 会拿一条记录覆盖掉用户攒的整本簿子。 */
        track_load();
        pp_job_t j;
        snprintf(j.addr, sizeof(j.addr), "%s", auto_path_addr);
        snprintf(j.module, sizeof(j.module), "%s", g_app.pp_module);
        snprintf(j.type, sizeof(j.type), "%s", g_app.pp_type_idx == 0 ? "qword" : "dword");
        j.depth = g_app.pp_depth < 1 ? 1 : (g_app.pp_depth > 6 ? 6 : g_app.pp_depth);
        int lb = g_app.pp_lookback;
        j.lookback = lb < 0 ? 0 : (lb > 0x10000 ? 0x10000 : lb);
        exec_pointer_path(g_app.sess.get(), &j);
        apply_pointer_path(&j);
        for (size_t i = 0; i < g_app.pp_chains.size(); i++) {
            const ptr_path_row_t &c = g_app.pp_chains[i];
            printf("[chain] %zu module=%s+0x%llx depth=%d expr=%s\n", i,
                   c.module.empty() ? "(none)" : c.module.c_str(),
                   static_cast<unsigned long long>(c.module_offset), c.depth, pp_expr(c).c_str());
        }
        if (auto_path_save >= 0) {
            if (auto_path_save < static_cast<int>(g_app.pp_chains.size())) {
                pp_save_to_track(g_app.pp_chains[static_cast<size_t>(auto_path_save)]);
                for (size_t i = 0; i < g_app.tracks.size(); i++) {
                    const track_row_t &t = g_app.tracks[i];
                    printf("[row] expr=%s addr=%s value=%s ok=%d%s%s\n", t.expr, t.addr_hex.c_str(),
                           t.value, t.ok ? 1 : 0, t.err[0] ? " err=" : "", t.err);
                }
            } else {
                printf("[path] --path-save %d 越界（共 %zu 条）\n", auto_path_save,
                       g_app.pp_chains.size());
            }
        }
        fflush(stdout);
        return g_app.pp_chains.empty() ? 1 : 0;
    }

    /* --track-add：把一条地址 / 指针链表达式加进地址簿，打印解析结果后退出。
     * 为什么留这个入口：地址簿的添加入口是 GUI 操作，脚本点不到；链条目的解析
     * （模块基址 + 解引用）是这里最容易错的一段，回归时必须能自动化验证。
     * 不建窗口、不写 context.json —— 本进程不是"界面在跑"，别让 AI 误判。 */
    if (auto_track_expr[0]) {
        if (!headless_attach(auto_pid)) {
            fflush(stdout);
            return 2;
        }
        /* 同 --pointer-path：先读现有簿子，否则 track_save 会把整本覆盖成这一条 */
        track_load();
        track_add_expr(auto_track_expr, auto_track_label, auto_track_type);
        for (size_t i = 0; i < g_app.tracks.size(); i++) {
            const track_row_t &t = g_app.tracks[i];
            printf("[row] expr=%s addr=%s type=%s value=%s ok=%d%s%s\n", t.expr,
                   t.addr_hex.empty() ? "-" : t.addr_hex.c_str(), TYPE_NAMES[t.type_idx], t.value,
                   t.ok ? 1 : 0, t.err[0] ? " err=" : "", t.err);
        }
        fflush(stdout);
        return g_app.tracks.empty() ? 1 : 0;
    }

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, wnd_proc, 0L,      0L,       GetModuleHandle(nullptr),
                      nullptr,    nullptr,    nullptr,  nullptr, L"GG-UI", nullptr};
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(wc.lpszClassName, L"GG-UI — 内存搜索", WS_OVERLAPPEDWINDOW, 80, 60,
                                1280, 820, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        printf("CreateWindow failed\n");
        return 1;
    }
    if (!create_device_d3d(hwnd)) {
        cleanup_device_d3d();
        ::DestroyWindow(hwnd);
        printf("D3D11 init failed\n");
        return 1;
    }
    ::ShowWindow(hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = "memko-ui.ini"; // 窗口布局落盘，下次启动保持
    load_layout();                   // 自绘分隔条的宽高（独立小文件，见 LAYOUT_PATH）
    track_load();                    // 地址簿内容（memko-ui.track，一行一条）
    ImGui::StyleColorsDark();
    load_fonts();
    {
        char title[512];
        const int n = static_cast<int>(io.Fonts->Fonts.Size);
        snprintf(title, sizeof(title), "GG-UI - font=%s nfonts=%d", g_font_loaded, n);
        SetWindowTextA(hwnd, title);
    }

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // 启动就尝试一次连接：adb forward + wire 握手约 1~2s，失败也只是显示"未连接"，
    // 用户可以再点"连接 / 重连"。省掉每次开程序都要点一下。
    do_connect();
    if (auto_pid > 0) {
        attach_pid(auto_pid);
        if (auto_search) do_exact_search();
    }
    // --page N：搜索后直接跳到第 N 页（0 = 第一页）。给脚本和截图验证用，
    // 手点翻页和这条路走的是同一个 refresh_results。
    if (auto_page > 0 && g_app.hit_total > 0) {
        g_app.page_offset = static_cast<int64_t>(auto_page) * g_app.page_limit;
        refresh_results(g_app.page_limit);
    }
    // --write-all：把当前页前 N 条批量改成 --write-value 给的值。
    // **危险**：绕过界面的二次确认，直接写。只给靶场和脚本用 ——
    // 对真实进程批量改内存前，先用界面上那个红色确认按钮走一遍更稳。
    if (auto_write_all && g_app.write_input[0]) do_write_all();

    /* --analyze：给了 --ptr-addr 就解析符号 + 追指针链；没给就退化成"扫谁指向
     * 当前结果集"。两者都没有时只开窗口不动作，不做无意义的空调用。 */
    if (auto_analyze) {
        g_app.show_pointer = true;
        if (g_app.ptr_addr[0]) {
            do_resolve_symbol();
            do_pointer_chain();
        } else if (g_app.hit_total > 0) {
            do_pointer_scan();
        }
    }

    bool done = false;
    while (!done) {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        if (g_resize) {
            cleanup_render_target();
            g_pSwapChain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
            create_render_target();
            g_resize = false;
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        g_runner.drain_completed(); /* worker 完成的任务在此刻应用到 g_app（UI 线程） */
        ui_tick();                  /* 与 AI 的联动：心跳 / 取指令 / 跟随外部结果集变化 */
        draw_ui();
        ImGui::Render();

        const ImVec4 clear(0.08f, 0.08f, 0.09f, 1.0f);
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView,
                                                   reinterpret_cast<const float *>(&clear));
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0);
    }

    /* 先停 worker：正在跑的任务等它跑完，没开始的丢弃（窗口马上要销毁，
     * apply 已无意义）。必须在 imgui/D3D 清理之前 —— 任务还引用着 g_app.sess。 */
    g_runner.shutdown();

    save_layout(); /* 自绘分隔条的宽高：拖拽结束已存过一次，退出再存一次兜住"没拖过"的情况 */

    // 标记为已关闭而不是删文件：AI 那边 memko_context 仍能看到"人最后在搜什么"，
    // 只是 running=false（shared_ctx::ui_alive 会先看 closed）。
    if (g_app.ai_context) {
        json_t c;
        if (gg::ctx::load(&c)) {
            c["closed"] = true;
            c["ts"] = gg::ctx::now_secs();
            gg::ctx::save(c);
        }
        gg::ctx::remove_file(gg::ctx::cmd_path());
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanup_device_d3d();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
