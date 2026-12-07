#include "session.h"

#include <fstream>
#include <memory>
#include "app_state.h"
#include "tool_layer.h"
#include "ai_link.h"


// ===========================================================================
// 业务
// ===========================================================================
bool load_config(gg::server_config_t *cfg) {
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
void refresh_procs() {
    if (!g_app.sess) return;
    procs_job_t j;
    exec_refresh_procs(g_app.sess.get(), &j);
    apply_refresh_procs(&j);
}
void post_refresh_procs() {
    if (!g_app.sess) return;
    auto j = std::make_shared<procs_job_t>();
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "刷新进程列表", [sess, j] { exec_refresh_procs(sess, j.get()); },
        [j] { apply_refresh_procs(j.get()); });
}

void refresh_procs();
void post_refresh_procs();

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
void do_connect() {
    gg::server_config_t cfg;
    if (!load_config(&cfg)) return;
    connect_job_t j;
    exec_connect(cfg, &j);
    apply_connect(&j);
}
void post_connect() {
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
void attach_pid(int pid) {
    if (!g_app.sess || pid <= 0) return;
    attach_job_t j;
    j.pid = pid;
    exec_attach(g_app.sess.get(), &j);
    apply_attach(&j);
}
void post_attach(int pid) {
    if (!g_app.sess || pid <= 0) return;
    auto j = std::make_shared<attach_job_t>();
    j->pid = pid;
    gg::session_t *sess = g_app.sess.get();
    g_runner.post(
        "attach 进程", [sess, j] { exec_attach(sess, j.get()); }, [j] { apply_attach(j.get()); });
}
