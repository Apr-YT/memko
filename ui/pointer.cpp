#include "pointer.h"

#include "app_state.h"
#include "tool_layer.h"
#include "track.h"
#include "ai_link.h"
#include "imgui.h"


// ===========================================================================
// 模块与指针分析
//
// 这两块原本只能通过 MCP 工具做（要拼 JSON 看返回），但"搜到值 -> 找谁指向它
// -> 追到模块基址"是最高频的一条链，放在 UI 里能省掉大量手工。
// 做成独立窗口而不是塞进主布局：主布局已经排满，这两个面板也是"需要时才开"。
// ===========================================================================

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
void do_resolve_symbol() {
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
void do_pointer_chain() {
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
void do_pointer_scan() {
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

void exec_pointer_path(gg::session_t *sess, pp_job_t *j) {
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

void pp_save_to_track(const ptr_path_row_t &c); /* 定义在下面（apply 要用） */

/* agentd 回的 offset 是 "+24"/"-32" 这种带符号十进制；nodes 的 addr/value 是十六进制。
 * 字段名以 agentd/cmd_analyze.c::h_pointer_path 为准：
 *   {chains:[{depth, module, anchor, module_offset, expr, nodes:[{addr,value,offset}]}], ...}
 *
 * 一个必须纠正的细节：agentd 的 module_offset 是"锚点 - 该映射段起点"，而锚点
 * 常常落在 .data/.bss —— 段起点比模块基址高出整个 LOAD 偏移，直接拿它拼
 * "模块+偏移"会整条链跑偏。所以这里用 anchor 减模块基址重算；模块列表拿不到时
 * 保留段内偏移并把 offset_exact 置 false（UI 标红、拒绝入簿），不静默存一条歪链。 */
void apply_pointer_path(pp_job_t *j) {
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
std::string pp_expr(const ptr_path_row_t &c) {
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
void pp_save_to_track(const ptr_path_row_t &c) {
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
void post_path_for_addr(uint64_t addr, bool autosave) {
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

void draw_modules_window() {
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

void draw_pointer_window() {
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

