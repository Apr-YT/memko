// schema.h — MCP 工具注册表
#pragma once

#include <string>
#include <vector>

#include "../../third_party/json.hpp"

namespace gg {

using json_t = nlohmann::json;

struct tool_def_t {
    std::string name;
    std::string description;
    json_t input_schema;
};

// 返回全部工具定义（MCP tools/list）
const std::vector<tool_def_t> &tool_defs();

} // namespace gg
