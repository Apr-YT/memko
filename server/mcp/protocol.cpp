// protocol.cpp — MCP JSON-RPC 处理
//
// 错误分层约定（对外只暴露标准 JSON-RPC 码，内部细节进 stderr）：
//   -32700  Parse error        —— 根本不是 JSON
//   -32600  Invalid Request    —— 是 JSON 但缺必需字段（method 缺失/类型错）
//   -32601  Method not found   —— 方法名不认识
//   -32602  Invalid params     —— 方法认识但参数不合法
//   -32603  Internal error     —— 服务端自身异常，不回传堆栈或路径
// 设备通信类错误仍走 tools/call 的 isError + 业务错误码，不与协议层混淆。
#include "protocol.h"

#include <iostream>
#include <utility>

namespace gg {

namespace {

// 协议错误不再用异常传递：handle_request 通过 err_code / err_msg 返回错误码，
// 自研代码零 throw。try/catch 只兜第三方 nlohmann 的解析与取值异常。

std::string make_error(const json_t &id, int code, const std::string &msg) {
    json_t err;
    err["jsonrpc"] = "2.0";
    err["id"] = id;
    err["error"] = {{"code", code}, {"message", msg}};
    return err.dump();
}

} // namespace

std::string mcp_protocol_t::handle(const std::string &raw) {
    json_t msg;
    try {
        msg = json_t::parse(raw);
    } catch (...) {
        return make_error(nullptr, -32700, "Parse error");
    }

    // 单条消息处理；批量数组复用同一份逻辑。
    auto handle_one = [this](const json_t &m) -> std::string {
        if (!m.is_object()) return make_error(nullptr, -32600, "Invalid Request");

        // 通知（无 id）：即使方法不认识也不能回复
        if (!m.contains("id")) return "";

        if (!m.contains("method") || !m["method"].is_string())
            return make_error(m["id"], -32600, "Invalid Request");

        json_t resp;
        resp["jsonrpc"] = "2.0";
        resp["id"] = m["id"];

        try {
            int err_code = 0;
            std::string err_msg;
            json_t result = handle_request(m, &err_code, &err_msg);
            if (err_code) {
                resp.erase("result");
                resp["error"] = {{"code", err_code}, {"message", err_msg}};
            } else {
                resp["result"] = std::move(result);
            }
        } catch (const std::exception &e) {
            // 详细原因只进服务端日志：不回传内部路径、文件名或异常原文
            std::cerr << "[memko-mcp] internal error handling " << m["method"].get<std::string>()
                      << ": " << e.what() << "\n";
            resp.erase("result");
            resp["error"] = {{"code", -32603}, {"message", "Internal error"}};
        }
        /* dump 也要在防线内：结果里含无效 UTF-8（读内存数据转字符串很常见）
         * 时 dump() 抛 type_error.316，此前它在 try 外 —— 未捕获异常直接
         * terminate 整个进程，表现为「server 莫名退出」。 */
        try {
            return resp.dump();
        } catch (const std::exception &e) {
            std::cerr << "[memko-mcp] response not serializable: " << e.what() << "\n";
            return make_error(m["id"], -32603, "Internal error: response not serializable");
        }
    };

    /* JSON-RPC 2.0 批量请求。MCP 2024-11-05 建立在 JSON-RPC 2.0 之上，数组是合法输入：
     * 旧实现把数组一律判成 Invalid Request，会把「客户端把并发 tools/call 合并成一个
     * batch」变成一批无法配对的 id:null 错误，调用方要么挂死要么判协议错。
     * 批量规则：逐条处理；通知不出现在响应里；整批都是通知时不回复任何内容。 */
    if (msg.is_array()) {
        if (msg.empty()) return make_error(nullptr, -32600, "Invalid Request: empty batch");
        json_t out = json_t::array();
        for (const auto &item : msg) {
            std::string one = handle_one(item);
            if (one.empty()) continue;
            try {
                out.push_back(json_t::parse(one));
            } catch (...) {
                out.push_back({{"jsonrpc", "2.0"},
                               {"id", nullptr},
                               {"error", {{"code", -32603}, {"message", "Internal error"}}}});
            }
        }
        if (out.empty()) return "";
        return out.dump();
    }

    return handle_one(msg);
}

json_t mcp_protocol_t::handle_request(const json_t &msg, int *err_code, std::string *err_msg) {
    std::string method = msg.value("method", "");
    json_t params = msg.contains("params") ? msg["params"] : json_t::object();

    if (method == "initialize") {
        json_t result;
        result["protocolVersion"] = "2024-11-05";
        result["capabilities"] = {{"tools", {{"listChanged", false}}}};
        result["serverInfo"] = {{"name", "memko-mcp"}, {"version", "1.0.0"}};
        return result;
    }
    if (method == "notifications/initialized" || method == "initialized") {
        return json_t::object();
    }
    if (method == "ping") {
        return json_t::object();
    }
    if (method == "tools/list") {
        json_t result;
        result["tools"] = json_t::array();
        for (const auto &t : tool_defs()) {
            json_t tj;
            tj["name"] = t.name;
            tj["description"] = t.description;
            tj["inputSchema"] = t.input_schema;
            result["tools"].push_back(tj);
        }
        return result;
    }
    if (method == "tools/call") {
        if (!params.is_object()) {
            *err_code = -32602;
            *err_msg = "Invalid params: params must be an object";
            return json_t();
        }
        if (!params.contains("name") || !params["name"].is_string()) {
            *err_code = -32602;
            *err_msg = "Invalid params: name is required";
            return json_t();
        }
        json_t args = json_t::object();
        if (params.contains("arguments")) {
            if (!params["arguments"].is_object()) {
                *err_code = -32602;
                *err_msg = "Invalid params: arguments must be an object";
                return json_t();
            }
            args = params["arguments"];
        }
        json_t call_result = session_.call_tool(params["name"].get<std::string>(), args);
        json_t result;
        result["content"] = call_result.value("content", json_t::array());
        result["isError"] = call_result.value("isError", false);
        return result;
    }
    if (method == "resources/list" || method == "prompts/list") {
        json_t result;
        result[method == "resources/list" ? "resources" : "prompts"] = json_t::array();
        return result;
    }

    *err_code = -32601;
    *err_msg = "Method not found: " + method;
    return json_t();
}

} // namespace gg
