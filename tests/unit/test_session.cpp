// test_session.cpp — session 层枚举校验回归用例
//
// 被测对象：server_config_t 新增的 export_dir / max_save_bytes，以及
// session_t::call_ctx_t 的 put_type / put_region / put_op。
//
// 语义要求（与实现注释一致）：
//   - 显式传入但非法的枚举值 → 返回 false，且不得把任何默认值写进 params
//     （调用方据此 fail(GGERR_BAD_REQUEST)，绝不能静默变成另一种合法操作）
//   - 字段缺失（null）→ 返回 true，落到默认值 dword / anonymous / changed
//
// 用例全部走真实实现，不做 mock：默认值路径直接调 call_ctx_t（不触发网络），
// 端到端路径调 session_t::call_tool，非法枚举在 device_call 之前就该被拒。
#include "../../server/session.h"
#include "fake_agentd.h"

#include <cstdio>
#include <string>

namespace {

int error_code_of(const nlohmann::json& result) {
    if (!result.contains("content") || !result["content"].is_array() ||
        result["content"].empty())
        return -1;
    const nlohmann::json& cell = result["content"][0];
    if (!cell.contains("text") || !cell["text"].is_string()) return -1;
    try {
        nlohmann::json inner = nlohmann::json::parse(cell["text"].get<std::string>());
        if (inner.contains("error") && inner["error"].contains("code"))
            return inner["error"]["code"].get<int>();
    } catch (...) {
        return -1;
    }
    return -1;
}

}  // namespace

