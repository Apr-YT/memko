// memko-ui — PC 侧内存搜索界面（imgui + Win32 + D3D11）
//
// 设计取向：
//   - **零第三方运行时依赖**：imgui 源码内联，窗口/D3D11 全用系统库。
//   - **不碰 agentd 协议**：全部操作走 server 的 session_t::call_tool，与 MCP
//     客户端同一条路径 —— 协议改了这里不用跟着改。
//   - 配置读 configs/server.json，与 memko-mcp.exe 同源（含 adb/serial/wire_key）。
//
// 用法：在项目根目录运行 build\pc\memko-ui.exe（配置是相对路径）。
#include <windows.h>
#include <d3d11.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "../server/session.h"

// 异步任务队列（P1-7）：阻塞的 call_tool 丢 worker 线程，UI 线程只做展示。
// 并发语义见该头文件注释与 tests/unit/test_async_runner.cpp。
#include "async_runner.h"

// UI <-> AI 的共享工作上下文（文件通道，见该头文件的说明）
#include "../server/shared_ctx.h"
#include "app_state.h"
#include "tool_layer.h"
#include "session.h"
#include "search.h"
#include "view.h"
#include "track.h"
#include "batch.h"
#include "pointer.h"
#include "ai_link.h"
#include "gui.h"

// ===========================================================================
// D3D11 设备
// ===========================================================================
static ID3D11Device *g_pd3dDevice = nullptr;
static ID3D11DeviceContext *g_pd3dDeviceContext = nullptr;
static IDXGISwapChain *g_pSwapChain = nullptr;
static ID3D11RenderTargetView *g_mainRenderTargetView = nullptr;

static void create_render_target() {
    ID3D11Texture2D *back = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
        g_pd3dDevice->CreateRenderTargetView(back, nullptr, &g_mainRenderTargetView);
        back->Release();
    }
}

static void cleanup_render_target() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

static bool create_device_d3d(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL got;
    const D3D_FEATURE_LEVEL levels[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    if (D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                      D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &got,
                                      &g_pd3dDeviceContext) != S_OK)
        return false;
    create_render_target();
    return true;
}

static void cleanup_device_d3d() {
    cleanup_render_target();
    if (g_pSwapChain) {
        g_pSwapChain->Release();
        g_pSwapChain = nullptr;
    }
    if (g_pd3dDeviceContext) {
        g_pd3dDeviceContext->Release();
        g_pd3dDeviceContext = nullptr;
    }
    if (g_pd3dDevice) {
        g_pd3dDevice->Release();
        g_pd3dDevice = nullptr;
    }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

static bool g_resize = false;
static LRESULT WINAPI wnd_proc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) g_resize = true;
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}


// ===========================================================================
// main
// ===========================================================================
static const char *g_font_loaded = "(none)";

static void load_fonts() {
    ImGuiIO &io = ImGui::GetIO();
    // 中文必须显式加载字体：imgui 内置的 ProggyClean 只有 ASCII，中文全是方块。
    // 字体文件优先用 build/ 下的副本（本机直接读 C:\Windows\Fonts 的 ttc 会失败）。
    const char *candidates[] = {
        "build\\msyh.ttc",
        "build\\Deng.ttf",
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\Deng.ttf",
        "C:\\Windows\\Fonts\\simfang.ttf",
    };

    // 字形范围用 Builder 手动构建：Latin 基础集 + 界面里出现的所有中文。
    // 不直接用 GetGlyphRangesChineseSimplifiedCommon()：imgui 1.93 下实测
    // 传这个指针 glyph 没被烘进图集，界面仍旧全是方块；Builder 这条路不依赖
    // 那个 API 的内部行为。ranges 必须 static —— AddFont 之后到 Build 之间
    // 才读它，局部变量会悬垂。
    static const char *UI_ZH =
        "连接重连未目标选择刷新进程列表过滤名值支持前缀区间用精确搜索模糊首次扫描"
        "然后改数再点变不增减撤销清空结果显示上限地址冻结解冻写入读批量前条选中"
        "无日志帮助中文字体位加载失败已断开始正在结果本页总数命中截断错误非法需"
        "要先格式例如当前可用驱动状态中请稍候成功恢复剩余元素个数字节内存地址"
        "进程名可读写匿名区域全部值是设置操作取消确认";
    static ImVector<ImWchar> ranges;
    if (ranges.empty()) {
        ImFontGlyphRangesBuilder b;
        b.AddRanges(io.Fonts->GetGlyphRangesDefault());
        // 再把"常用 2500 字"整段加进来：手写 UI_ZH 必然漏字（第一版就漏了
        // "模糊/首次/进程"里的字，界面上是方块）。2500 字 @17px 的图集约
        // 2048x2048，D3D11 完全吃得下。
        b.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        b.AddText(UI_ZH);
        b.BuildRanges(&ranges);
    }

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    for (const char *path : candidates) {
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        ImFont *f = io.Fonts->AddFontFromFileTTF(path, 17.0f, &cfg, ranges.Data);
        if (f) {
            g_font_loaded = path;
            printf("[字体] %s (glyph ranges=%d)\n", path, static_cast<int>(ranges.Size));
            return;
        }
    }
    io.Fonts->AddFontDefault();
    printf("[字体] 未找到中文字体，界面中文会显示为方块\n");
}

