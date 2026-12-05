// session.h — MCP 工具会话：持有 agent_client_t，实现全部工具
#pragma once

#include <list>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "annotations.h"
#include "device/agent_client.h"
#include "../third_party/json.hpp"

namespace gg {

using json_t = nlohmann::json;

struct server_config_t {
    std::string transport = "stdio"; // stdio | http
    int http_port = 8788;
    std::string http_host = "127.0.0.1"; // http 绑定地址（默认仅本机）
    std::string http_token; // http 鉴权 bearer token（空=不鉴权；绑 0.0.0.0 时强制要求）
    std::string adb = "adb";
    std::string serial;
    int agent_port = 34127; // 设备端 agentd 端口（hide 改造 2026-08-18）
    std::string wire_key;   // wire 握手密钥：必须与 agentd --wire-key 一致
    bool safe_mode = false;
    bool shell_enabled = false;
    size_t result_cap = 100000;
    std::string annotations_file = "annotations.json"; // AI 标注库持久化路径
    std::string export_dir = "exports";                // save_to 落盘根目录：工具只能写到这里面
    size_t max_save_bytes = 256u * 1024u * 1024u;      // 单次 save_to 读取总量上限
};

class session_t {
  public:
    explicit session_t(server_config_t cfg);

    // 执行 MCP 工具调用（name + args）→ MCP 结果对象（含 content/isError）
    json_t call_tool(const std::string &name, const json_t &args);

    // memko_status 用：本地会话概览
    json_t local_status();

    // 表驱动 handler 上下文（M1）：C++11 嵌套类是外层隐式 friend，
    // 可访问 session_t 的 private 成员；handler 只经 ctx 与 session_t 交互。
    // 注意：自由函数 handler 不能直接 c.s->private（访问控制按静态上下文），
    // 因此 private 能力统一经以下封装方法暴露。
    struct call_ctx_t {
        session_t *s;
        json_t params;             // handler 填充的 agentd 参数
        json_t send(uint16_t cmd); // 请求 agentd 并包装成功/失败
        json_t fail(int code, const std::string &msg) { return s->fail(code, msg); }

        int norm_type(const json_t &t) { return s->norm_type(t); }
        int norm_region(const json_t &r) { return s->norm_region(r); }
        int norm_op(const json_t &o) { return s->norm_op(o); }

        // 显式传入但非法的枚举值不能静默变成另一种合法操作：返回 false，
        // 调用方必须 fail(GGERR_BAD_REQUEST)。字段缺失仍走默认值（兼容旧客户端）。
        bool put_type(const json_t &t) {
            int v = norm_type(t);
            if (v < 0) return false;
            params["type"] = v;
            return true;
        }
        bool put_region(const json_t &r) {
            /* region 缺省值依赖 module：
             *   - 给了 module：范围已被模块名限死，默认扫该模块的**全部可读段**
             *     （REGION_ALL）。否则搜特征码会一个都搜不到 —— 默认的
             *     REGION_ANONYMOUS 只含匿名可写段（堆/栈），而 .so 的代码段是
             *     r-xp，既非匿名也不可写。实测：不带 region 搜 libc 里的函数序言
             *     返回 0，带 region="all" 返回 206。
             *   - 没给 module：保持 REGION_ANONYMOUS。这是数值搜索的常见场景
             *     （改血量/金币这类堆上变量），扫全进程会慢一个量级。
             *
             * 必须在 server 侧定这个缺省：agentd 收到的 params 里 region 字段
             * 总是存在（这里总会写），agentd 那边判断「用户没传」已经晚了。
             */
            int v;
            if (r.is_null()) {
                bool has_module = params.contains("module") && params["module"].is_string() &&
                                  !params["module"].get<std::string>().empty();
                v = has_module ? REGION_ALL : REGION_ANONYMOUS;
            } else {
                v = norm_region(r);
            }
            if (v < 0) return false;
            params["region"] = v;
            return true;
        }
        // module（可选）：搜索限定在某模块内。只做类型/非空校验，不校验
        // 存在性 —— agentd 拿得到真实 maps，"module not found" 那里报得准。
        bool put_module(const json_t &m) {
            if (m.is_null()) return true; // 未传 = 不过滤
            if (!m.is_string() || m.get<std::string>().empty()) return false;
            params["module"] = m;
            return true;
        }
        bool put_op(const json_t &o) {
            int v = norm_op(o);
            if (v < 0) return false;
            params["op"] = v;
            return true;
        }
        json_t ok(const json_t &data) { return s->ok(data); }
        // 参数名用 req 而不是 params：后者会遮蔽同名成员（-Wshadow），
        // 一旦某处写成 device_call(cmd, params, ...) 传的就是成员本身，语义容易看错。
        int device_call(uint16_t cmd, const json_t &req, json_t *out) {
            return s->device_call(cmd, req, out);
        }
        annotation_store_t &store() { return s->store_; }
        /* 屏幕差分基线：自由函数 handler 访问不到 session_t 的 private，
         * 只能经 call_ctx_t（嵌套类是外层隐式 friend）转一手。
         * 基线表有 32 键上限 + LRU 淘汰，所以只能经这两个方法访问（都会记最近使用），
         * 不允许直接拿 map 引用乱写。调用方必须已持有 screen_mtx()。 */
        std::mutex &screen_mtx() { return s->screen_mtx_; }
        std::vector<unsigned char> *screen_frame_get(const std::string &key) {
            return s->screen_frame_get_locked(key);
        }
        void screen_frame_put(const std::string &key, std::vector<unsigned char> frame) {
            return s->screen_frame_put_locked(key, std::move(frame));
        }
        const server_config_t &cfg() { return s->cfg_; }
        const std::string &last_error_() { return s->client_.last_error_; }
    };

  private:
    int device_call(uint16_t cmd, const json_t &req, json_t *out);

    json_t ok(const json_t &data); // 成功结果包装
    json_t fail(int code, const std::string &msg);

    static int norm_type(const json_t &t);   // "dword"→3 等；缺省 dword
    static int norm_region(const json_t &r); // "anonymous"→1 等；缺省 anonymous
    static int norm_op(const json_t &o);     // "increased"→1 等；缺省 changed

    /* 屏幕基线表的两个访问原语（调用方须持 screen_mtx_）。
     * get 命中时把 key 提到 LRU 头部；put 会淘汰最久未用的键，见 SCREEN_MAX_KEYS。 */
    std::vector<unsigned char> *screen_frame_get_locked(const std::string &key);
    void screen_frame_put_locked(const std::string &key, std::vector<unsigned char> frame);

    server_config_t cfg_;
    agent_client_t client_;
    annotation_store_t store_;
    std::mutex mtx_;
    /* 屏幕差分基线（memko_screen_diff）：key = "x:y:w:h"，值是上一次的降采样灰度帧。
     * 用独立锁：device_call 不持 mtx_，混用会让差分和工具调用互相等。
     *
     * 上限 32 键 + LRU：每个基线是一整帧 ROI 灰度（最大约几十 KB），无限增长
     * 会被"每次换坐标"的调用慢慢吃干内存。淘汰对调用方是透明的 —— 被淘汰的
     * 区域下次调用重建基线（返回 baseline=true），只损失一次比较，不报错。 */
    static constexpr size_t SCREEN_MAX_KEYS = 32;
    std::mutex screen_mtx_;
    std::map<std::string, std::vector<unsigned char>> screen_frames_;
    std::list<std::string> screen_lru_; // 头部 = 最近使用；只含 screen_frames_ 里存在的键
};

} // namespace gg
