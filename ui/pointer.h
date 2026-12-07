#pragma once

#include "app_state.h"
#include "tool_layer.h"

struct pp_job_t {
    tool_result_t tr;
    char addr[64] = "";
    char module[64] = "";
    char type[8] = "qword";
    int depth = 2;
    int lookback = 0x1000;
    bool autosave = false; /* 从结果表发起：完成后自动挑一条链入簿 */
};
void apply_pointer_path(pp_job_t *j);
void exec_pointer_path(gg::session_t *sess, pp_job_t *j);
void do_pointer_chain();
void do_pointer_scan();
void do_resolve_symbol();
void post_path_for_addr(uint64_t addr, bool autosave);
std::string pp_expr(const ptr_path_row_t &c);
void pp_save_to_track(const ptr_path_row_t &c);
void draw_modules_window();
void draw_pointer_window();
