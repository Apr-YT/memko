// protocol.h — MCP JSON-RPC 协议处理（initialize/tools/list/tools/call/ping）
#pragma once

#include <string>

#include "schema.h"
#include "../session.h"

namespace gg {

class mcp_protocol_t {
  public:
    explicit mcp_protocol_t(session_t &session) : session_(session) {}

    // 处理一条 JSON-RPC 消息。返回响应 JSON 字符串（通知/未知返回空串）。
    std::string handle(const std::string &raw);

  private:
    // 返回 result；协议错误通过 err_code / err_msg 回传，自研代码不抛异常。
    json_t handle_request(const json_t &msg, int *err_code, std::string *err_msg);
    session_t &session_;
};

} // namespace gg