/* 无窗口模式（--track-add / --pointer-path）共用：建会话 + attach。
 * 失败时已经打印原因，调用方直接按退出码返回即可。 */
static bool headless_attach(int pid) {
    if (pid <= 0) {
        printf("需要 --pid <目标进程>\n");
        return false;
    }
    gg::server_config_t cfg;
    if (!load_config(&cfg)) return false;
    g_app.ai_context = false; /* 本进程没有界面，别让 AI 误判"界面在跑" */
    g_app.sess = std::make_unique<gg::session_t>(cfg);
    const tool_result_t at = call_tool(g_app.sess.get(), "memko_attach", json_t{{"pid", pid}});
    if (!at.ok) {
        printf("[attach] pid=%d 失败: %s\n", pid, err_text(at.err).c_str());
        return false;
    }
    g_app.target_pid = pid;
    g_app.target_name = at.data.value("name", std::string());
    printf("[attach] pid=%d %s\n", pid, g_app.target_name.c_str());
    return true;
}

int main(int argc, char **argv) {
    SetProcessDPIAware();

    // 命令行：--pid <n>  启动即 attach（省得每次在列表里找）；
    //         带上 --search 时再自动按当前值/类型搜一次，方便脚本化验证。
    int auto_pid = 0;
    int auto_page = 0;
    bool auto_search = false;
    bool auto_write_all = false; // 配合 --write-value；危险操作，见下方注释
    bool auto_analyze = false;   // --analyze：打开的指针窗口跑一次分析
    char auto_track_expr[160] = "";
    char auto_track_label[64] = "";
    int auto_track_type = 2;
    char auto_path_addr[64] = ""; /* --pointer-path：回溯到模块锚点并打印各条链 */
    int auto_path_save = -1;      /* --path-save N：把第 N 条链存进地址簿 */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--pid") && i + 1 < argc)
            auto_pid = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--page") && i + 1 < argc)
            auto_page = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--write-value") && i + 1 < argc)
            snprintf(g_app.write_input, sizeof(g_app.write_input), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--write-all"))
            auto_write_all = true;
        else if (!strcmp(argv[i], "--modules"))
            g_app.show_modules = true;
        else if (!strcmp(argv[i], "--track"))
            g_app.show_track = true;
        else if (!strcmp(argv[i], "--pointer"))
            g_app.show_pointer = true;
        else if (!strcmp(argv[i], "--ptr-addr") && i + 1 < argc) {
            snprintf(g_app.ptr_addr, sizeof(g_app.ptr_addr), "%s", argv[++i]);
            g_app.show_pointer = true;
        } else if (!strcmp(argv[i], "--analyze"))
            auto_analyze = true;
        else if (!strcmp(argv[i], "--track-add") && i + 1 < argc)
            snprintf(auto_track_expr, sizeof(auto_track_expr), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--track-label") && i + 1 < argc)
            snprintf(auto_track_label, sizeof(auto_track_label), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--track-type") && i + 1 < argc) {
            for (int t = 0; t < static_cast<int>(sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0])); t++)
                if (!strcmp(argv[i + 1], TYPE_NAMES[t])) {
                    auto_track_type = t;
                    break;
                }
            i++;
        } else if (!strcmp(argv[i], "--search"))
            auto_search = true;
        else if (!strcmp(argv[i], "--pointer-path") && i + 1 < argc)
            snprintf(auto_path_addr, sizeof(auto_path_addr), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--path-depth") && i + 1 < argc)
            g_app.pp_depth = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--path-lookback") && i + 1 < argc)
            g_app.pp_lookback = static_cast<int>(strtol(argv[++i], nullptr, 0));
        else if (!strcmp(argv[i], "--path-module") && i + 1 < argc)
            snprintf(g_app.pp_module, sizeof(g_app.pp_module), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--path-type") && i + 1 < argc)
            g_app.pp_type_idx = !strcmp(argv[i + 1], "dword") ? 1 : 0;
        else if (!strcmp(argv[i], "--path-save") && i + 1 < argc)
            auto_path_save = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--value") && i + 1 < argc)
            snprintf(g_app.value_input, sizeof(g_app.value_input), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--type") && i + 1 < argc) {
            for (int t = 0; t < static_cast<int>(sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0])); t++)
                if (!strcmp(argv[i + 1], TYPE_NAMES[t])) {
                    g_app.type_idx = t;
                    break;
                }
            i++;
        }
    }

    /* --pointer-path：回溯到模块锚点，打印每条链拼出的地址表达式；配合
     * --path-save N 直接把第 N 条存进地址簿。与 --track-add 同理：F3 的
     * 「回溯到模块 → 入簿」是 GUI 操作，回归验证要能不开窗口跑。 */
    if (auto_path_addr[0]) {
        if (!headless_attach(auto_pid)) {
            fflush(stdout);
            return 2;
        }
        /* 先把现有地址簿读进来：无窗口模式也要"在真簿子上操作"。
         * 不读的话 track_save 会拿一条记录覆盖掉用户攒的整本簿子。 */
        track_load();
        pp_job_t j;
        snprintf(j.addr, sizeof(j.addr), "%s", auto_path_addr);
        snprintf(j.module, sizeof(j.module), "%s", g_app.pp_module);
        snprintf(j.type, sizeof(j.type), "%s", g_app.pp_type_idx == 0 ? "qword" : "dword");
        j.depth = g_app.pp_depth < 1 ? 1 : (g_app.pp_depth > 6 ? 6 : g_app.pp_depth);
        int lb = g_app.pp_lookback;
        j.lookback = lb < 0 ? 0 : (lb > 0x10000 ? 0x10000 : lb);
        exec_pointer_path(g_app.sess.get(), &j);
        apply_pointer_path(&j);
        for (size_t i = 0; i < g_app.pp_chains.size(); i++) {
            const ptr_path_row_t &c = g_app.pp_chains[i];
            printf("[chain] %zu module=%s+0x%llx depth=%d expr=%s\n", i,
                   c.module.empty() ? "(none)" : c.module.c_str(),
                   static_cast<unsigned long long>(c.module_offset), c.depth, pp_expr(c).c_str());
        }
        if (auto_path_save >= 0) {
            if (auto_path_save < static_cast<int>(g_app.pp_chains.size())) {
                pp_save_to_track(g_app.pp_chains[static_cast<size_t>(auto_path_save)]);
                for (size_t i = 0; i < g_app.tracks.size(); i++) {
                    const track_row_t &t = g_app.tracks[i];
                    printf("[row] expr=%s addr=%s value=%s ok=%d%s%s\n", t.expr, t.addr_hex.c_str(),
                           t.value, t.ok ? 1 : 0, t.err[0] ? " err=" : "", t.err);
                }
            } else {
                printf("[path] --path-save %d 越界（共 %zu 条）\n", auto_path_save,
                       g_app.pp_chains.size());
            }
        }
        fflush(stdout);
        return g_app.pp_chains.empty() ? 1 : 0;
    }

    /* --track-add：把一条地址 / 指针链表达式加进地址簿，打印解析结果后退出。
     * 为什么留这个入口：地址簿的添加入口是 GUI 操作，脚本点不到；链条目的解析
     * （模块基址 + 解引用）是这里最容易错的一段，回归时必须能自动化验证。
     * 不建窗口、不写 context.json —— 本进程不是"界面在跑"，别让 AI 误判。 */
    if (auto_track_expr[0]) {
        if (!headless_attach(auto_pid)) {
            fflush(stdout);
            return 2;
        }
        /* 同 --pointer-path：先读现有簿子，否则 track_save 会把整本覆盖成这一条 */
        track_load();
        track_add_expr(auto_track_expr, auto_track_label, auto_track_type);
        for (size_t i = 0; i < g_app.tracks.size(); i++) {
            const track_row_t &t = g_app.tracks[i];
            printf("[row] expr=%s addr=%s type=%s value=%s ok=%d%s%s\n", t.expr,
                   t.addr_hex.empty() ? "-" : t.addr_hex.c_str(), TYPE_NAMES[t.type_idx], t.value,
                   t.ok ? 1 : 0, t.err[0] ? " err=" : "", t.err);
        }
        fflush(stdout);
        return g_app.tracks.empty() ? 1 : 0;
    }

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, wnd_proc, 0L,      0L,       GetModuleHandle(nullptr),
                      nullptr,    nullptr,    nullptr,  nullptr, L"GG-UI", nullptr};
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(wc.lpszClassName, L"GG-UI — 内存搜索", WS_OVERLAPPEDWINDOW, 80, 60,
                                1280, 820, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        printf("CreateWindow failed\n");
        return 1;
    }
    if (!create_device_d3d(hwnd)) {
        cleanup_device_d3d();
        ::DestroyWindow(hwnd);
        printf("D3D11 init failed\n");
        return 1;
    }
    ::ShowWindow(hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = "memko-ui.ini"; // 窗口布局落盘，下次启动保持
    load_layout();                   // 自绘分隔条的宽高（独立小文件，见 LAYOUT_PATH）
    track_load();                    // 地址簿内容（memko-ui.track，一行一条）
    ImGui::StyleColorsDark();
    load_fonts();
    {
        char title[512];
        const int n = static_cast<int>(io.Fonts->Fonts.Size);
        snprintf(title, sizeof(title), "GG-UI - font=%s nfonts=%d", g_font_loaded, n);
        SetWindowTextA(hwnd, title);
    }

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // 启动就尝试一次连接：adb forward + wire 握手约 1~2s，失败也只是显示"未连接"，
    // 用户可以再点"连接 / 重连"。省掉每次开程序都要点一下。
    do_connect();
    if (auto_pid > 0) {
        attach_pid(auto_pid);
        if (auto_search) do_exact_search();
    }
    // --page N：搜索后直接跳到第 N 页（0 = 第一页）。给脚本和截图验证用，
    // 手点翻页和这条路走的是同一个 refresh_results。
    if (auto_page > 0 && g_app.hit_total > 0) {
        g_app.page_offset = static_cast<int64_t>(auto_page) * g_app.page_limit;
        refresh_results(g_app.page_limit);
    }
    // --write-all：把当前页前 N 条批量改成 --write-value 给的值。
    // **危险**：绕过界面的二次确认，直接写。只给靶场和脚本用 ——
    // 对真实进程批量改内存前，先用界面上那个红色确认按钮走一遍更稳。
    if (auto_write_all && g_app.write_input[0]) do_write_all();

    /* --analyze：给了 --ptr-addr 就解析符号 + 追指针链；没给就退化成"扫谁指向
     * 当前结果集"。两者都没有时只开窗口不动作，不做无意义的空调用。 */
    if (auto_analyze) {
        g_app.show_pointer = true;
        if (g_app.ptr_addr[0]) {
            do_resolve_symbol();
            do_pointer_chain();
        } else if (g_app.hit_total > 0) {
            do_pointer_scan();
        }
    }

    bool done = false;
    while (!done) {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        if (g_resize) {
            cleanup_render_target();
            g_pSwapChain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
            create_render_target();
            g_resize = false;
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        g_runner.drain_completed(); /* worker 完成的任务在此刻应用到 g_app（UI 线程） */
        ui_tick();                  /* 与 AI 的联动：心跳 / 取指令 / 跟随外部结果集变化 */
        draw_ui();
        ImGui::Render();

        const ImVec4 clear(0.08f, 0.08f, 0.09f, 1.0f);
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView,
                                                   reinterpret_cast<const float *>(&clear));
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0);
    }

    /* 先停 worker：正在跑的任务等它跑完，没开始的丢弃（窗口马上要销毁，
     * apply 已无意义）。必须在 imgui/D3D 清理之前 —— 任务还引用着 g_app.sess。 */
    g_runner.shutdown();

    save_layout(); /* 自绘分隔条的宽高：拖拽结束已存过一次，退出再存一次兜住"没拖过"的情况 */

    // 标记为已关闭而不是删文件：AI 那边 memko_context 仍能看到"人最后在搜什么"，
    // 只是 running=false（shared_ctx::ui_alive 会先看 closed）。
    if (g_app.ai_context) {
        json_t c;
        if (gg::ctx::load(&c)) {
            c["closed"] = true;
            c["ts"] = gg::ctx::now_secs();
            gg::ctx::save(c);
        }
        gg::ctx::remove_file(gg::ctx::cmd_path());
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanup_device_d3d();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}
