// session.cpp — MCP 工具实现（薄代理 → agentd）
// 工具数量不在这里写死：以 schema.cpp::build() 为准，由
// tests/unit/check_dispatch_consistency.py 交叉校验（写死数字必然漂移）。
//
// 分发查表 TOOLS（每项 {name, fn, write_op}）：safe_mode 的写拦截读 write_op
// 字段，不再维护一份硬编码名字集合。
#include "session.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "shared_ctx.h"

#ifdef _WIN32
#include <process.h>
#define GG_GETPID() _getpid()
#else
#include <unistd.h>
#define GG_GETPID() getpid()
#endif

#ifdef _WIN32
#include <direct.h>
#define GG_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define GG_MKDIR(p) ::mkdir((p), 0755)
#endif

namespace gg {

// save_to 的落盘路径收敛：只接受 export_dir 下的相对路径。
// 拒绝绝对路径、盘符、以及任何 `..` 段 —— 否则 MCP 工具调用方可以让服务端
// 覆盖任意可写文件（配置、密钥、其它工程源码）。
static bool resolve_save_path(const std::string &raw, const std::string &root, std::string *out) {
    if (raw.empty() || raw.size() > 512) return false;
    if (raw.find('\0') != std::string::npos) return false;
    if (raw[0] == '/' || raw[0] == '\\') return false;    // 绝对路径
    if (raw.size() >= 2 && raw[1] == ':') return false;   // 盘符
    if (raw.find(':') != std::string::npos) return false; // 备用数据流 / 盘符变体

    std::vector<std::string> parts;
    std::string cur;
    for (char c : raw) {
        if (c == '/' || c == '\\') {
            if (cur.empty()) return false; // 连续分隔符 / 空段
            parts.push_back(cur);
            cur.clear();
        } else {
            if (static_cast<unsigned char>(c) < 0x20) return false; // 控制字符
            cur += c;
        }
    }
    if (!cur.empty()) parts.push_back(cur);
    if (parts.empty()) return false;
    for (const auto &p : parts) {
        if (p == "." || p == "..") return false; // 目录穿越
    }

    const std::string base = root.empty() ? std::string("exports") : root;
    // 根目录本身不允许越出（配置里如果写了绝对路径那就按绝对路径建根，但工具侧只能相对它）
    std::string full = base;
    if (!full.empty() && full.back() != '/' && full.back() != '\\') full += '/';
    for (size_t i = 0; i < parts.size(); i++) {
        if (i) full += '/';
        full += parts[i];
    }
    *out = full;
    return true;
}

// 逐级创建目录（父目录部分，不含文件名）
static void ensure_parent_dirs(const std::string &path) {
    size_t pos = 0;
    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        std::string sub = path.substr(0, pos);
        if (!sub.empty()) GG_MKDIR(sub.c_str());
    }
}

// 地址参数统一解析：接受 JSON 整数或数字字符串。必须统一 —— JSON number 是 double，
// 超过 2^53 的地址会被序列化成科学计数法，agentd 侧 strtoull 失败后静默当 0，
// 表现成"读不到"而不是"地址错了"。统一转 "0x..." 下行可彻底避免。
static bool parse_addr(const json_t &v, uint64_t *out) {
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        char *end = nullptr;
        errno = 0;
        /* strtoull 接受前导 '-' 并做模运算：'-1' → 0xFFFFFFFFFFFFFFFF，且不设 ERANGE。
         * 不拦的话，写错的负地址会被当成一个巨大的合法地址去读。 */
        size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i < s.size() && s[i] == '-') return false;
        unsigned long long a = strtoull(s.c_str(), &end, 0);
        if (end == s.c_str() || *end != '\0' || errno == ERANGE) return false;
        *out = static_cast<uint64_t>(a);
        return true;
    }
    if (v.is_number_unsigned()) {
        *out = v.get<uint64_t>();
        return true;
    }
    if (v.is_number_integer()) {
        long long n = v.get<long long>();
        if (n < 0) return false;
        *out = static_cast<uint64_t>(n);
        return true;
    }
    return false;
}

// 长度参数统一解析：缺省用 def，显式值必须是 1..maxv 的整数。
// 旧实现对 len 不做任何检查：传字符串会抛 json_t 异常被吞成 -32603，
// 传 0 或负数则被静默改成默认值 —— 两者都让调用方看不出是自己参数错了。
static bool parse_len(const json_t &v, long long def, long long maxv, long long *out) {
    long long n = def;
    if (!v.is_null()) {
        if (v.is_number_integer()) {
            n = v.get<long long>();
        } else if (v.is_string()) {
            const std::string s = v.get<std::string>();
            char *end = nullptr;
            errno = 0;
            long long t = strtoll(s.c_str(), &end, 0);
            if (end == s.c_str() || *end != '\0' || errno == ERANGE) return false;
            n = t;
        } else {
            return false;
        }
    }
    if (n <= 0 || n > maxv) return false;
    *out = n;
    return true;
}

// force 参数：只接受 0/1（bool / 整数 / 数字字符串）。
// 旧写法 a["force"].get<int>() 在传 "1"/true/null 时会抛 json_t::type_error，
// 被协议层统一吞成 -32603 Internal error —— 明明是参数错，却报成服务端故障。
static bool parse_flag01(const json_t &v, int *out) {
    if (v.is_null()) {
        *out = 0;
        return true;
    }
    if (v.is_boolean()) {
        *out = v.get<bool>() ? 1 : 0;
        return true;
    }
    if (v.is_number_integer()) {
        long long n = v.get<long long>();
        if (n != 0 && n != 1) return false;
        *out = static_cast<int>(n);
        return true;
    }
    if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s == "0") {
            *out = 0;
            return true;
        }
        if (s == "1") {
            *out = 1;
            return true;
        }
        return false;
    }
    return false;
}

/* force 参数已永久禁用：is_force_read 在本机内核上对活跃页会 panic（实测崩两次
 * 内核），agentd 侧一律拒绝。schema 已不声明该参数，但旧客户端/直连脚本仍可能传
 * —— 传了必须明确报错，静默忽略会让调用方以为"强制读生效了"。
 * 返回非 null 即表示本次调用直接返回该错误。 */
static json_t force_guard(session_t::call_ctx_t &c, const json_t &a) {
    int f = 0;
    if (!parse_flag01(a.contains("force") ? a["force"] : json_t(), &f))
        return c.fail(GGERR_BAD_REQUEST, "force must be 0 or 1");
    if (!f) return json_t();
    return c.fail(GGERR_BAD_REQUEST,
                  "force is permanently disabled: rw-driver is_force_read panics this kernel "
                  "on live pages. Remove the force parameter (plain reads are unaffected).");
}

// 把 uint64 地址格式化成下行用的字符串
static std::string addr_to_wire(uint64_t addr) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(addr));
    return std::string(buf);
}

// args["addr"] → params["addr"]（"0x..." 字符串）。所有带地址的工具都要走这里：
// schema 声明 string，但客户端传 JSON 数字是常态。数字原样透传下去，agentd 按
// ->valuestring 取会拿到 NULL —— watch_inject 曾因此段错误，其余工具误报
// "addr required"（明明传了地址）。
static bool put_addr_param(const json_t &args, json_t &params) {
    uint64_t addr = 0;
    if (!parse_addr(args["addr"], &addr)) return false;
    params["addr"] = addr_to_wire(addr);
    return true;
}

session_t::session_t(server_config_t cfg)
    : cfg_(std::move(cfg)),
      /* ⚠ 必须读 cfg_ 而不是形参 cfg。成员按声明顺序初始化，cfg_ 先于 client_，
       * 而 cfg_ 的初始化已经把形参整体 move 走 —— 此后 cfg.adb / serial / wire_key
       * 全是空串，只有 POD 的 agent_port 幸存。旧实现读形参，agent_client_t 拿到的 adb
       * 恒为 ""，直连失败后 adb forward 也拼不出来，只能靠部署脚本预建的 forward。 */
      client_([this] {
          agent_client_t::config_t ac;
          ac.adb = cfg_.adb;
          ac.serial = cfg_.serial;
          ac.agent_port = cfg_.agent_port;
          ac.wire_key = cfg_.wire_key;
          return ac;
      }()),
      store_(cfg_.annotations_file.empty() ? "annotations.json" : cfg_.annotations_file) {}

json_t session_t::ok(const json_t &data) {
    json_t result;
    result["content"] = json_t::array();
    result["content"].push_back({{"type", "text"}, {"text", data.dump(2)}});
    result["isError"] = false;
    return result;
}

json_t session_t::fail(int code, const std::string &msg) {
    json_t result;
    result["content"] = json_t::array();
    json_t err = {{"error", {{"code", code}, {"message", msg}}}};
    result["content"].push_back({{"type", "text"}, {"text", err.dump(2)}});
    result["isError"] = true;
    return result;
}

