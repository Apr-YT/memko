#include "gui.h"

#include "app_state.h"
#include "conn.h"
#include "search.h"
#include "track.h"
#include "view.h"
#include "batch.h"
#include "pointer.h"
#include "ai_link.h"
#include "tool_layer.h"
#include "shared_ctx.h"
#include "imgui.h"
#include "wire_protocol.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>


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

void save_layout() {
    FILE *f = fopen(LAYOUT_PATH, "w");
    if (!f) return;
    fprintf(f, "left %.1f\n", g_app.left_w);
    fprintf(f, "detail %.1f\n", g_app.detail_w);
    fprintf(f, "log %.1f\n", g_app.log_h);
    fclose(f);
}

void load_layout() {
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

/* ===========================================================================
 * 驱动通道状态与一键重连
 *
 * 这一层只做"如实反映 + 人手触发重建"，不做自愈：通道掉了 agentd 自己的
 * driver_retry_loop 会在锁内按退避重试，界面重连按钮只是给人一个不等退避、
 * 当场重试的口子。慢操作一律走 g_runner：run 在 worker 线程只 call_tool + 写
 * job 自己的结构，apply 回到 UI 线程才允许改 g_app / logf / ui_publish。
 *
 * 字段名不对称（本模块最容易踩的坑）：DEVICE_INFO 回的是 drv_state /
 * drv_state_str；KERNEL_STATUS 回的是 state / state_str /（本次重连成功时）
 * reconnected。conn.cpp 用前者，这里两条 kernel_status 路径必须读后者，
 * 照抄字段名会拿到空值、状态一直显示未知。
 *
 * 下面的记账状态都是本文件私有：跨编译单元无人需要，按拆分契约留 static，
 * 不进 app_state.h（那是集成才动的文件）。
 * =========================================================================== */

/* 重连 job 在飞：按钮防重入。g_runner.busy() 挡排队，这个 bool 挡"同一通道
 * 重复点"——busy 在 job 入队后即真，重连语义上仍属于本次重连，单独记账。 */
static bool g_drv_reconnecting = false;
/* 被动状态刷新上次投递时间（秒，ImGui 时钟）。 */
static double g_drv_status_t = 0.0;
/* 最近一次重连的上屏结果/原因：成功只存成功标记，失败存完整原因（tooltip 与
 * 日志也读它；顶栏内联展示才做 UTF-8 截断）。 */
static std::string g_drv_note_text;
static bool g_drv_note_ok = false;
static double g_drv_note_t = 0.0;

/* 状态颜色集中在这一处：指示与上屏都由状态码取色。不许在绘制处写死绿色——
 * 通道不可用/未知时亮绿，等于界面在说谎。 */
static ImVec4 drv_state_color(int state) {
    if (state == ST_DRIVER) return ImVec4(0.35f, 0.85f, 0.4f, 1.0f);
    if (state == ST_UNAVAILABLE) return ImVec4(0.95f, 0.55f, 0.3f, 1.0f);
    return ImVec4(0.6f, 0.6f, 0.6f, 1.0f);
}

/* 按字节预算截断，并回退到完整 UTF-8 字符边界：直接截 60 字节可能把一个
 * 中文的尾半个字节切下来，贴到界面上就是乱码。 */
static std::string drv_utf8_truncate(const std::string &s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    return s.substr(0, cut) + "…";
}

/* 状态点 tooltip：状态码含义 + 最近一次重连结果。最近一次为空就只写含义。 */
static void drv_status_tooltip() {
    std::string tip;
    if (g_app.driver_state == ST_DRIVER) {
        tip = "内核驱动通道可用（KO 已挂载并通过自检）";
    } else if (g_app.driver_state == ST_UNAVAILABLE) {
        tip = "通道不可用：KO 未加载、驱动节点丢失或自检未过";
    } else {
        tip = "状态未知";
    }
    if (!g_drv_note_text.empty()) {
        tip += "\n最近重连: ";
        tip += g_drv_note_ok ? "成功" : "失败 —— " + g_drv_note_text;
    }
    ImGui::SetTooltip("%s", tip.c_str());
}

struct drv_reconnect_job_t {
    tool_result_t tr;
};

static void exec_drv_reconnect(gg::session_t *sess, drv_reconnect_job_t *j) {
    /* op 只认 "reconnect"：PC 侧 tool_kernel_status 对其它值直接 fail；
     * agentd 侧按 close → attach → self-test → anon fd 存活检查重建通道。 */
    j->tr = call_tool(sess, "memko_kernel_status", json_t{{"op", "reconnect"}});
}

static void apply_drv_reconnect(drv_reconnect_job_t *j) {
    g_drv_reconnecting = false;
    if (!j->tr.ok) {
        /* 失败不改 driver_state：旧状态是我们最后一次如实知道的样子，改成
         * "不可用"或清空都会让指示变成猜测。原因原样落日志 + 上屏，不许静默。 */
        g_drv_note_text = j->tr.err;
        g_drv_note_ok = false;
        g_drv_note_t = ImGui::GetTime();
        logf("[驱动] 重连失败: %s", j->tr.err.c_str());
        return;
    }
    /* 读 state / state_str（不是 drv_state / drv_state_str，见文件头注释）。 */
    g_app.driver_state = j->tr.data.value("state", g_app.driver_state);
    g_app.status = j->tr.data.value("state_str", g_app.status);
    g_drv_note_text = "重连成功";
    g_drv_note_ok = true;
    g_drv_note_t = ImGui::GetTime();
    logf("[驱动] 重连成功 state=%d (%s)", g_app.driver_state, g_app.status.c_str());
    ui_publish("driver_reconnect");
}

static void post_drv_reconnect() {
    if (!g_app.sess || g_drv_reconnecting || g_runner.busy()) return;
    g_drv_reconnecting = true;
    logf("[驱动] 正在重连通道 …");
    auto j = std::make_shared<drv_reconnect_job_t>();
    gg::session_t *sess = g_app.sess.get();
    const bool queued = g_runner.post(
        "驱动重连", [sess, j] { exec_drv_reconnect(sess, j.get()); },
        [j] { apply_drv_reconnect(j.get()); });
    /* runner 关停后 post 直接拒绝：把防重入标志退回，别永久卡住按钮。 */
    if (!queued) g_drv_reconnecting = false;
}

struct drv_status_job_t {
    tool_result_t tr;
};

static void exec_drv_status(gg::session_t *sess, drv_status_job_t *j) {
    /* 不带 op：agentd fast-path 只读当前状态，不触发重建。 */
    j->tr = call_tool(sess, "memko_kernel_status", json_t::object());
}

static void apply_drv_status(drv_status_job_t *j) {
    if (!j->tr.ok) return; /* 轮询失败不刷屏、不改旧状态，下一轮再试。 */
    const int state = j->tr.data.value("state", g_app.driver_state);
    const std::string state_str = j->tr.data.value("state_str", g_app.status);
    /* 变了才更新并写日志：每 3 秒一轮，状态没变也写一行会把有用日志顶掉。 */
    if (state != g_app.driver_state || state_str != g_app.status) {
        g_app.driver_state = state;
        g_app.status = state_str;
        logf("[驱动] 通道状态变化: state=%d (%s)", state, state_str.c_str());
    }
}

/* 每 3 秒一次的被动状态核对：条件与结果集跟随同款——已连接、有会话、worker
 * 空闲、不在重连中。跳过时不动时间戳，job 一结束下一帧立刻补一轮。 */
static void drv_maybe_poll_status() {
    if (!g_app.connected || !g_app.sess || g_runner.busy() || g_drv_reconnecting) return;
    const double now = ImGui::GetTime();
    if (now - g_drv_status_t < 3.0) return;
    g_drv_status_t = now;
    auto j = std::make_shared<drv_status_job_t>();
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "通道状态", [sess, j] { exec_drv_status(sess, j.get()); },
        [j] { apply_drv_status(j.get()); });
}

