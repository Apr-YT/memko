#include "ai_link.h"

#include "app_state.h"
#include "tool_layer.h"
#include "shared_ctx.h"
#include <windows.h>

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