int session_t::device_call(uint16_t cmd, const json_t &req, json_t *out) {
    int rc = client_.call(cmd, req, out);
    // 只有「连接都没建立起来」才是干净失败：请求一个字节都没发出去，重放不会
    // 改变任何远端状态。发送失败 / 响应超时 / 读中断 都可能意味着远端已经执行过，
    // 盲目重放会让 memko_write、memko_set_results、memko_freeze 这类有副作用的命令跑两次。
    if (rc != 0 && client_.last_outcome_ == call_outcome_t::ConnectFailed) {
        client_.close();
        // 重放只值一次快速尝试，不能再给一份完整预算：第一次 call() 内部已经按
        // RETRY_BUDGET(30s) 退避重试过。这里若再等一轮，无设备或 agentd 停的时候
        // 一次工具调用会挂满 60 秒以上（2026-12-05 实测：agentd 停时 150 秒仍未返回，
        // 根因就是这两层预算叠加，见 tests/regression/test_edge_cases.py）。
        // 5 秒足够覆盖"agentd 恰好在这期间恢复"，也不至于把调用拖死。
        rc = client_.call(cmd, req, out, 5000);
    }
    return rc;
}

// 返回值约定：>=1 为合法枚举；-1 表示「显式传入但非法」。
// 旧实现把未知值一律回落成 DWORD/ANONYMOUS/CHANGED，等于把「type 拼错了」
// 静默变成「换个类型再搜一次」，调用方拿到的是另一个操作的结果。
int session_t::norm_type(const json_t &t) {
    if (t.is_null()) return VT_DWORD; // 未提供 → 默认 dword（保持兼容）
    if (t.is_string()) {
        const std::string s = t.get<std::string>();
        if (s == "byte" || s == "u8") return VT_BYTE;
        if (s == "word" || s == "u16") return VT_WORD;
        if (s == "dword" || s == "u32" || s == "int") return VT_DWORD;
        if (s == "qword" || s == "u64" || s == "long") return VT_QWORD;
        if (s == "float" || s == "f32") return VT_FLOAT;
        if (s == "double" || s == "f64") return VT_DOUBLE;
        if (s == "bytes" || s == "aob") return VT_BYTES;
        return -1;
    }
    if (t.is_number_integer()) {
        int v = t.get<int>();
        if (v >= VT_BYTE && v <= VT_BYTES) return v;
        return -1;
    }
    return -1;
}

int session_t::norm_region(const json_t &r) {
    if (r.is_null()) return REGION_ANONYMOUS;
    if (r.is_string()) {
        const std::string s = r.get<std::string>();
        if (s == "anonymous" || s == "anon") return REGION_ANONYMOUS;
        if (s == "writable") return REGION_WRITABLE;
        if (s == "all") return REGION_ALL;
        return -1;
    }
    if (r.is_number_integer()) {
        int v = r.get<int>();
        if (v >= REGION_ANONYMOUS && v <= REGION_ALL) return v;
        return -1;
    }
    return -1;
}

int session_t::norm_op(const json_t &o) {
    if (o.is_null()) return REFINE_CHANGED;
    if (o.is_string()) {
        const std::string s = o.get<std::string>();
        if (s == "increased" || s == "inc") return REFINE_INCREASED;
        if (s == "decreased" || s == "dec") return REFINE_DECREASED;
        if (s == "unchanged" || s == "same") return REFINE_UNCHANGED;
        if (s == "changed" || s == "diff") return REFINE_CHANGED;
        if (s == "increased_by") return REFINE_INCREASED_BY;
        if (s == "decreased_by") return REFINE_DECREASED_BY;
        /* schema 把 undo 列在 memko_search_refine 的 op 枚举里；原来漏了这一条，
         * 调用方按 schema 传 op="undo" 会被判 invalid op（2026-12-07 普查抓到）。 */
        if (s == "undo") return REFINE_UNDO;
        return -1;
    }
    if (o.is_number_integer()) {
        int v = o.get<int>();
        if (v == REFINE_UNDO) return v;
        if (v >= REFINE_INCREASED && v <= REFINE_DECREASED_BY) return v;
        return -1;
    }
    return -1;
}

// 会话概览。仅在 call_tool 的会话锁内调用（它读 client_.last_error_，
// 而该字段由 agent_client_t::call 在另一把锁下写）。
json_t session_t::local_status() {
    json_t out;
    json_t ks;
    if (device_call(GGCMD_KERNEL_STATUS, json_t::object(), &ks) == 0) {
        out["kernel"] = ks;
    } else {
        out["kernel"] = {{"state_str", "unavailable"}, {"error", client_.last_error_}};
    }
    return out;
}

// call_ctx_t::send —— 请求 agentd 并包装结果（嵌套类可访问 session_t private）
json_t session_t::call_ctx_t::send(uint16_t cmd) {
    json_t out;
    int rc = s->device_call(cmd, params, &out);
    if (rc != 0) return s->fail(rc, s->client_.last_error_);
    return s->ok(out);
}

/* 屏幕基线表的访问原语（调用方须持 screen_mtx_）。
 * get 命中即把 key 提到 LRU 头部（"读"也是使用）；put 时超上限淘汰最久未用的键。
 * 淘汰不写日志：这是正常容量管理，不是错误；对调用方只表现为下次重建基线。 */
std::vector<unsigned char> *session_t::screen_frame_get_locked(const std::string &key) {
    auto it = screen_frames_.find(key);
    if (it == screen_frames_.end()) return nullptr;
    screen_lru_.remove(key);
    screen_lru_.push_front(key);
    return &it->second;
}

void session_t::screen_frame_put_locked(const std::string &key, std::vector<unsigned char> frame) {
    auto it = screen_frames_.find(key);
    if (it != screen_frames_.end()) {
        it->second = std::move(frame);
        screen_lru_.remove(key);
    } else {
        screen_frames_.emplace(key, std::move(frame));
        if (screen_frames_.size() > SCREEN_MAX_KEYS) {
            /* 新键还没进 lru，所以 back() 一定是"比新键更久未用"的那个旧键。
             * lru 与 frames 的键集合由这两个函数保证始终一致。 */
            screen_frames_.erase(screen_lru_.back());
            screen_lru_.pop_back();
        }
    }
    screen_lru_.push_front(key);
}

