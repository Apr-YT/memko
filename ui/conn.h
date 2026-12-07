#pragma once

// 会话/连接生命周期（配置加载、进程列表、连接/附着及异步投递）。
// 文件名刻意避开 server/session.h 同名：ui/ 内裸名 "session.h" 唯一指向 server 那份。
#include "session.h"

bool load_config(gg::server_config_t *cfg);
void refresh_procs();
void post_refresh_procs();
void do_connect();
void post_connect();
void attach_pid(int pid);
void post_attach(int pid);
