#include "app_state.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>


app_t g_app;

// ---- 异步任务（P1-7）----
// 纪律：worker 线程只跑 job 的 run 段 —— 只能 call_tool 和写 job 自己的
// outcome 字段，**绝不许碰 g_app / logf / ui_publish**（那些是 UI 线程的）。
// apply 段由 drain_completed() 在 UI 线程执行。慢操作（搜索家族 / attach /
// connect / 进程列表 / 模块列表 / 指针三件套）走 post_*；快操作（单地址
// 读写/冻结、undo、翻页）保持同步 —— wire 往返 ms 级，异步只会增加状态面。
gg::async_runner_t g_runner;


void logf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_app.log.push_back(buf);
    printf("%s\n", buf);
    if (g_app.log.size() > 400) g_app.log.erase(g_app.log.begin(), g_app.log.begin() + 200);
}

const char *TYPE_NAMES[] = {"byte", "word", "dword", "qword", "float", "double", "bytes"};
const char *REGION_NAMES[] = {"all", "anonymous", "writable"};
