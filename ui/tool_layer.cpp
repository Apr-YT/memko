#include "tool_layer.h"

#include <cstdlib>
#include <cstring>
#include "app_state.h"


// ===========================================================================
// 工具层：session_t::call_tool 返回 MCP 包装 {content:[{text:"<json>"}],isError}
// ===========================================================================

tool_result_t call_tool(gg::session_t *sess, const char *name, const json_t &args) {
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

/* 原始位模式 → 可读值。GET_RESULTS 的 value 是 u64 十进制的**原始位**（agentd 一律
 * %llu 输出），float 1.0 到了这里就是 1065353216 —— 必须按结果集类型重解释，
 * 否则界面上看到的"值"根本不是内存里那个浮点数。整型原样返回。 */
std::string format_bits(const std::string &raw, int type_idx) {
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

int type_idx_from_name(const std::string &s) {
    for (int i = 0; i < 6; i++)
        if (s == TYPE_NAMES[i]) return i;
    return -1;
}

bool parse_num(const char *s, uint64_t *out) {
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
bool value_syntax_ok(const char *s, int type_idx) {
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
