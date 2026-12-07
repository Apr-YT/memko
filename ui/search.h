#pragma once

#include "app_state.h"

void refresh_results(int limit, bool quiet = false);
void do_exact_search();
void post_exact_search();
void do_range_search();
void post_range_search();
void do_unknown_init();
void post_unknown_init();
void do_refine(const char *op);
void post_refine(const char *op);
void do_undo();
void do_clear();
void do_read_one(uint64_t addr);
void do_write(uint64_t addr);
void do_freeze(uint64_t addr, const char *val);
void do_unfreeze(uint64_t addr);
void results_maybe_auto_refresh();
