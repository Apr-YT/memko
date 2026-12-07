#include "ai_link.h"

#include "app_state.h"
#include "tool_layer.h"
#include "session.h"
#include "search.h"
#include "batch.h"
#include "../server/shared_ctx.h"
#include "imgui.h"
#include <memory>
#include <string>
#include <windows.h>


// ===========================================================================
// 与 AI 的联动
//
// agentd 的 g_eng 是全局的，所以「我在这边搜」和「AI 在那边搜」用的是同一份
// 结果集。要补的只是"对方在干什么"，走 build/gg-shared/ 下的两个文件：
//
//   context.json  ← 我写（attach / 搜索 / 选中 / 每 400ms 心跳）
//   cmd.json      → 我读（AI 下发的动作，执行完删除并回 cmd_result.json）
// ===========================================================================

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

void ui_tick() {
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