// ==================== 表驱动 handlers（匿名 namespace） ====================
namespace {

typedef json_t (*tool_fn)(session_t::call_ctx_t &c, const json_t &args);

struct tool_entry_t {
    const char *name;
    tool_fn fn;
    bool write_op; // true = safe_mode 下本地拒绝（与 agentd 双保险）
};

// ---- 进程/会话 ----
json_t tool_list_processes(session_t::call_ctx_t &c, const json_t &a) {
    if (a.contains("filter")) c.params["filter"] = a["filter"];
    return c.send(GGCMD_LIST_PROCESSES);
}
json_t tool_attach(session_t::call_ctx_t &c, const json_t &a) {
    if (a.contains("pid")) c.params["pid"] = a["pid"];
    if (a.contains("name")) c.params["name"] = a["name"];
    return c.send(GGCMD_ATTACH);
}
json_t tool_detach(session_t::call_ctx_t &c, const json_t &) { return c.send(GGCMD_DETACH); }
json_t tool_target_info(session_t::call_ctx_t &c, const json_t &) {
    return c.send(GGCMD_TARGET_INFO);
}
json_t tool_module_list(session_t::call_ctx_t &c, const json_t &) {
    return c.send(GGCMD_MODULE_LIST);
}

// ---- 搜索 ----
json_t tool_search(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("value")) return c.fail(GGERR_BAD_REQUEST, "value required");
    /* 字符串搜索：encoding 存在时 value 是原始文本，设备端转字节走 AoB。
     * type 缺省补 bytes；显式给了别的 type 是调用方搞错了语义，直接拒绝
     * （静默忽略会让"utf-16 搜玩家名"退化成按 dword 解析文本）。 */
    bool str_mode = a.contains("encoding");
    if (str_mode) {
        const json_t &e = a["encoding"];
        if (!e.is_string() || (e.get<std::string>() != "utf-8" && e.get<std::string>() != "utf-16"))
            return c.fail(GGERR_BAD_REQUEST, "encoding must be utf-8 or utf-16");
        json_t t = a.value("type", json_t("bytes"));
        if (!t.is_string() || t.get<std::string>() != "bytes")
            return c.fail(GGERR_BAD_REQUEST, "encoding requires type=bytes");
        c.params["type"] = 7 /* VT_BYTES, shared/wire_protocol.h */;
        c.params["value"] = a["value"];
        c.params["encoding"] = e;
        if (a.contains("substring")) c.params["substring"] = a["substring"];
        if (!c.put_module(a.value("module", json_t())))
            return c.fail(GGERR_BAD_REQUEST, "module must be a non-empty string");
        if (!c.put_region(a.value("region", json_t())))
            return c.fail(GGERR_BAD_REQUEST, "invalid region");
        return c.send(GGCMD_SEARCH);
    }
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    c.params["value"] = a["value"];
    if (!c.put_module(a.value("module", json_t())))
        return c.fail(GGERR_BAD_REQUEST, "module must be a non-empty string");
    if (!c.put_region(a.value("region", json_t())))
        return c.fail(GGERR_BAD_REQUEST, "invalid region");
    return c.send(GGCMD_SEARCH);
}
json_t tool_search_unknown_init(session_t::call_ctx_t &c, const json_t &a) {
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    if (!c.put_module(a.value("module", json_t())))
        return c.fail(GGERR_BAD_REQUEST, "module must be a non-empty string");
    if (!c.put_region(a.value("region", json_t())))
        return c.fail(GGERR_BAD_REQUEST, "invalid region");
    return c.send(GGCMD_SEARCH_UNKNOWN_INIT);
}
json_t tool_search_refine(session_t::call_ctx_t &c, const json_t &a) {
    if (!c.put_op(a.value("op", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid op");
    /* by：增量比较的目标变化量（op=increased_by/decreased_by 必传且 > 0） */
    if (a.contains("by")) {
        const json_t &b = a["by"];
        if (!b.is_number()) return c.fail(GGERR_BAD_REQUEST, "by must be a number");
        double by = b.get<double>();
        if (by <= 0) return c.fail(GGERR_BAD_REQUEST, "by must be > 0");
        c.params["by"] = by;
    }
    return c.send(GGCMD_SEARCH_REFINE);
}
json_t tool_search_undo(session_t::call_ctx_t &c, const json_t &a) {
    static_cast<void>(a);
    /* wire 层复用 SEARCH_REFINE + op="undo"：不新增命令码，协议 ABI 不变。 */
    c.params["op"] = "undo";
    return c.send(GGCMD_SEARCH_REFINE);
}
json_t tool_filter_results(session_t::call_ctx_t &c, const json_t &a) {
    /* 一个条件都不给等于"原样重读全量候选"：设备端会拒绝，这里提前挡掉省一次往返。 */
    if (!a.contains("min") && !a.contains("max") && !a.contains("exclude_nan") &&
        !a.contains("nonzero"))
        return c.fail(GGERR_BAD_REQUEST, "at least one of min/max/exclude_nan/nonzero required");
    if (a.contains("min")) c.params["min"] = a["min"];
    if (a.contains("max")) c.params["max"] = a["max"];
    if (a.contains("exclude_nan")) c.params["exclude_nan"] = a["exclude_nan"];
    if (a.contains("nonzero")) c.params["nonzero"] = a["nonzero"];
    return c.send(GGCMD_FILTER_RESULTS);
}

/* 屏幕差分（memko_screen_diff）。
 *
 * 视觉只回答「这块画面变了没」，不读数字 —— OCR 认错一个数字会让整轮搜索报废，
 * 精确值一律走内存。
 *
 * 基线在 PC 侧（screen_frames_），设备端每次只回降采样灰度、不带历史：agentd 重启后
 * 差分仍可用，多客户端也不会互相踩基线。
 */
json_t tool_screen_diff(session_t::call_ctx_t &c, const json_t &a) {
    for (const char *k : {"x", "y", "w", "h"}) {
        if (!a.contains(k) || !a[k].is_number())
            return c.fail(GGERR_BAD_REQUEST, std::string(k) + " must be a number");
    }
    json_t req = {{"x", a["x"]}, {"y", a["y"]}, {"w", a["w"]}, {"h", a["h"]}};
    if (a.contains("scale")) req["scale"] = a["scale"];
    json_t shot;
    int rc = c.device_call(GGCMD_SCREENSHOT_ROI, req, &shot);
    if (rc != 0) return c.fail(rc, c.last_error_());
    if (!shot.is_object() || !shot.contains("data") || !shot["data"].is_string())
        return c.fail(GGERR_INTERNAL, "malformed screenshot response");

    const std::string hexs = shot["data"].get<std::string>();
    std::vector<unsigned char> cur;
    cur.reserve(hexs.size() / 2);
    for (size_t i = 0; i + 1 < hexs.size(); i += 2) {
        auto nib = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        };
        int hi = nib(hexs[i]);
        int lo = nib(hexs[i + 1]);
        if (hi < 0 || lo < 0) return c.fail(GGERR_INTERNAL, "bad hex from device");
        cur.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }

    int threshold =
        (a.contains("threshold") && a["threshold"].is_number()) ? a["threshold"].get<int>() : 16;
    double min_ratio = (a.contains("min_ratio") && a["min_ratio"].is_number())
                           ? a["min_ratio"].get<double>()
                           : 0.02;
    bool reset = a.contains("reset") && a["reset"].is_boolean() && a["reset"].get<bool>();
    std::string key = std::to_string(shot.value("x", 0)) + ":" +
                      std::to_string(shot.value("y", 0)) + ":" +
                      std::to_string(shot.value("w", 0)) + ":" + std::to_string(shot.value("h", 0));

    std::lock_guard<std::mutex> lk(c.screen_mtx());
    std::vector<unsigned char> *prev = c.screen_frame_get(key);
    /* 尺寸变化（设备自动抬了 scale）就重建基线：拿不同尺寸的两帧逐像素比毫无意义。
     * prev 为空同样重建 —— 该区域可能从未采过，也可能基线已被 LRU 淘汰。 */
    bool baseline = reset || prev == nullptr || prev->size() != cur.size();
    json_t r;
    if (baseline) {
        r["baseline"] = true;
        r["note"] = "首帧已建立基线。等画面上的数值真的变化后再调一次";
        c.screen_frame_put(key, std::move(cur));
    } else {
        const std::vector<unsigned char> &prev_ref = *prev;
        size_t diff_px = 0;
        int maxd = 0;
        for (size_t i = 0; i < cur.size(); i++) {
            int d = std::abs(static_cast<int>(cur[i]) - static_cast<int>(prev_ref[i]));
            if (d >= threshold) diff_px++;
            if (d > maxd) maxd = d;
        }
        double ratio =
            cur.empty() ? 0.0 : static_cast<double>(diff_px) / static_cast<double>(cur.size());
        r["changed"] = ratio >= min_ratio;
        r["ratio"] = ratio;
        r["max_delta"] = maxd;
        r["changed_pixels"] = diff_px;
        /* 滚动基线：下一次仍与最近一帧比。用 put 而不是直接写 prev：
         * put 会维护 LRU 顺序（否则"最近比较过的区域"会被当成最久未用淘汰掉）。 */
        c.screen_frame_put(key, std::move(cur));
    }
    r["sw"] = shot.value("sw", 0);
    r["sh"] = shot.value("sh", 0);
    r["scale"] = shot.value("scale", 1);
    return c.ok(r);
}

/* 等画面变化 → 自动 refine（memko_screen_watch_refine）。
 *
 * 把「人盯着屏幕等数字变」替 AI 做完：轮询 ROI，一变就 refine。省掉的不是截图时间，
 * 是 AI 自己"截图→比对→再截图"的两三轮推理。
 *
 * 同步阻塞在 handler 里：这本来就是"等一件事发生"，异步化只会多一次轮询。
 * 上限 10s 而不是 60s：call_tool 全程持会话锁，阻塞期间其他工具全在排队，一次误用
 * 能把服务冻住一分钟。再长请改用 screen_diff + 手动 refine。
 * settle_ms：数值滚动动画期间 refine 会按中间值判定，默认等 100ms。
 */
json_t tool_screen_watch_refine(session_t::call_ctx_t &c, const json_t &a) {
    for (const char *k : {"x", "y", "w", "h"}) {
        if (!a.contains(k) || !a[k].is_number())
            return c.fail(GGERR_BAD_REQUEST, std::string(k) + " must be a number");
    }
    if (!c.put_op(a.value("op", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid op");

    auto clamp_i = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
    int timeout_ms = clamp_i((a.contains("timeout_ms") && a["timeout_ms"].is_number())
                                 ? a["timeout_ms"].get<int>()
                                 : 5000,
                             200, 10000);
    int poll_ms =
        clamp_i((a.contains("poll_ms") && a["poll_ms"].is_number()) ? a["poll_ms"].get<int>() : 250,
                100, 5000);
    int settle_ms = clamp_i(
        (a.contains("settle_ms") && a["settle_ms"].is_number()) ? a["settle_ms"].get<int>() : 100,
        0, 5000);
    int threshold =
        (a.contains("threshold") && a["threshold"].is_number()) ? a["threshold"].get<int>() : 16;
    double min_ratio = (a.contains("min_ratio") && a["min_ratio"].is_number())
                           ? a["min_ratio"].get<double>()
                           : 0.02;
    bool reset = a.contains("reset") && a["reset"].is_boolean() && a["reset"].get<bool>();

    json_t req = {{"x", a["x"]}, {"y", a["y"]}, {"w", a["w"]}, {"h", a["h"]}};
    if (a.contains("scale")) req["scale"] = a["scale"];
    const std::string key =
        std::to_string(req["x"].get<double>()) + ":" + std::to_string(req["y"].get<double>()) +
        ":" + std::to_string(req["w"].get<double>()) + ":" + std::to_string(req["h"].get<double>());

    auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    const long long t_start = now_ms();
    const long long t_deadline = t_start + timeout_ms;
    int polls = 0;
    double max_ratio = 0.0;

    while (true) {
        json_t shot;
        int rc = c.device_call(GGCMD_SCREENSHOT_ROI, req, &shot);
        if (rc != 0) return c.fail(rc, c.last_error_());
        if (!shot.is_object() || !shot.contains("data") || !shot["data"].is_string())
            return c.fail(GGERR_INTERNAL, "malformed screenshot response");
        const std::string hexs = shot["data"].get<std::string>();
        std::vector<unsigned char> cur;
        cur.reserve(hexs.size() / 2);
        for (size_t i = 0; i + 1 < hexs.size(); i += 2) {
            auto nib = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                return -1;
            };
            int hi = nib(hexs[i]);
            int lo = nib(hexs[i + 1]);
            if (hi < 0 || lo < 0) return c.fail(GGERR_INTERNAL, "bad hex from device");
            cur.push_back(static_cast<unsigned char>((hi << 4) | lo));
        }
        polls++;

        bool baseline = false;
        size_t diff_px = 0;
        int maxd = 0;
        double ratio = 0.0;
        {
            std::lock_guard<std::mutex> lk(c.screen_mtx());
            std::vector<unsigned char> *prev = c.screen_frame_get(key);
            /* reset 只作用于第一帧，避免每轮都重建基线导致永远检测不到变化。
             * prev 为空也重建：没采过，或基线已被 LRU 淘汰。 */
            if (reset || prev == nullptr || prev->size() != cur.size()) {
                reset = false;
                c.screen_frame_put(key, std::move(cur));
                baseline = true;
            } else {
                const std::vector<unsigned char> &prev_ref = *prev;
                for (size_t i = 0; i < cur.size(); i++) {
                    int d = std::abs(static_cast<int>(cur[i]) - static_cast<int>(prev_ref[i]));
                    if (d >= threshold) diff_px++;
                    if (d > maxd) maxd = d;
                }
                ratio = cur.empty()
                            ? 0.0
                            : static_cast<double>(diff_px) / static_cast<double>(cur.size());
                c.screen_frame_put(key, std::move(cur)); /* 滚动基线 */
            }
        }
        if (baseline) {
            /* 首帧只建基线，不计入轮询次数 */
            polls--;
        } else if (ratio >= min_ratio) {
            if (ratio > max_ratio) max_ratio = ratio;
            if (settle_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
            json_t ref;
            int rrc = c.device_call(GGCMD_SEARCH_REFINE, c.params, &ref);
            json_t r;
            r["triggered"] = true;
            r["waited_ms"] = static_cast<double>(now_ms() - t_start);
            r["polls"] = polls;
            r["ratio"] = ratio;
            r["max_delta"] = maxd;
            if (rrc == 0) {
                r["refine"] = ref;
            } else {
                /* 视觉触发成功但 refine 失败（常见：还没搜过）——
                 * 分开报，不要让调用方以为是"画面没变" */
                r["refine_error"] = c.last_error_();
            }
            return c.ok(r);
        } else if (ratio > max_ratio) {
            max_ratio = ratio;
        }

        if (now_ms() >= t_deadline) {
            json_t r;
            r["triggered"] = false;
            r["timeout"] = true;
            r["waited_ms"] = static_cast<double>(now_ms() - t_start);
            r["polls"] = polls;
            r["max_ratio"] = max_ratio;
            r["note"] = "画面在超时内没有超过阈值的变化；确认 ROI 框住了会变的那块，"
                        "或调低 min_ratio / 调大 timeout_ms";
            return c.ok(r);
        }
        /* 用剩余时间做 sleep，避免最后一轮跨过 deadline */
        long long left = t_deadline - now_ms();
        long long sleep_for = poll_ms < left ? poll_ms : left;
        if (sleep_for > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sleep_for));
    }
}
json_t tool_search_range(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("min") || !a.contains("max"))
        return c.fail(GGERR_BAD_REQUEST, "min and max required");
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    c.params["min"] = a["min"];
    c.params["max"] = a["max"];
    if (!c.put_module(a.value("module", json_t())))
        return c.fail(GGERR_BAD_REQUEST, "module must be a non-empty string");
    if (!c.put_region(a.value("region", json_t())))
        return c.fail(GGERR_BAD_REQUEST, "invalid region");
    /* aligned（可选）：只扫自然对齐位置。agentd 默认 1，这里只在显式给出时转发。
     * 曾经漏了这一行：schema 声明、agentd 也实现了，但 PC 侧从不传 —— aligned=false
     * 静默失效，查 packed 结构会得到一堆非对齐巧合命中且毫无迹象。
     * null 视为未传：parse_flag01 把 null 当 0，等于把默认值翻成 false。 */
    if (a.contains("aligned") && !a["aligned"].is_null()) {
        int al = 0;
        if (!parse_flag01(a["aligned"], &al))
            return c.fail(GGERR_BAD_REQUEST, "aligned must be a boolean (0/1)");
        c.params["aligned"] = al;
    }
    return c.send(GGCMD_SEARCH_RANGE);
}
json_t tool_result_count(session_t::call_ctx_t &c, const json_t &a) {
    /* summary 只在明确要时才下发：设备端要为此读一遍全量候选（3 万条约 20ms）。 */
    if (a.contains("summary")) c.params["summary"] = a["summary"];
    return c.send(GGCMD_RESULT_COUNT);
}
json_t tool_get_results(session_t::call_ctx_t &c, const json_t &a) {
    c.params["offset"] = a.value("offset", 0);
    c.params["limit"] = a.value("limit", 100);
    /* type 由 agentd 按结果集自身类型（exact_vt/fuzzy_vt）决定，不再传递，
       避免调用方 type 误导读值字节数（2026-08-18 CF 实测修复） */
    return c.send(GGCMD_GET_RESULTS);
}
json_t tool_clear_results(session_t::call_ctx_t &c, const json_t &) {
    return c.send(GGCMD_CLEAR_RESULTS);
}

// 结果集持久化：name 设备端校验（路径穿越防御在 agentd，这里只挡空值）
json_t tool_results_save(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    c.params["name"] = a["name"];
    return c.send(GGCMD_RESULTS_SAVE);
}
json_t tool_results_load(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    c.params["name"] = a["name"];
    return c.send(GGCMD_RESULTS_LOAD);
}
// 手动刷新（重置 refine 基线）：只读操作，无参数
json_t tool_results_refresh(session_t::call_ctx_t &c, const json_t &) {
    return c.send(GGCMD_RESULTS_REFRESH);
}

// ---- 内存区域快照（CE "Memory dump" 对应物）----
// 与结果集 save/load 一样落盘在设备端：大区域走 wire 回 PC 按 USB 带宽要几十秒。
// dump 只读不写内存，restore 是写操作（表里 write_op=true，safe_mode 双保险拒绝）。
json_t tool_region_dump(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or hex string");
    // len 双端校验：这里先挡明显异常，agentd 用同一上限再挡一遍（wire 直连脚本绕过时兜底）
    if (!a.contains("len") || !a["len"].is_number() || a["len"].get<double>() < 1 ||
        a["len"].get<double>() > (64.0 * 1024 * 1024))
        return c.fail(GGERR_BAD_REQUEST, "len must be 1..67108864 bytes");
    c.params["name"] = a["name"];
    c.params["len"] = a["len"];
    return c.send(GGCMD_REGION_DUMP);
}
json_t tool_region_restore(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    // addr 可选：缺省写回 dump 时的原址；给了就由 agentd 解析（j_addr_u64 兼容数字/字符串）
    if (a.contains("addr")) {
        if (!put_addr_param(a, c.params))
            return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or hex string");
    }
    // force：允许跨进程写回（dump 来源进程 ≠ 当前目标）。缺省 false，由 agentd 比对
    // 备份头里的进程名决定；这里只做类型校验，不在 PC 侧判断（目标名在设备端）
    if (a.contains("force")) {
        if (!a["force"].is_boolean()) return c.fail(GGERR_BAD_REQUEST, "force must be a boolean");
        c.params["force"] = a["force"];
    }
    c.params["name"] = a["name"];
    return c.send(GGCMD_REGION_RESTORE);
}
json_t tool_dump_list(session_t::call_ctx_t &c, const json_t &) { return c.send(GGCMD_DUMP_LIST); }

// 区域差异比较：只读。不给 other 时对比 dump 与目标进程当前内存
// （离线分析两个备份则不需要 attach —— agentd 侧按 other 是否存在分流）。
json_t tool_region_diff(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    c.params["name"] = a["name"];
    if (a.contains("other")) {
        if (!a["other"].is_string() || a["other"].get<std::string>().empty())
            return c.fail(GGERR_BAD_REQUEST, "other must be a non-empty string");
        c.params["other"] = a["other"];
    }
    if (a.contains("gap")) {
        if (!a["gap"].is_number() || a["gap"].get<double>() < 0 || a["gap"].get<double>() > 64)
            return c.fail(GGERR_BAD_REQUEST, "gap must be 0..64");
        c.params["gap"] = a["gap"];
    }
    if (a.contains("limit")) {
        if (!a["limit"].is_number() || a["limit"].get<double>() < 1 ||
            a["limit"].get<double>() > 5000)
            return c.fail(GGERR_BAD_REQUEST, "limit must be 1..5000");
        c.params["limit"] = a["limit"];
    }
    return c.send(GGCMD_REGION_DIFF);
}

// ---- 内存读/写 ----
json_t tool_read(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    uint64_t addr = 0;
    if (!parse_addr(a["addr"], &addr))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    c.params["addr"] = addr_to_wire(addr);
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    if (json_t g = force_guard(c, a); !g.is_null()) return g;
    return c.send(GGCMD_READ);
}
json_t tool_read_bytes(session_t::call_ctx_t &c,
                       const json_t &a) { // memko_read_bytes / memko_hex_dump
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    // 落盘模式（save_to）：server 自动分段循环读（agentd 单段上限 65536），原始二进制
    // 写本地文件，只返回元信息，不占对话带宽。三条硬约束：
    //   1. 路径只能落在 cfg.export_dir 内（拒绝绝对路径 / 盘符 / `..`）；
    //   2. len 与 addr 必须显式校验，解析失败不许静默变默认值；
    //   3. 分段失败补 0 保长度对齐，但必须带 complete=false 与缺失区间。
    if (a.contains("save_to")) {
        if (!a["save_to"].is_string()) return c.fail(GGERR_BAD_REQUEST, "save_to must be a string");

        std::string path;
        if (!resolve_save_path(a["save_to"].get<std::string>(), c.cfg().export_dir, &path))
            return c.fail(GGERR_BAD_REQUEST,
                          "save_to rejected: relative path inside export_dir only");

        // ---- len ----
        long long len = 64;
        if (a.contains("len")) {
            const json_t &lj = a["len"];
            if (lj.is_number_integer()) {
                len = lj.get<long long>();
            } else if (lj.is_string()) {
                const std::string ls = lj.get<std::string>();
                char *end = nullptr;
                errno = 0;
                long long v = strtoll(ls.c_str(), &end, 0);
                len = (end == ls.c_str() || *end != '\0' || errno == ERANGE) ? -1 : v;
            } else {
                len = -1;
            }
        }
        if (len <= 0) return c.fail(GGERR_BAD_REQUEST, "len must be a positive integer");
        if (static_cast<unsigned long long>(len) > c.cfg().max_save_bytes)
            return c.fail(GGERR_BAD_REQUEST, "len exceeds max_save_bytes limit");

        // ---- addr ----
        uint64_t addr = 0;
        if (a["addr"].is_string()) {
            const std::string as = a["addr"].get<std::string>();
            char *end = nullptr;
            errno = 0;
            addr = strtoull(as.c_str(), &end, 0);
            if (end == as.c_str() || *end != '\0' || errno == ERANGE)
                return c.fail(GGERR_BAD_REQUEST, "addr is not a valid address");
        } else if (a["addr"].is_number_unsigned()) {
            addr = a["addr"].get<uint64_t>();
        } else if (a["addr"].is_number_integer()) {
            long long v = a["addr"].get<long long>();
            if (v < 0) return c.fail(GGERR_BAD_REQUEST, "addr must not be negative");
            addr = static_cast<uint64_t>(v);
        } else {
            return c.fail(GGERR_BAD_REQUEST, "addr must be a number or numeric string");
        }
        if (addr > UINT64_MAX - static_cast<uint64_t>(len))
            return c.fail(GGERR_BAD_REQUEST, "addr + len overflows the address space");

        if (json_t g = force_guard(c, a); !g.is_null()) return g;

        // 先写 .part，全部段成功才改名 —— 避免中途失败把同名旧文件截断成半截数据。
        ensure_parent_dirs(path);
        const std::string tmp_path = path + ".part";
        FILE *f = fopen(tmp_path.c_str(), "wb");
        if (!f) return c.fail(GGERR_BAD_REQUEST, "cannot open save_to: " + tmp_path);

        /* 每段 256KB：等于 agentd 的 GG_SEARCH_CHUNK，也是驱动单次读上限
         * （RWPROC_MAX_IO）。此前写的是 65536，注释却声称"与 agentd 一致"，
         * 实际把 dump 速度白砍到 1/4 —— 设备端一直能收 256KB。 */
        const long long SEG = 256 * 1024;
        unsigned long long file_len = 0, read_ok = 0;
        int segs = 0;
        int first_err = 0;
        json_t missing = json_t::array();

        for (long long done = 0; done < len; done += SEG) {
            long long chunk = (len - done < SEG) ? (len - done) : SEG;
            char addr_buf[32];
            snprintf(addr_buf, sizeof(addr_buf), "0x%llx",
                     static_cast<unsigned long long>(addr + static_cast<uint64_t>(done)));
            json_t params;
            params["addr"] = addr_buf;
            params["len"] = chunk;
            json_t out;
            int rc = c.device_call(GGCMD_READ_BYTES, params, &out);
            std::string hex;
            if (rc == 0 && out.contains("hex") && out["hex"].is_string())
                hex = out["hex"].get<std::string>();
            size_t n = hex.size() / 2;
            if (n > static_cast<size_t>(chunk)) n = static_cast<size_t>(chunk); // 防御远端返回超长
            if (n < static_cast<size_t>(chunk)) {
                if (!first_err && rc != 0) first_err = rc;
                missing.push_back(
                    {{"offset", static_cast<unsigned long long>(done)},
                     {"len", static_cast<long long>(static_cast<size_t>(chunk) - n)}});
            }
            for (size_t i = 0; i < n; i++) {
                unsigned int b;
                if (sscanf(hex.c_str() + i * 2, "%2x", &b) != 1) b = 0;
                fputc(static_cast<int>(b), f);
            }
            for (size_t i = n; i < static_cast<size_t>(chunk); i++) fputc(0, f); // 缺失段补 0
            file_len += static_cast<unsigned long long>(chunk);
            read_ok += n;
            segs++;
        }

        // 注意不能写 (fflush(f)==0 && fclose(f)==0)：短路会让 fclose 漏调用
        bool write_ok = (fflush(f) == 0);
        if (fclose(f) != 0) write_ok = false;

        bool promoted = false;
        if (write_ok && missing.empty()) {
            /* 先按 POSIX 语义直接 rename（原子覆盖）。
             * 失败再走 Windows 的 .bak 中转 —— 不能像旧实现那样先 std::remove(path)：
             * 一旦 rename 失败，唯一的一份旧数据已经没了，与"写 .part 保护旧文件"的
             * 初衷正好相反。 */
            promoted = (std::rename(tmp_path.c_str(), path.c_str()) == 0);
            if (!promoted) {
                const std::string bak_path = path + ".bak";
                std::remove(bak_path.c_str());
                bool had_old = (std::rename(path.c_str(), bak_path.c_str()) == 0);
                if (had_old) {
                    promoted = (std::rename(tmp_path.c_str(), path.c_str()) == 0);
                    if (promoted)
                        std::remove(bak_path.c_str());
                    else
                        std::rename(bak_path.c_str(), path.c_str()); // 回滚旧文件
                }
            }
            if (!promoted) write_ok = false;
        }

        json_t r{{"saved", promoted ? path : tmp_path},
                 {"size", file_len},
                 {"read_ok", read_ok},
                 {"segments", segs},
                 {"complete", missing.empty() && write_ok}};
        if (!missing.empty()) {
            r["missing"] = missing;
            r["missing_bytes"] = static_cast<unsigned long long>(file_len - read_ok);
            if (first_err) r["first_error"] = first_err;
            r["warning"] = "partial read: failed ranges were zero-filled; data is NOT complete";
        }
        if (!write_ok)
            r["warning"] = "local write did not finish cleanly (flush/close/rename failed)";
        return c.ok(r);
    }
    /* 非落盘模式（hex 返回）：addr/len 同样显式校验 —— 旧实现直接透传，大地址经
     * JSON double 丢精度，len 传字符串会抛异常被吞成 -32603。
     * 上限 65536 是有意收紧（设备端能收 256KB）：hex 一字节两字符，256KB 就是 512KB
     * 文本灌进上下文。要 dump 大段用 save_to。 */
    uint64_t addr = 0;
    if (!parse_addr(a["addr"], &addr))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    long long len = 64;
    if (!parse_len(a.contains("len") ? a["len"] : json_t(), 64, 65536, &len))
        return c.fail(GGERR_BAD_REQUEST, "len must be an integer in 1..65536");
    c.params["addr"] = addr_to_wire(addr);
    c.params["len"] = len;
    if (json_t g = force_guard(c, a); !g.is_null()) return g;
    return c.send(GGCMD_READ_BYTES);
}
json_t tool_view_memory(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    long long rng = 8;
    if (a.contains("range")) {
        const json_t &rj = a["range"];
        if (rj.is_number())
            rng = rj.get<long long>();
        else if (rj.is_string())
            rng = strtoll(rj.get<std::string>().c_str(), nullptr, 0);
    }
    c.params["range"] = rng;
    if (a.contains("element_type")) c.params["element_type"] = a["element_type"];
    if (json_t g = force_guard(c, a); !g.is_null()) return g;
    return c.send(GGCMD_VIEW_MEMORY);
}
json_t tool_write(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr") || !a.contains("value"))
        return c.fail(GGERR_BAD_REQUEST, "addr and value required");
    uint64_t addr = 0;
    if (!parse_addr(a["addr"], &addr))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    c.params["addr"] = addr_to_wire(addr);
    c.params["value"] = a["value"];
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    return c.send(GGCMD_WRITE);
}
json_t tool_set_results(session_t::call_ctx_t &c, const json_t &a) {
    /* all=true：整个结果集改成同一值，设备端遍历（10000 条不必过线）。
     * 这条路径**不填 type**：norm_type(空) 默认是 dword，会把 qword 结果集写成半个值；
     * 缺省交给设备端按结果集自身类型处理。 */
    bool all = false;
    if (a.contains("all")) {
        if (a["all"].is_boolean())
            all = a["all"].get<bool>();
        else if (a["all"].is_number())
            all = a["all"].get<double>() != 0;
    }
    if (all) {
        if (!a.contains("value")) return c.fail(GGERR_BAD_REQUEST, "value required when all=true");
        c.params["all"] = true;
        c.params["value"] = a["value"];
        /* 可选窗口：从结果集第 offset 条起、最多 limit 条。两个都不传时负载与旧版
         * 逐字节相同（老客户端行为不变）。 */
        if (a.contains("offset")) {
            if (!a["offset"].is_number() || a["offset"].get<double>() < 0)
                return c.fail(GGERR_BAD_REQUEST, "offset must be a non-negative integer");
            c.params["offset"] = a["offset"];
        }
        if (a.contains("limit")) {
            if (!a["limit"].is_number() || a["limit"].get<double>() < 1)
                return c.fail(GGERR_BAD_REQUEST, "limit must be a positive integer");
            c.params["limit"] = a["limit"];
        }
    } else {
        if (!a.contains("values")) return c.fail(GGERR_BAD_REQUEST, "values required");
        /* values 每条自带 index/addr，没有"从头算"的偏移语义；带 offset 是调用方
         * 误用，明确拒绝好过静默忽略后写错地址。 */
        if (a.contains("offset") || a.contains("limit"))
            return c.fail(GGERR_BAD_REQUEST, "offset/limit only apply with all=true");
        c.params["values"] = a["values"];
    }
    if (a.contains("type") && !c.put_type(a["type"]))
        return c.fail(GGERR_BAD_REQUEST, "invalid type");
    return c.send(GGCMD_SET_RESULTS);
}
json_t tool_freeze(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr") || !a.contains("value"))
        return c.fail(GGERR_BAD_REQUEST, "addr and value required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    c.params["value"] = a["value"];
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    return c.send(GGCMD_FREEZE);
}
json_t tool_unfreeze(session_t::call_ctx_t &c, const json_t &a) {
    if (a.contains("addr") && !put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    return c.send(GGCMD_UNFREEZE);
}
json_t tool_freeze_results(session_t::call_ctx_t &c, const json_t &a) {
    /* value 省略 = 锁住每条当前值（设备端读回再冻），不在这里补默认值。 */
    if (a.contains("value")) c.params["value"] = a["value"];
    if (a.contains("type") && !c.put_type(a["type"]))
        return c.fail(GGERR_BAD_REQUEST, "invalid type");
    if (a.contains("limit")) {
        if (!a["limit"].is_number() || a["limit"].get<double>() < 1)
            return c.fail(GGERR_BAD_REQUEST, "limit must be a positive integer");
        c.params["limit"] = a["limit"];
    }
    /* 可选 offset：limit 从结果集第 offset 条起算。不传则负载不变（老客户端一致）。 */
    if (a.contains("offset")) {
        if (!a["offset"].is_number() || a["offset"].get<double>() < 0)
            return c.fail(GGERR_BAD_REQUEST, "offset must be a non-negative integer");
        c.params["offset"] = a["offset"];
    }
    return c.send(GGCMD_FREEZE_RESULTS);
}
// 冻结表持久化：load 填表后循环线程立即开始写目标内存 → write_op=true（safe_mode 拒）
json_t tool_freeze_save(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    c.params["name"] = a["name"];
    return c.send(GGCMD_FREEZE_SAVE);
}
json_t tool_freeze_load(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name") || !a["name"].is_string() || a["name"].get<std::string>().empty())
        return c.fail(GGERR_BAD_REQUEST, "name required");
    c.params["name"] = a["name"];
    return c.send(GGCMD_FREEZE_LOAD);
}

// ---- 模块/符号 ----
json_t tool_module_base(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("name")) return c.fail(GGERR_BAD_REQUEST, "name required");
    c.params["name"] = a["name"];
    return c.send(GGCMD_MODULE_BASE);
}
json_t tool_calc_offset(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    if (a.contains("module")) c.params["module"] = a["module"];
    return c.send(GGCMD_CALC_OFFSET);
}
json_t tool_aob_resolve(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("pattern")) return c.fail(GGERR_BAD_REQUEST, "pattern required");
    c.params["pattern"] = a["pattern"];
    if (a.contains("back")) c.params["back"] = a["back"];
    if (a.contains("count")) c.params["count"] = a["count"];
    if (a.contains("deref")) c.params["deref"] = a["deref"];
    return c.send(GGCMD_AOB_RESOLVE);
}
json_t tool_pointer_scan(session_t::call_ctx_t &c, const json_t &a) {
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    c.params["cap"] = a.value("cap", 5000);
    /* addr：单目标模式（不传则扫当前结果集的每个地址） */
    if (a.contains("addr")) {
        if (!put_addr_param(a, c.params))
            return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or hex string");
    }
    /* lookback / aligned 只在显式给出时才下发，保持与旧版 agentd 的兼容
     * （旧 agentd 不认识这两个键也无害，它会忽略）。 */
    if (a.contains("lookback")) {
        const json_t &jl = a["lookback"];
        if (!jl.is_number() || jl.get<double>() < 0)
            return c.fail(GGERR_BAD_REQUEST, "lookback must be a non-negative number");
        c.params["lookback"] = jl;
    }
    if (a.contains("aligned")) {
        const json_t &ja = a["aligned"];
        int flag;
        if (ja.is_boolean())
            flag = ja.get<bool>() ? 1 : 0;
        else if (ja.is_number())
            flag = ja.get<double>() != 0 ? 1 : 0;
        else
            return c.fail(GGERR_BAD_REQUEST, "aligned must be boolean");
        c.params["aligned"] = flag;
    }
    return c.send(GGCMD_POINTER_SCAN);
}
json_t tool_pointer_chain(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    long long md = 8;
    if (a.contains("max_depth")) {
        const json_t &mj = a["max_depth"];
        if (mj.is_number())
            md = mj.get<long long>();
        else if (mj.is_string())
            md = strtoll(mj.get<std::string>().c_str(), nullptr, 0);
    }
    c.params["max_depth"] = md;
    return c.send(GGCMD_POINTER_CHAIN);
}
json_t tool_pointer_path(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or hex string");
    if (!c.put_type(a.value("type", json_t()))) return c.fail(GGERR_BAD_REQUEST, "invalid type");
    if (a.contains("depth")) {
        const json_t &jd = a["depth"];
        if (!jd.is_number_integer() || jd.get<long long>() < 1 || jd.get<long long>() > 6)
            return c.fail(GGERR_BAD_REQUEST, "depth must be an integer 1..6");
        c.params["depth"] = jd;
    }
    if (a.contains("lookback")) {
        const json_t &jl = a["lookback"];
        if (!jl.is_number() || jl.get<double>() < 0 || jl.get<double>() > 0x10000)
            return c.fail(GGERR_BAD_REQUEST, "lookback must be 0..0x10000 (default 0x1000)");
        c.params["lookback"] = jl;
    }
    if (a.contains("cap")) {
        const json_t &jc = a["cap"];
        if (!jc.is_number_integer() || jc.get<long long>() < 1 || jc.get<long long>() > 2000)
            return c.fail(GGERR_BAD_REQUEST, "cap must be an integer 1..2000");
        c.params["cap"] = jc;
    }
    /* module 只是过滤锚点段（strstr 匹配），不校验存在性 —— 存在性由 agentd
     * 判，那里能拿到真实 maps，能给出"哪些模块在映射里"的准确错误。 */
    if (a.contains("module")) {
        const json_t &jm = a["module"];
        if (!jm.is_string() || jm.get<std::string>().empty())
            return c.fail(GGERR_BAD_REQUEST, "module must be a non-empty string");
        c.params["module"] = jm;
    }
    return c.send(GGCMD_POINTER_PATH);
}
json_t tool_resolve_symbol(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    json_t out;
    int rc = c.device_call(GGCMD_RESOLVE_SYMBOL, c.params, &out);
    if (rc != 0) return c.fail(rc, c.last_error_());
    return c.ok(out);
}

// ---- 进程控制 ----
json_t tool_pause(session_t::call_ctx_t &c, const json_t &) { return c.send(GGCMD_PAUSE); }
json_t tool_resume(session_t::call_ctx_t &c, const json_t &) { return c.send(GGCMD_RESUME); }

/* 触摸坐标/时长的兜底校验：schema 的 minimum/maximum 只约束会做 schema 校验的
 * MCP 客户端，stdio 直调不经过它，这里挡住负数与超限值。 */
static bool touch_num_in(const json_t &v, long long lo, long long hi) {
    if (!v.is_number_integer()) return false;
    const long long n = v.get<long long>();
    return n >= lo && n <= hi;
}

// ---- MEMKO-TOUCH 内核虚拟触摸 ----
json_t tool_ghost_tap(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("x") || !a.contains("y")) return c.fail(GGERR_BAD_REQUEST, "x,y required");
    if (!touch_num_in(a["x"], 0, GG_TOUCH_COORD_MAX) ||
        !touch_num_in(a["y"], 0, GG_TOUCH_COORD_MAX))
        return c.fail(GGERR_BAD_REQUEST, "x,y must be integers in 0..16383 (display coords)");
    c.params["x"] = a["x"];
    c.params["y"] = a["y"];
    if (a.contains("hold_ms")) {
        if (!touch_num_in(a["hold_ms"], 0, GG_TOUCH_MS_MAX))
            return c.fail(GGERR_BAD_REQUEST, "hold_ms must be 0..60000");
        c.params["hold_ms"] = a["hold_ms"];
    }
    return c.send(GGCMD_GHOST_TAP);
}
json_t tool_ghost_swipe(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("x1") || !a.contains("y1") || !a.contains("x2") || !a.contains("y2"))
        return c.fail(GGERR_BAD_REQUEST, "x1,y1,x2,y2 required");
    if (!touch_num_in(a["x1"], 0, GG_TOUCH_COORD_MAX) ||
        !touch_num_in(a["y1"], 0, GG_TOUCH_COORD_MAX) ||
        !touch_num_in(a["x2"], 0, GG_TOUCH_COORD_MAX) ||
        !touch_num_in(a["y2"], 0, GG_TOUCH_COORD_MAX))
        return c.fail(GGERR_BAD_REQUEST,
                      "x1,y1,x2,y2 must be integers in 0..16383 (display coords)");
    c.params["x1"] = a["x1"];
    c.params["y1"] = a["y1"];
    c.params["x2"] = a["x2"];
    c.params["y2"] = a["y2"];
    if (a.contains("ms")) {
        if (!touch_num_in(a["ms"], 1, GG_TOUCH_MS_MAX))
            return c.fail(GGERR_BAD_REQUEST, "ms must be 1..60000");
        c.params["ms"] = a["ms"];
    }
    return c.send(GGCMD_GHOST_SWIPE);
}

// ---- 状态/内核 ----
json_t tool_self_test(session_t::call_ctx_t &c, const json_t &) { return c.send(GGCMD_SELF_TEST); }
/* 内核状态（可选 op="reconnect"）。reconnect = 驱动热重连：KO 重载/回滚后不重启
 * agentd 恢复通道。失败由 agentd 回明确错误码，PC 侧只透传。
 * 不传 op 时 params 保持空对象，负载与旧版逐字节一致。 */
json_t tool_kernel_status(session_t::call_ctx_t &c, const json_t &a) {
    if (a.contains("op") && !a["op"].is_null()) {
        const std::string op = a["op"].is_string() ? a["op"].get<std::string>() : std::string();
        if (op != "reconnect") return c.fail(GGERR_BAD_REQUEST, "op 目前只支持 reconnect");
        c.params["op"] = op;
    }
    return c.send(GGCMD_KERNEL_STATUS);
}
json_t tool_status(session_t::call_ctx_t &c, const json_t &) { return c.ok(c.s->local_status()); }
json_t tool_shell(session_t::call_ctx_t &c, const json_t &a) {
    if (!c.cfg().shell_enabled)
        return c.fail(GGERR_SHELL_DISABLED, "shell disabled (set shell_enabled=true in config)");
    if (!a.contains("cmd")) return c.fail(GGERR_BAD_REQUEST, "cmd required");
    c.params["cmd"] = a["cmd"];
    return c.send(GGCMD_SHELL);
}
json_t tool_device_info(session_t::call_ctx_t &c, const json_t &) {
    return c.send(GGCMD_DEVICE_INFO);
}

/* 解除内核模块隐身：让 rmmod 重新可用，换驱动版本不必重启设备。
 * 只解除隐身，不卸载 —— 卸载要先停 agentd 再手工 rmmod。 */
json_t tool_module_unhide(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("module"))
        return c.fail(GGERR_BAD_REQUEST, "module required (\"mem\" or \"brk\")");
    c.params["module"] = a["module"];
    return c.send(GGCMD_MODULE_UNHIDE);
}

