#include "batch.h"

#include "app_state.h"
#include "tool_layer.h"
#include "search.h"
#include "ai_link.h"
#include "imgui.h"
#include <memory>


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
void post_freeze_all() {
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
void do_export(bool csv) {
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
void do_copy_addrs() {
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
void do_write_all() {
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
void post_write_all() {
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
