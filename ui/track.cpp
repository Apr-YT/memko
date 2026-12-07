#include "track.h"

#include "app_state.h"
#include "tool_layer.h"
#include "search.h"
#include "view.h"
#include "ai_link.h"
#include "imgui.h"
#include <cstdio>
#include <cstring>


// ===========================================================================
// 地址簿（F4）—— CE 的 address list
// ===========================================================================
/* 复制到剪贴板统一走这里：imgui 的 SetClipboardText 由 Win32 后端落成
 * CF_UNICODETEXT，比自己开 OpenClipboard + GlobalAlloc 那套样板短，
 * 也不会因为别的进程占着剪贴板而静默失败。 */
void copy_text(const std::string &s) {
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
bool expr_is_plain_addr(const std::string &expr) {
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

void take_modules_json(const json_t &data) {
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
bool load_modules_sync() {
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
std::string err_text(const std::string &err) {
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
bool resolve_addr_expr(const std::string &expr_in, uint64_t *out_addr, std::string *err) {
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

void track_save() {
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

void track_load() {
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

int track_find(uint64_t addr) {
    for (size_t i = 0; i < g_app.tracks.size(); i++)
        if (g_app.tracks[i].addr == addr) return static_cast<int>(i);
    return -1;
}

static int track_find_expr(const std::string &expr) {
    for (size_t i = 0; i < g_app.tracks.size(); i++)
        if (expr == g_app.tracks[i].expr) return static_cast<int>(i);
    return -1;
}

bool track_read_one(int idx); /* 定义在下面；入簿后要立刻读一次 */

void track_add(uint64_t addr, const char *label, int type_idx, const char *value,
                      const char *expr ) {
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
void track_add_expr(const char *expr_in, const char *label, int type_idx) {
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
void add_page_to_track(int n) {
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
bool track_read_one(int idx) {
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
    for (size_t k = 0; k < cnt; k++) track_read_one(static_cast<int>((g_track_cursor + k) % total));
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


/* 自动刷新：只在窗口开着、连着、没有长任务在跑时，每 500ms 刷一批。
 * 放在这里而不是 draw 里，是为了让"什么时候不发请求"只有一处判断。 */
void track_maybe_auto_refresh() {
    if (!g_app.track_auto || !g_app.show_track || !g_app.sess) return;
    if (g_app.tracks.empty() || g_app.target_pid == 0) return;
    if (g_runner.busy()) return;
    const double now = ImGui::GetTime();
    if (now - g_app.t_track < 0.5) return;
    g_app.t_track = now;
    track_refresh_slice(8);
}

// ===========================================================================
// 地址簿窗口（F4）
// ===========================================================================
/* 布局刻意做成"每行自包含"：标签 / 地址 / 类型 / 当前值 / 冻结 / 写入，
 * 一行内就能完成 CE 里最常用的三个动作（改值、冻结、删）。跨视图的跳转放行右键，
 * 因为一行已经 6 个控件，再塞按钮就挤不下了。
 * 每行 PushID(i) 是必须的：ImGui 的控件 ID 由"窗口 + ID 栈"决定，
 * 不加就会让 64 行的同名输入框互相抢焦点。 */
void draw_track_window() {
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