int main() {
    using json_t = nlohmann::json;
    int fails = 0;
    auto check = [&](bool c, const char* m) {
        if (!c) { std::printf("FAIL: %s\n", m); fails++; }
        else std::printf("ok  : %s\n", m);
    };

    gg::server_config_t cfg;
    cfg.annotations_file = "build/pc/_test_session_annotations.json";   // 不碰真实标注库
    check(cfg.export_dir == "exports", "config: export_dir defaults to exports");
    check(cfg.max_save_bytes == 256u * 1024u * 1024u, "config: max_save_bytes defaults to 256MiB");

    /* 假 agentd：f2 的 force=0 用例会真的走 device_call（它要证明"视同未传"）。
     * 没有假端就会去连本机 34127，连不上再走 20s 的指数退避 —— 单测凭空慢
     * 二十秒，而且结论取决于本机是否恰好跑着真 agentd + adb forward。 */
    fake::FakeAgentd fake;
    if (!fake.start()) {
        std::printf("FAIL: fake agentd cannot listen on 127.0.0.1\n");
        return 1;
    }
    cfg.agent_port = fake.port();

    gg::session_t s(cfg);

    // ---- d1) put_type ----
    {
        gg::session_t::call_ctx_t c{&s, json_t::object()};
        check(c.put_type(json_t("nope")) == false, "d1) put_type(\"nope\") == false");
        check(!c.params.contains("type"), "d1) put_type(\"nope\") writes no default into params");
        check(c.put_type(json_t(999)) == false, "d1) put_type(999) == false (out of range)");
        check(c.put_type(json_t(0)) == false, "d1) put_type(0) == false (below VT_BYTE)");
        check(!c.params.contains("type"), "d1) rejected values leave params untouched");

        check(c.put_type(json_t()) == true, "d1) put_type(missing) == true");
        check(c.params.value("type", -1) == VT_DWORD, "d1) put_type(missing) -> VT_DWORD");
        check(c.put_type(json_t("qword")) == true, "d1) put_type(\"qword\") == true");
        check(c.params.value("type", -1) == VT_QWORD, "d1) put_type(\"qword\") -> VT_QWORD");
    }

    // ---- d2) put_region ----
    {
        gg::session_t::call_ctx_t c{&s, json_t::object()};
        check(c.put_region(json_t("writablee")) == false, "d2) put_region(\"writablee\") == false");
        check(!c.params.contains("region"), "d2) put_region invalid writes no default into params");
        check(c.put_region(json_t(0)) == false, "d2) put_region(0) == false (out of range)");
        check(c.put_region(json_t()) == true, "d2) put_region(missing) == true");
        check(c.params.value("region", -1) == REGION_ANONYMOUS,
              "d2) put_region(missing) -> REGION_ANONYMOUS");
        check(c.put_region(json_t("writable")) == true, "d2) put_region(\"writable\") == true");
        check(c.params.value("region", -1) == REGION_WRITABLE, "d2) put_region(\"writable\") -> REGION_WRITABLE");
    }

    // ---- d3) put_op ----
    {
        gg::session_t::call_ctx_t c{&s, json_t::object()};
        check(c.put_op(json_t("up")) == false, "d3) put_op(\"up\") == false");
        check(!c.params.contains("op"), "d3) put_op invalid writes no default into params");
        check(c.put_op(json_t(99)) == false, "d3) put_op(99) == false (out of range)");
        check(c.put_op(json_t()) == true, "d3) put_op(missing) == true");
        check(c.params.value("op", -1) == REFINE_CHANGED, "d3) put_op(missing) -> REFINE_CHANGED");
        check(c.put_op(json_t("increased")) == true, "d3) put_op(\"increased\") == true");
        check(c.params.value("op", -1) == REFINE_INCREASED, "d3) put_op(\"increased\") -> REFINE_INCREASED");
        /* schema 把 undo 列在 op 枚举里：字符串与数字 0 都必须被认（原来字符串漏映射，
         * memko_search_refine(op="undo") 报 invalid op）。 */
        check(c.put_op(json_t("undo")) == true, "d3) put_op(\"undo\") == true");
        check(c.params.value("op", -1) == REFINE_UNDO, "d3) put_op(\"undo\") -> REFINE_UNDO (0)");
        check(c.put_op(json_t(0)) == true, "d3) put_op(0) == true (undo)");
        check(c.params.value("op", -1) == REFINE_UNDO, "d3) put_op(0) -> REFINE_UNDO");
        check(c.put_op(json_t(-1)) == false, "d3) put_op(-1) == false");
    }

    // ---- d4) 端到端：非法枚举必须变成 GGERR_BAD_REQUEST，且不碰设备 ----
    {
        json_t r = s.call_tool("memko_search", json_t{{"value", "100"}, {"type", "nope"}});
        check(r.value("isError", false) == true, "d4) memko_search bad type -> isError");
        check(error_code_of(r) == GGERR_BAD_REQUEST, "d4) memko_search bad type -> GGERR_BAD_REQUEST");

        r = s.call_tool("memko_search", json_t{{"value", "100"}, {"region", "everywhere"}});
        check(r.value("isError", false) == true, "d4) memko_search bad region -> isError");
        check(error_code_of(r) == GGERR_BAD_REQUEST, "d4) memko_search bad region -> GGERR_BAD_REQUEST");

        r = s.call_tool("memko_search_refine", json_t{{"op", "sideways"}});
        check(r.value("isError", false) == true, "d4) memko_search_refine bad op -> isError");
        check(error_code_of(r) == GGERR_BAD_REQUEST, "d4) memko_search_refine bad op -> GGERR_BAD_REQUEST");
    }

    // ---- f1) 负数字符串地址必须被拒 ----
    // strtoull 接受前导 '-' 并做模运算："-1" → 0xFFFFFFFFFFFFFFFF，且不设 ERANGE。
    // 旧实现在 dispatch 的集中校验里只看 endptr/ERANGE，负地址会漏过去。
    {
        json_t r = s.call_tool("memko_read", json_t{{"addr", "-1"}, {"type", "dword"}});
        check(r.value("isError", false) == true, "f1) addr=\"-1\" -> isError");
        check(error_code_of(r) == GGERR_BAD_REQUEST, "f1) addr=\"-1\" -> GGERR_BAD_REQUEST");

        r = s.call_tool("memko_read", json_t{{"addr", "-0x10"}, {"type", "dword"}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "f1) addr=\"-0x10\" -> GGERR_BAD_REQUEST");

        r = s.call_tool("memko_read_bytes", json_t{{"addr", "-1"}, {"len", 4}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "f1) memko_read_bytes addr=\"-1\" rejected");

        // 落盘分支（save_to）原先自带一份内联地址解析，漏了前导 '-'："-0x1000" 会被
        // 当成 2^64-4096 的合法地址放行。现在与非落盘分支共用 parse_addr，且在碰设备之前就拒。
        fake.clear();
        r = s.call_tool("memko_read_bytes",
                        json_t{{"addr", "-0x1000"}, {"len", 4}, {"save_to", "f1_neg.bin"}});
        check(error_code_of(r) == GGERR_BAD_REQUEST,
              "f1) save_to addr=\"-0x1000\" -> GGERR_BAD_REQUEST");
        check(fake.count() == 0, "f1) save_to 负地址一条都没有发到设备");
    }

    // ---- f2) force 参数已永久禁用 ----
    // 历史：旧写法 a["force"].get<int>() 对 "abc" 抛 json_t::type_error，被协议层
    // 统一吞成 -32603（参数错报成服务端故障）。
    // 现在 schema 不再声明 force，且传 1 必须**明确拒绝**：rw-driver 的
    // is_force_read 在本机内核上会 panic，静默忽略会让调用方以为强制读生效了。
    {
        json_t r = s.call_tool("memko_read", json_t{{"addr", "0x1000"}, {"force", "abc"}});
        check(r.value("isError", false) == true, "f2) force=\"abc\" -> isError");
        check(error_code_of(r) == GGERR_BAD_REQUEST, "f2) force=\"abc\" -> GGERR_BAD_REQUEST");

        r = s.call_tool("memko_read", json_t{{"addr", "0x1000"}, {"force", 2}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "f2) force=2 -> GGERR_BAD_REQUEST");

        // 传 1 现在是显式拒绝（不是"放行后由设备端拒"）
        r = s.call_tool("memko_read", json_t{{"addr", "0x1000"}, {"force", 1}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "f2) force=1 -> GGERR_BAD_REQUEST (disabled)");

        // force=0 视同未传：必须继续走 device_call，且请求内容不受影响。
        // 假 agentd 让这条断言有判别力 —— 不只是"不是 BAD_REQUEST"，而是
        // 真的发出了一条 GGCMD_READ、addr 规范化成 "0x1000"、且 payload 里
        // 没有 force 键（force 不是设备端参数）。
        fake.clear();
        r = s.call_tool("memko_read", json_t{{"addr", "0x1000"}, {"force", 0}});
        check(error_code_of(r) != GGERR_BAD_REQUEST, "f2) force=0 still accepted");
        auto q = fake.last();
        check(q.cmd == GGCMD_READ, "f2) force=0 -> request actually sent (GGCMD_READ)");
        check(q.params.value("addr", std::string()) == "0x1000", "f2) force=0 -> addr forwarded");
        check(!q.params.contains("force"), "f2) force never reaches the device payload");
    }

    // ---- g1) 触摸坐标/时长校验：负数、超限、非整数在 PC 端就拒，不碰设备 ----
    // 原来直接把参数转发：负数到 agentd 被 (uint32_t)valuedouble 强转（未定义行为）。
    {
        fake.clear();
        json_t r = s.call_tool("memko_ghost_tap", json_t{{"x", -1}, {"y", 10}});
        check(r.value("isError", false) == true, "g1) ghost_tap x=-1 -> isError");
        check(error_code_of(r) == GGERR_BAD_REQUEST, "g1) ghost_tap x=-1 -> BAD_REQUEST");
        r = s.call_tool("memko_ghost_tap", json_t{{"x", 10}, {"y", 16384}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "g1) ghost_tap y=16384 -> BAD_REQUEST");
        r = s.call_tool("memko_ghost_tap", json_t{{"x", 1.5}, {"y", 10}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "g1) ghost_tap x=1.5 -> BAD_REQUEST");
        r = s.call_tool("memko_ghost_tap", json_t{{"x", 10}, {"y", 10}, {"hold_ms", -5}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "g1) ghost_tap hold_ms=-5 -> BAD_REQUEST");
        r = s.call_tool("memko_ghost_swipe",
                        json_t{{"x1", 0}, {"y1", 0}, {"x2", 100}, {"y2", 100}, {"ms", 0}});
        check(error_code_of(r) == GGERR_BAD_REQUEST, "g1) ghost_swipe ms=0 -> BAD_REQUEST");
        check(fake.count() == 0, "g1) 非法触摸参数一条都没有发到设备");

        r = s.call_tool("memko_ghost_tap", json_t{{"x", 10}, {"y", 10}});
        check(error_code_of(r) != GGERR_BAD_REQUEST, "g1) ghost_tap 合法坐标被放行");
        auto q = fake.last();
        check(q.cmd == GGCMD_GHOST_TAP && q.params.value("x", -1) == 10,
              "g1) 合法 tap 到达设备，坐标原样");
        r = s.call_tool("memko_ghost_swipe",
                        json_t{{"x1", 0}, {"y1", 0}, {"x2", 16383}, {"y2", 16383}, {"ms", 1}});
        check(error_code_of(r) != GGERR_BAD_REQUEST, "g1) ghost_swipe 边界值（16383 / ms=1）被放行");
    }

    // ---- h1) save_to 长度上限：超过 max_save_bytes 的在碰设备和建文件之前就拒 ----
    // len 直接来自调用方，笔误多打几个零会让分段循环打上万次设备调用。上限来自配置，
    // 这里把它调小到 1KB，并验证边界：恰好等于上限必须放行（把 > 写成 >= 会被这条抓到）。
    // 另起一个假 agentd：它一次只服务一条连接，而会话析构不会关闭连接（agent_client_t
    // 没有析构函数）——与上面的会话 s 共用一个假端时，后来者只能等到重连预算耗尽。
    {
        fake::FakeAgentd fake_small;
        if (!fake_small.start()) {
            std::printf("FAIL: h1 fake agentd cannot listen on 127.0.0.1\n");
            return 1;
        }
        gg::server_config_t cfg_small = cfg;
        cfg_small.agent_port = fake_small.port();
        cfg_small.max_save_bytes = 1024;
        cfg_small.export_dir = "build/pc/_test_session_exports";
        gg::session_t s_small(cfg_small);
        json_t r = s_small.call_tool(
            "memko_read_bytes", json_t{{"addr", "0x1000"}, {"len", 1025}, {"save_to", "h1.bin"}});
        check(error_code_of(r) == GGERR_BAD_REQUEST,
              "h1) save_to len=1025 > max 1024 -> GGERR_BAD_REQUEST");
        check(fake_small.count() == 0, "h1) 超限长度一条都没有发到设备");

        r = s_small.call_tool("memko_read_bytes",
                              json_t{{"addr", "0x1000"}, {"len", 1024}, {"save_to", "h1.bin"}});
        check(error_code_of(r) != GGERR_BAD_REQUEST, "h1) save_to len=1024 == max 被放行");
        check(fake_small.count() == 1 && fake_small.last().cmd == GGCMD_READ_BYTES &&
                  fake_small.last().params.value("len", -1LL) == 1024,
              "h1) 边界值真的发到了设备（一条 READ_BYTES，len=1024）");
        /* 假 agentd 不回 hex：整段按缺失补 0，留在 .part，不升级成正式文件。
         * 临时目录在 build/ 下（不入库），用完把文件删掉。 */
        std::remove("build/pc/_test_session_exports/h1.bin.part");
        fake_small.stop();
    }

    fake.stop();

    std::printf(fails ? "\n== FAILED: %d ==\n" : "\n== ALL PASS ==\n", fails);
    return fails ? 1 : 0;
}
