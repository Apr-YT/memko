#include "view.h"

#include "app_state.h"
#include "tool_layer.h"
#include "imgui.h"

// ===========================================================================
// 内存查看（F5）
// ===========================================================================
/* memko_view_memory 一次就能把 addr 起的 N 个元素按类型解析好，还替我们算好
 * pointer 的映射标注（设备端用一次 process_maps）。所以这一版不自己拼字节：
 * 只做"看一段 + 跟随指针"，hex dump 与反汇编留给以后。
 * 元素个数上限 512 是设备端硬顶（schema 同值），这里也夹住，避免请求被拒。 */
static const char *VIEW_ETYPES[] = {"int32", "float32", "pointer"};

void do_view() {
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
void view_maybe_auto_refresh() {
    if (!g_app.view_auto || !g_app.show_view || !g_app.sess) return;
    if (g_app.view_els.empty() || g_app.target_pid == 0) return;
    if (g_runner.busy()) return;
    const double now = ImGui::GetTime();
    if (now - g_app.view_t < 1.0) return;
    g_app.view_t = now;
    do_view();
}

void draw_view_window() {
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