static void draw_top_bar() {
    ImGui::TextUnformatted("GG-UI");
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::BeginDisabled(g_runner.busy());
    if (ImGui::Button("连接设备")) post_connect();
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
        const ImVec4 col = drv_state_color(g_app.driver_state);
        const std::string shown = g_app.status.empty()
                                      ? (g_app.driver_state == ST_UNAVAILABLE ? "unavailable"
                                         : g_app.driver_state == ST_DRIVER    ? "driver"
                                                                              : "未知")
                                      : g_app.status;
        ImGui::TextColored(col, "● %s", shown.c_str());
        if (ImGui::IsItemHovered()) drv_status_tooltip();

        /* 重连驱动只在已连接时出现；紧跟状态文字，放不下就折到下一行。 */
        same_line_or_wrap(100.0f);
        {
            const bool normal = g_app.driver_state == ST_DRIVER;
            ImGui::BeginDisabled(g_drv_reconnecting || g_runner.busy() || normal);
            if (ImGui::Button(g_drv_reconnecting ? "重连中…" : "重连驱动")) post_drv_reconnect();
            ImGui::EndDisabled();
            if (normal && ImGui::IsItemHovered()) ImGui::SetTooltip("通道正常，无需重连");
        }
        if (g_app.driver_state == ST_UNAVAILABLE) {
            same_line_or_wrap(220.0f);
            ImGui::TextDisabled("通道不可用，点「重连驱动」");
        }

        /* 重连结果上屏：成功亮 5 秒绿，失败亮 12 秒红；长原因内联截断，
         * 完整原因留在状态点 tooltip 与日志里。 */
        if (!g_drv_note_text.empty()) {
            const double age = ImGui::GetTime() - g_drv_note_t;
            const double ttl = g_drv_note_ok ? 5.0 : 12.0;
            if (age < ttl) {
                same_line_or_wrap(280.0f);
                if (g_drv_note_ok) {
                    ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.4f, 1.0f), "重连成功");
                } else {
                    ImGui::TextColored(ImVec4(0.9f, 0.4f, 0.35f, 1.0f), "重连失败: %s",
                                       drv_utf8_truncate(g_drv_note_text, 60).c_str());
                }
            }
        }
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

void draw_ui() {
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
    drv_maybe_poll_status();
}
