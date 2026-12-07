#pragma once

#include "app_state.h"
#include "tool_layer.h"

void copy_text(const std::string &s);
std::string err_text(const std::string &err);
bool resolve_addr_expr(const std::string &expr_in, uint64_t *out_addr, std::string *err);
bool expr_is_plain_addr(const std::string &expr);
void take_modules_json(const json_t &data);
bool load_modules_sync();
void track_save();
void track_load();
int track_find(uint64_t addr);
void track_add(uint64_t addr, const char *label, int type_idx, const char *value,
               const char *expr = nullptr);
void track_add_expr(const char *expr_in, const char *label, int type_idx);
bool track_read_one(int idx);
void add_page_to_track(int n);
void track_maybe_auto_refresh();
void draw_track_window();
