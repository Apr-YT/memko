#pragma once

#include "../server/session.h"

bool load_config(gg::server_config_t *cfg);
void refresh_procs();
void post_refresh_procs();
void do_connect();
void post_connect();
void attach_pid(int pid);
void post_attach(int pid);