// ---- UI 联动（人和 AI 共用一个工作上下文）--------------------------------
//
// g_eng 是全局单例，UI 与 MCP 各开一条连接时，结果集和 attach 目标本来就是同一份。
// 要补的不是数据同步，而是"对方在干什么"：
//
//   memko_context     AI 读人手动搜了什么值/类型/区域、选中了哪一行
//   memko_ui_command  AI 让人面前的窗口执行动作（人不用把参数再敲一遍）
//
// 通道是 build/gg-shared/ 下的文件（见 server/shared_ctx.h）：不占端口、崩溃安全、
// 出问题 cat 一下就知道谁写了什么。UI 每 200ms 轮询指令。
//
// 只覆盖"看"和"定位"类操作（attach / 搜索 / 选中 / 读取 / 导出），不含 write / freeze
// —— 改内存走 memko_write 那条有 safe_mode 和审计的路径，不在这里开第二条。

json_t tool_context(session_t::call_ctx_t &c, const json_t &) {
    json_t out = json_t::object();
    json_t face;
    if (!ctx::load(&face)) {
        out["ui"] = json_t{{"running", false},
                           {"hint", "没读到 build/gg-shared/context.json —— memko-ui 没启动过，"
                                    "或者两个进程的 GG_SHARED_DIR / 工作目录不一致"}};
    } else {
        const bool alive = ctx::ui_alive(face);
        const long long age = ctx::now_secs() - face.value("ts", static_cast<long long>(0));
        out["ui"] = json_t{{"running", alive}, {"stale_secs", age}};
        // 死了的上下文仍有价值（能看到人最后在搜什么），所以状态字段照给，
        // 只是显式标出它是旧的 —— 别让 AI 把十分钟前的选中行当成当前值。
        out["ui"]["target"] = face.value("target", json_t::object());
        out["ui"]["search"] = face.value("search", json_t::object());
        out["ui"]["selected"] = face.value("selected", json_t::object());
        out["ui"]["results"] = face.value("results", json_t::object());
        out["ui"]["last_action"] = face.value("last_action", "");
        out["ui"]["log_tail"] = face.value("log_tail", json_t::array());
        out["ui"]["window"] = face.value("window", json_t::object());
        if (!alive)
            out["ui"]["hint"] = "上下文超过 3 秒没更新，memko-ui 可能已关闭；"
                                "下面的 search/selected 只是它最后的状态";
    }

    // 设备侧实时快照：文件里的 total 是 UI 上次刷新时的数字，可能已经变了
    // （比如 AI 刚搜过）。给一份当下的，AI 才不会拿旧数字推理。
    json_t live;
    if (c.device_call(GGCMD_RESULT_COUNT, json_t::object(), &live) == 0) out["device"] = live;
    return c.ok(out);
}

