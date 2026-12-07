#pragma once

#include <string>
#include "../server/session.h"

using json_t = nlohmann::json;

struct tool_result_t {
    bool ok = false;
    json_t data;
    std::string err;
};
tool_result_t call_tool(gg::session_t *sess, const char *name, const json_t &args);
std::string format_bits(const std::string &raw, int type_idx);
int type_idx_from_name(const std::string &s);
bool parse_num(const char *s, uint64_t *out);
bool value_syntax_ok(const char *s, int type_idx);
