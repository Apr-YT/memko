#include "search.h"

#include "app_state.h"
#include "tool_layer.h"
#include "ai_link.h"
#include "imgui.h"
#include <map>


void refresh_results(int limit, bool quiet) {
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
void do_exact_search() {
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
void post_exact_search() {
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
void do_range_search() {
    if (!g_app.sess || g_app.target_pid == 0) {
        logf("[区间] 先 attach 进程");
        return;
    }
    search_job_t j;
    if (!fill_range_job(&j)) return;
    exec_range_search(g_app.sess.get(), &j);
    apply_range_search(&j);
}
void post_range_search() {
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
void do_unknown_init() {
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
void post_unknown_init() {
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
void do_refine(const char *op) {
    if (!g_app.sess) return;
    search_job_t j;
    j.refine_op = op;
    exec_refine(g_app.sess.get(), &j);
    apply_refine(&j);
}
void post_refine(const char *op) {
    if (!g_app.sess) return;
    auto j = std::make_shared<search_job_t>();
    j->refine_op = op;
    gg::session_t *sess = g_app.sess.get();
    char label[64];
    snprintf(label, sizeof(label), "再次扫描(%s)", op);
    g_runner.post(label, [sess, j] { exec_refine(sess, j.get()); }, [j] { apply_refine(j.get()); });
}

void do_undo() {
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

void do_clear() {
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

void do_read_one(uint64_t addr) {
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

void do_write(uint64_t addr) {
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

void do_freeze(uint64_t addr, const char *val) {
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

void do_unfreeze(uint64_t addr) {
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

/* 结果页自动刷新：CE 看"值在变"就是靠反复读。1 秒一次整页现场读，
 * 页大时是每秒 N 次 memcpy，所以默认关、由用户勾选；跑长任务时让路（
 * 搜索一旦开始，结果集马上换，这时读到的旧页没有意义）。 */
void results_maybe_auto_refresh() {
    if (!g_app.auto_results || !g_app.sess || g_app.target_pid == 0) return;
    if (g_app.hits.empty() || g_runner.busy()) return;
    const double now = ImGui::GetTime();
    if (now - g_app.t_results < 1.0) return;
    g_app.t_results = now;
    refresh_results(g_app.page_limit, /*quiet=*/true);
}