json_t tool_ui_command(session_t::call_ctx_t &c, const json_t &a) {
    const std::string op = a.value("op", "");
    static const char *OPS[] = {"attach", "search", "search_range", "fuzzy_init", "refine",
                                "select", "read",   "export",       "refresh"};
    bool known = false;
    for (const char *k : OPS)
        if (op == k) {
            known = true;
            break;
        }
    if (!known)
        return c.fail(GGERR_BAD_REQUEST,
                      "op 必须是 attach / search / search_range / fuzzy_init / refine / "
                      "select / read / export / refresh 之一");

    // 先确认对端活着。UI 没开时把命令写进去等于埋雷：用户下次开 UI 会执行
    // 一条几十分钟前的 attach。
    json_t face;
    if (!ctx::load(&face) || !ctx::ui_alive(face))
        return c.fail(GGERR_BUSY, "memko-ui 没在运行（context.json 缺失或超过 3 秒未更新）——"
                                  "先启动 build\\pc\\memko-ui.exe 再下发指令");

    static unsigned seq = 0;
    char idbuf[64];
    // id 带 pid + 时间戳：UI 靠它去重（同一个 id 只执行一次），
    // 单用递增计数器在多进程/重启后会撞。
    snprintf(idbuf, sizeof(idbuf), "%d-%lld-%u", static_cast<int>(GG_GETPID()), ctx::now_secs(),
             ++seq);

    json_t cmd;
    cmd["id"] = idbuf;
    cmd["op"] = op;
    cmd["args"] = a.value("args", json_t::object());
    cmd["ts"] = ctx::now_secs();
    if (!ctx::save_cmd(cmd))
        return c.fail(GGERR_INTERNAL, "写不了 build/gg-shared/cmd.json（目录不可写？）");

    // 等 UI 消费。UI 轮询 200ms，正常 1 秒内出结果；等满 5 秒就当它没处理
    // （比如 UI 卡在别的同步操作里），返回 queued 让调用方自己决定要不要重试。
    json_t res;
    for (int i = 0; i < 100; ++i) {
        if (ctx::load_result(&res) && res.value("id", std::string()) == idbuf) {
            json_t wrapped = json_t{{"op", op}, {"ok", res.value("ok", false)}};
            if (res.contains("data")) wrapped["data"] = res["data"];
            if (res.contains("err")) wrapped["err"] = res["err"];
            return c.ok(wrapped);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return c.ok(json_t{{"op", op},
                       {"queued", true},
                       {"id", idbuf},
                       {"hint", "UI 5 秒内没回执，指令仍留在队列里；"
                                "可以用 memko_context 看它有没有执行"}});
}

// ---- 硬件断点 ----
json_t tool_watch_set(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    c.params["op"] = "set";
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    if (a.contains("type")) c.params["type"] = a["type"];
    if (a.contains("len")) c.params["len"] = a["len"];
    return c.send(GGCMD_WATCH);
}
json_t tool_watch_poll(session_t::call_ctx_t &c, const json_t &) {
    c.params["op"] = "poll";
    return c.send(GGCMD_WATCH);
}
json_t tool_watch_inject(session_t::call_ctx_t &c, const json_t &a) {
    /* 调试: 手动构造命中, 走模块解析+回溯+预反汇编管道 */
    c.params["op"] = "inject";
    /* pc/fp/sp/lr 同样规范化：schema 写的是 string，客户端传数字时若原样透传，
     * JSON double 会丢掉 >2^53 的精度，且 agentd 侧要额外兜一次。 */
    for (const char *k : {"pc", "fp", "sp", "lr"}) {
        if (!a.contains(k)) continue;
        uint64_t v = 0;
        if (!parse_addr(a[k], &v))
            return c.fail(GGERR_BAD_REQUEST,
                          std::string(k) + " must be a non-negative integer or numeric string");
        c.params[k] = addr_to_wire(v);
    }
    return c.send(GGCMD_WATCH);
}
json_t tool_watch_clear(session_t::call_ctx_t &c, const json_t &a) {
    c.params["op"] = "clear";
    /* 可选 addr：只清这一个断点；不给则全清。 */
    if (a.contains("addr")) {
        if (!put_addr_param(a, c.params))
            return c.fail(GGERR_BAD_REQUEST,
                          "addr must be a non-negative integer or numeric string");
    }
    return c.send(GGCMD_WATCH);
}
json_t tool_disassemble(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("addr")) return c.fail(GGERR_BAD_REQUEST, "addr required");
    if (!put_addr_param(a, c.params))
        return c.fail(GGERR_BAD_REQUEST, "addr must be a non-negative integer or numeric string");
    if (a.contains("length")) c.params["length"] = a["length"];
    return c.send(GGCMD_DISASSEMBLE);
}

// ---- AI 标注库（本地 JSON 持久化, 不经过 agentd） ----
json_t tool_annotate_add(session_t::call_ctx_t &c, const json_t &a) {
    if (!a.contains("tag")) return c.fail(GGERR_BAD_REQUEST, "tag required");
    json_t saved = c.store().add(a);
    if (saved.is_null()) return c.fail(GGERR_BAD_REQUEST, "add failed");
    return c.ok(json_t{{"saved", saved}});
}
json_t tool_annotate_list(session_t::call_ctx_t &c, const json_t &a) {
    std::string tag = a.value("tag", "");
    return c.ok(c.store().list(tag));
}
json_t tool_annotate_get(session_t::call_ctx_t &c, const json_t &a) {
    std::string tag = a.value("tag", "");
    json_t saved = c.store().get(tag);
    if (saved.is_null()) return c.fail(GGERR_NOT_FOUND, "annotation not found: " + tag);
    return c.ok(saved);
}
json_t tool_annotate_remove(session_t::call_ctx_t &c, const json_t &a) {
    std::string tag = a.value("tag", "");
    bool removed = c.store().remove(tag);
    return c.ok(json_t{{"removed", removed}, {"tag", tag}});
}
json_t tool_annotate_context(session_t::call_ctx_t &c, const json_t &a) {
    std::string tag = a.value("tag", "");
    return c.ok(json_t{{"context", c.store().context_text(tag)}});
}

// ---- 分发表（单一数据源；与 schema.cpp::build() 的工具清单交叉校验见
//      tests/unit/check_dispatch_consistency.py）----
const tool_entry_t TOOLS[] = {
    {"memko_list_processes", tool_list_processes, false},
    {"memko_attach", tool_attach, false},
    {"memko_detach", tool_detach, false},
    {"memko_target_info", tool_target_info, false},
    {"memko_module_list", tool_module_list, false},

    {"memko_search", tool_search, false},
    {"memko_search_unknown_init", tool_search_unknown_init, false},
    {"memko_search_refine", tool_search_refine, false},
    {"memko_search_undo", tool_search_undo, false},
    {"memko_filter_results", tool_filter_results, false},
    {"memko_screen_diff", tool_screen_diff, false},
    {"memko_screen_watch_refine", tool_screen_watch_refine, false},
    {"memko_search_range", tool_search_range, false},
    {"memko_result_count", tool_result_count, false},
    {"memko_get_results", tool_get_results, false},
    {"memko_clear_results", tool_clear_results, false},
    {"memko_results_save", tool_results_save, false},
    {"memko_results_load", tool_results_load, false},
    {"memko_results_refresh", tool_results_refresh, false},
    {"memko_region_dump", tool_region_dump, false},
    {"memko_region_restore", tool_region_restore, true},
    {"memko_dump_list", tool_dump_list, false},
    {"memko_region_diff", tool_region_diff, false},

    {"memko_read", tool_read, false},
    {"memko_read_bytes", tool_read_bytes, false},
    {"memko_hex_dump", tool_read_bytes, false},
    {"memko_view_memory", tool_view_memory, false},
    {"memko_write", tool_write, true},
    {"memko_set_results", tool_set_results, true},
    {"memko_freeze", tool_freeze, true},
    {"memko_unfreeze", tool_unfreeze, true},
    {"memko_freeze_results", tool_freeze_results, true},
    {"memko_freeze_save", tool_freeze_save, false},
    {"memko_freeze_load", tool_freeze_load, true},

    {"memko_module_base", tool_module_base, false},
    {"memko_calc_offset", tool_calc_offset, false},
    {"memko_aob_resolve", tool_aob_resolve, false},
    {"memko_pointer_scan", tool_pointer_scan, false},
    {"memko_pointer_chain", tool_pointer_chain, false},
    {"memko_pointer_path", tool_pointer_path, false},
    {"memko_resolve_symbol", tool_resolve_symbol, false},

    {"memko_pause", tool_pause, true},
    {"memko_resume", tool_resume, true},

    {"memko_ghost_tap", tool_ghost_tap, true},
    {"memko_ghost_swipe", tool_ghost_swipe, true},

    {"memko_self_test", tool_self_test, false},
    {"memko_kernel_status", tool_kernel_status, false},
    {"memko_status", tool_status, false},
    {"memko_shell", tool_shell, true},
    {"memko_device_info", tool_device_info, false},
    {"memko_module_unhide", tool_module_unhide, true},

    {"memko_watch_set", tool_watch_set, true},
    {"memko_watch_poll", tool_watch_poll, false},
    {"memko_watch_inject", tool_watch_inject, false},
    {"memko_watch_clear", tool_watch_clear, true},
    {"memko_disassemble", tool_disassemble, false},

    {"memko_annotate_add", tool_annotate_add, false},
    {"memko_annotate_list", tool_annotate_list, false},
    {"memko_annotate_get", tool_annotate_get, false},
    {"memko_annotate_remove", tool_annotate_remove, false},
    {"memko_annotate_context", tool_annotate_context, false},

    // UI 联动：和 memko-ui 共用一份工作上下文
    {"memko_context", tool_context, false},
    {"memko_ui_command", tool_ui_command, false},
};

} // namespace

json_t session_t::call_tool(const std::string &name, const json_t &args) {
    /* HTTP 传输下 httplib 用线程池并发处理 POST /mcp，本函数会并发进入。
     * agent_client_t::mtx_ 只串行化单次 call，保护不到 client_.last_error_/last_outcome_ 的
     * 跨调用读写，也挡不住 device_call 的 close()+重放掐断另一个线程正在用的连接。
     * 用会话级锁把整次工具调用串起来。设备端本来单连接串行，没有额外代价。
     * local_status() 假定调用方持有本锁，不要自己再加（std::mutex 非递归）。 */
    std::lock_guard<std::mutex> lk(mtx_);
    for (const tool_entry_t &t : TOOLS) {
        if (name == t.name) {
            // 写操作在 safe_mode 下本地拒绝（双保险；表驱动 write_op 字段为单一数据源）
            if (t.write_op && cfg_.safe_mode) {
                return fail(GGERR_SAFE_MODE, "safe mode: " + name + " denied (read-only session)");
            }
            call_ctx_t c{this, json_t::object()};
            return t.fn(c, args);
        }
    }
    return fail(GGERR_BAD_REQUEST, "unknown tool: " + name);
}

} // namespace gg
