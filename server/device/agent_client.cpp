// agent_client.cpp — 帧编解码 + agent_client_t 实现
#include "agent_client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace gg {

namespace {

// ---- wire 分项计时（诊断用，默认关闭）----
//
// 为什么需要：真机上 64KB 一次读的中位约 20ms，但端到端只给一个总数，分不清
// 这 20ms 里有多少是驱动读写、多少是 hex 编码与文本传输。用 Python 写的探针
// （build/pc）自身就要 15ms/64KB，不代表这里的 C++ 成本，必须在同一条代码
// 路径上打点，才谈得上判断「要不要改协议」。
//
// 为什么放在本文件：只有 call() 同时看得到组帧、收发、解码与 JSON 解析。
// 为一次可能的协议改造单独开编译单元与头文件不划算。
//
// 开销：关闭时每次调用多一次 call_once 与一个 relaxed 原子读；开启后每阶段
// 两次 clock 读（微秒以下），并按命令累积样本。默认关闭，不影响正常耗时。
constexpr int WIRE_STAGE_COUNT = 5;

struct wire_sample_t {
    uint64_t ns[WIRE_STAGE_COUNT] = {0}; // prep / send / recv / xor / parse
    uint64_t total = 0;
};

std::atomic<bool> g_wire_prof_on{false};
std::once_flag g_wire_prof_once;

// 解码耗时只能从 read_frame 内部拿到：它夹在一次 recv 循环与 JSON 解析之间，
// 对调用方不可见。用 thread_local 暂存，call() 读完响应后取走并清零 ——
// call 持 mtx_，同线程内不会并发进来，不需要再加锁。
thread_local uint64_t g_wire_xor_ns = 0;

const char *wire_cmd_name(uint16_t cmd) {
    switch (cmd) {
    case 1:
        return "ping";
    case 4:
        return "attach";
    case 8:
        return "search";
    case 12:
        return "result_count";
    case 13:
        return "get_results";
    case 15:
        return "read";
    case 16:
        return "read_bytes";
    case 18:
        return "write";
    case 27:
        return "kernel_status";
    case 42:
        return "auth";
    default:
        return nullptr;
    }
}

uint64_t wire_now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// 按响应体大小分档：同一个命令（read_bytes）既有 4KB 也有 64KB 的调用，
// 混在一个桶里中位数会被样本多的那档吃掉，分档后每一档才是可比的一组。
int wire_size_bucket(size_t resp_len) {
    if (resp_len <= 1024) return 0;
    if (resp_len <= 16 * 1024) return 1;
    if (resp_len <= 128 * 1024) return 2;
    return 3;
}

class wire_profiler_t {
  public:
    static wire_profiler_t &instance() {
        static wire_profiler_t inst;
        return inst;
    }

    void add(uint16_t cmd, int bucket, const wire_sample_t &s) {
        std::lock_guard<std::mutex> lk(mtx_);
        const uint32_t key = static_cast<uint32_t>(cmd) | (static_cast<uint32_t>(bucket) << 8);
        auto &row = rows_[key];
        // 首次见到某条命令时打一行原始样本：中位数会被同桶两种负载混淆，
        // 排查时先看一条完整的，比盯着 p50 猜快（GG_WIRE_PROFILE_DEBUG=1 打开）。
        if (std::getenv("GG_WIRE_PROFILE_DEBUG") && (row.empty() || s.total == 0)) {
            std::fprintf(
                stderr,
                "[wire-prof] cmd=%u b=%d n=%zu prep=%llu send=%llu recv=%llu xor=%llu "
                "parse=%llu total=%llu (ns)\n",
                static_cast<unsigned>(cmd), bucket, row.size(),
                static_cast<unsigned long long>(s.ns[0]), static_cast<unsigned long long>(s.ns[1]),
                static_cast<unsigned long long>(s.ns[2]), static_cast<unsigned long long>(s.ns[3]),
                static_cast<unsigned long long>(s.ns[4]), static_cast<unsigned long long>(s.total));
        }
        row.push_back(s);
    }

    // 输出：每行一条命令，各阶段 p50（毫秒）与样本数。打 CSV，便于直接贴表。
    void dump() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (rows_.empty()) return;
        const char *out_path = std::getenv("GG_WIRE_PROFILE_OUT");
        FILE *f = out_path ? std::fopen(out_path, "w") : stderr;
        if (!f) return;
        std::fprintf(f, "cmd,n,prep_ms,send_ms,recv_ms,xor_ms,parse_ms,total_ms,p90_ms,max_ms\n");
        for (const auto &row : rows_) {
            const uint16_t cmd = static_cast<uint16_t>(row.first & 0xFF);
            const int bucket = static_cast<int>(row.first >> 8);
            const char *name = wire_cmd_name(cmd);
            char buf[40];
            if (name) {
                std::snprintf(buf, sizeof(buf), "%s_b%d", name, bucket);
            } else {
                std::snprintf(buf, sizeof(buf), "cmd_%u_b%d", static_cast<unsigned>(cmd), bucket);
            }
            // p50 之外再给 p90/max：同一个 cmd 桶里混着 4KB 与 64KB 两种负载，
            // 只看中位数会被样本多的那一档吃掉。
            std::fprintf(f, "%s,%zu", buf, row.second.size());
            for (int k = 0; k < WIRE_STAGE_COUNT; k++) {
                std::vector<uint64_t> col;
                col.reserve(row.second.size());
                for (const auto &s : row.second) col.push_back(s.ns[k]);
                std::sort(col.begin(), col.end());
                std::fprintf(f, ",%.3f", static_cast<double>(col[col.size() / 2]) / 1e6);
            }
            std::vector<uint64_t> tot;
            tot.reserve(row.second.size());
            for (const auto &s : row.second) tot.push_back(s.total);
            std::sort(tot.begin(), tot.end());
            std::fprintf(f, ",%.3f", static_cast<double>(tot[tot.size() / 2]) / 1e6);
            std::fprintf(f, ",p90=%.3f,max=%.3f",
                         static_cast<double>(tot[tot.size() * 9 / 10]) / 1e6,
                         static_cast<double>(tot.back()) / 1e6);
            std::fprintf(f, "\n");
        }
        if (out_path) std::fclose(f);
        std::fflush(f);
    }

  private:
    wire_profiler_t() = default;
    std::mutex mtx_;
    std::map<uint16_t, std::vector<wire_sample_t>> rows_;
};

void wire_prof_shutdown() { wire_profiler_t::instance().dump(); }

bool wire_prof_on() {
    std::call_once(g_wire_prof_once, [] {
        const char *e = std::getenv("GG_WIRE_PROFILE");
        const bool on = e && e[0] == '1';
        g_wire_prof_on.store(on, std::memory_order_relaxed);
        if (on) std::atexit(wire_prof_shutdown);
    });
    return g_wire_prof_on.load(std::memory_order_relaxed);
}

} // namespace

#ifdef _WIN32
using sock_t = SOCKET;
#define GG_CLOSE_SOCK(s) closesocket(s)
static bool g_wsa = false;
static bool wsa_init() {
    if (g_wsa) return true;
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return false;
    g_wsa = true;
    return true;
}
#else
using sock_t = int;
#define GG_CLOSE_SOCK(s) ::close(s)
#ifndef INVALID_SOCKET
#define INVALID_SOCKET (-1)
#endif
#ifndef SOCKET_ERROR
#define SOCKET_ERROR (-1)
#endif
static bool wsa_init() { return true; }
#endif

// EINTR 安全判断：recv/send 被信号中断时应重试，而非误判断连
#ifdef _WIN32
static inline bool gg_is_eintr() { return WSAGetLastError() == WSAEINTR; }
#else
static inline bool gg_is_eintr() { return errno == EINTR; }
#endif

// socket 侧超时判定（与 EINTR 分开，否则全部会被当成断连）
#ifdef _WIN32
static inline bool gg_is_sock_timeout() {
    int e = WSAGetLastError();
    return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK;
}
#else
static inline bool gg_is_sock_timeout() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT;
}
#endif

// POSIX 上对端关闭后 send 会触发 SIGPIPE 直接终止进程（agentd 侧显式忽略了
// SIGPIPE，PC 侧没有）。MSG_NOSIGNAL 让 send 返回 EPIPE，走正常的错误路径。
#ifdef _WIN32
#define GG_SEND_FLAGS 0
#elif defined(MSG_NOSIGNAL)
#define GG_SEND_FLAGS MSG_NOSIGNAL
#else
#define GG_SEND_FLAGS 0
#endif

// 把单次阻塞操作的等待上限压到「离整体截止时间还剩多少毫秒」。
// 这样即使对端持续吐无用帧，单个请求也不会超过 io_timeout_ms 的预算。
static void gg_set_sock_timeout(int fd, int ms) {
    if (ms < 1) ms = 1;
#ifdef _WIN32
    DWORD v = static_cast<DWORD>(ms);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&v), sizeof(v));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&v), sizeof(v));
#else
    struct timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

// 剩余毫秒（<=0 表示整体截止时间已到）
static int gg_remain_ms(std::chrono::steady_clock::time_point deadline) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return ms > 0x7fffffffLL ? 0x7fffffff : static_cast<int>(ms);
}

// ---- 日志级别（O1）：默认 INFO(2)，GG_LOG_LEVEL 环境变量可调 ----
// 0=ERROR 1=WARN 2=INFO 3=DEBUG；高频 hex dump 默认不打印，DEBUG 模式才全量
static int g_gg_log_level = 2;
static void gg_log_init() {
    static bool inited = false;
    if (inited) return;
    inited = true;
    const char *e = getenv("GG_LOG_LEVEL");
    if (e) {
        int v = atoi(e);
        if (v >= 0 && v <= 3) g_gg_log_level = v;
    }
}
#define GG_LOG(level, ...)                                                                         \
    do {                                                                                           \
        gg_log_init();                                                                             \
        if ((level) <= g_gg_log_level) {                                                           \
            fprintf(stderr, __VA_ARGS__);                                                          \
        }                                                                                          \
    } while (0)

// ---- 小工具 ----
static std::string run_cmd(const std::string &cmd) {
    std::string out;
    FILE *p = popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

/* 设备是否还在（`adb devices` 里有没有一行以 "\tdevice" 结尾）。
 *
 * 为什么需要这个判断：连接失败有两种完全不同的原因，上层看到的都是"连不上"——
 *   1) 设备在线，只是 agentd 没起来或 forward 没建（重启窗口）→ 值得退避重试（P0-6）
 *   2) adb 根本没有设备                                    → 重试 30 秒毫无意义
 * 不做区分时，第 2 种会退避满整个重连预算，AI 侧一次工具调用要挂 30 秒才报错。
 *
 * 只认 "\tdevice"：unauthorized / offline / "no permissions" 都不可用，不能算有设备。 */
static bool adb_device_present(const std::string &adb_bin, const std::string &serial) {
    std::string out = run_cmd(adb_bin + " devices");
    static const char TAIL[] = "\tdevice";
    const size_t tail_len = sizeof(TAIL) - 1;
    size_t pos = 0;
    while (pos < out.size()) {
        size_t eol = out.find('\n', pos);
        if (eol == std::string::npos) eol = out.size();
        std::string line = out.substr(pos, eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() > tail_len && line.compare(line.size() - tail_len, tail_len, TAIL) == 0) {
            if (serial.empty()) return true;
            if (line.compare(0, serial.size(), serial) == 0) return true;
        }
        pos = eol + 1;
    }
    return false;
}

int agent_client_t::ensure_connected() {
    std::lock_guard<std::mutex> lk(mtx_);
    return ensure_connected_locked();
}

/* 断线重连退避（BACKLOG P0-6）。
 * 场景：agentd 重启的几秒窗口内，旧实现只重试一次，失败即判 GGERR_NO_DEVICE ——
 * AI 侧所有请求变错误，长流程只能人工重来。
 *
 * 策略：连接失败后指数退避（200ms→400→800…单次上限 2s），总预算 min(30s, 截止剩余)。
 * 不进循环的三种失败，都是"重试不会变好"的：
 *   -2 鉴权被拒   —— 密钥不匹配是配置问题，重试只会把错误掩盖成 30 秒卡顿
 *   -3 握手协议错 —— 同一对端会回同样的坏帧
 *   -4 设备不在   —— adb devices 为空，等 30 秒设备也不会自己出现
 *
 * 放这里而不是上层：上层分不清"连接失败"和"请求执行失败"，盲目重试有副作用
 * （write 可能执行两次）；只有这里能识别 ConnectFailed（一个字节都没发出去）。 */
int agent_client_t::ensure_connected_retry(clock_t::time_point deadline) {
    const auto RETRY_BUDGET = std::chrono::seconds(30);
    auto budget_end = clock_t::now() + RETRY_BUDGET;
    if (budget_end > deadline) budget_end = deadline;

    int delay_ms = 200;
    int rc = ensure_connected_locked();
    while (rc != 0 && rc != -2 && rc != -3 && rc != -4) {
        int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(budget_end - clock_t::now())
                .count());
        if (remain <= 0) break;
        int wait = delay_ms < remain ? delay_ms : remain;
        GG_LOG(1, "[wire] reconnect failed (rc=%d), retrying in %dms (budget %dms left)\n", rc,
               wait, remain);
        std::this_thread::sleep_for(std::chrono::milliseconds(wait));
        delay_ms *= 2;
        if (delay_ms > 2000) delay_ms = 2000;
        rc = ensure_connected_locked();
    }
    return rc;
}

// 连接建立后的握手。协议要求：未认证的连接只能发 PING/AUTH，其余命令一律 GGERR_PERM。
// 因此这里失败必须让整次连接失败——否则上层会拿到一堆 PERM 却不知道根因是密钥不匹配。
int agent_client_t::auth_locked(clock_t::time_point deadline) {
    /* "frag":1 = 本端能拼装 GGWF_MORE 分片。agentd 只有看到这个标记才会对大响应
     * 分片；不带标记的旧客户端行为完全不变（超限仍回 GGERR_CAP）。 */
    json_t req{{GG_J_REQ, {{"key", cfg_.wire_key}, {"frag", 1}}}};
    uint32_t seq = ++seq_;
    int wr = write_frame(fd_, GGCMD_AUTH, seq, req.dump(), deadline);
    if (wr != 0) {
        last_error_ = "failed to send wire auth request";
        return -1;
    }
    gg_wire_header_t h{};
    std::string resp;
    for (;;) {
        int rr = read_full_frame(fd_, &h, &resp, deadline);
        if (rr != 0) {
            last_error_ = (rr == -2) ? "wire auth timed out"
                                     : (rr == -3 ? "malformed frame during wire auth"
                                                 : "connection lost during wire auth");
            return -1;
        }
        if (h.flags & GGWF_EVENT) continue; // 事件帧可能先到
        if (h.seq != seq) continue;         // 杂散帧
        /* seq 对上但 cmd 不是 AUTH：这帧不是本次握手的应答，继续拿它做
         * 鉴权判定就是错配。按协议错误处理，交给上层断开重连。 */
        if (h.cmd != GGCMD_AUTH) {
            last_error_ = "wire auth response cmd mismatch (protocol error)";
            return -3;
        }
        break;
    }
    if (h.flags & GGWF_ERR) {
        // agentd 明确拒绝：几乎总是两边 wire_key 不一致，或对端要求鉴权而本地没配
        last_error_ = cfg_.wire_key.empty()
                          ? "agentd requires wire auth but wire_key is empty in config"
                          : "agentd rejected wire auth (wire_key mismatch)";
        return -2; // 「被拒」：配置问题，重试无意义（见 ensure_connected_retry 注释）
    }
    try {
        json_t r = json_t::parse(resp);
        /* agentd 关闭鉴权时会回 auth_disabled（旧版本行为，新版本不再出现）。
         * 注意别写成 r.contains("r")：agentd 的响应是裸对象，没有外层 "r"，
         * 之前那个写法让这条警告从未触发过。 */
        if (r.value("auth_disabled", false))
            GG_LOG(1, "[wire] WARNING: agentd runs with wire auth DISABLED\n");
        else if (r.value("key_ephemeral", false))
            GG_LOG(1, "[wire] note: agentd is using a temporary wire key "
                      "(no --wire-key configured on device)\n");
    } catch (...) {
        // 响应体形状不符不影响后续请求，agentd 已明确接受
    }
    return 0;
}

// 调用方必须已持有 mtx_
int agent_client_t::ensure_connected_locked() {
    if (fd_ >= 0) return 0;

    // 先尝试直连（forward 通常已由部署脚本/上次会话建立）。
    // 只有直连失败才执行 adb forward（Windows 下反复 popen adb forward 会打断现有监听）。
    for (int attempt = 0; attempt < 2; attempt++) {
        int rc = tcp_connect();
        if (rc == 0) {
            seq_ = 0;
            /* enc_on_ 是「连接级」状态，必须跟新连接一起归零：设备重启/回滚到不支持
             * GGWF_ENC 的旧 agentd 后，残留 true 会让每条请求带上加密标志，对端解析
             * 全败，表现为所有命令 ProtocolError 直到进程重启。 */
            enc_on_ = false;
            // 握手必须在任何业务命令之前，否则 agentd 回 GGERR_PERM。
            // -2 = 被明确拒绝（密钥不匹配，不重试）；
            // -1 = 传输失败（agentd 重启窗口内应答前断连），必须允许上层退避重试。
            int ar =
                auth_locked(clock_t::now() + std::chrono::milliseconds(cfg_.connect_timeout_ms));
            if (ar != 0) {
                GG_CLOSE_SOCK(static_cast<sock_t>(fd_));
                fd_ = -1;
                if (ar == -2) return -2;
                /* -3 = 握手应答 cmd 不对（协议错误）：重试同一对端只会拿到同样的
                 * 坏帧，交给上层报 ProtocolError，别伪装成"设备没连上"。 */
                if (ar == -3) return -3;
                continue; // 当作连接失败处理：走下一个 attempt / 上层退避重试
            }
            return 0;
        }
        if (attempt == 0) {
            // 注入防御: adb 路径与 serial 拼入 popen 命令行，白名单校验。
            // adb 含空格时须带引号；serial 只放行安全字符集（拦截 ; & | 等元字符）。
            auto adb_safe = [](const std::string &s) {
                return !s.empty() && s.find_first_of(";&|`$<>()\"'\\") == std::string::npos;
            };
            auto serial_safe = [](const std::string &s) {
                /* 空 serial 是合法配置，表示"单设备，adb 自动选择"，命令里不带 -s。
                 * 原实现要求 !s.empty()，导致默认配置（serial=""）在直连失败后
                 * 连 adb forward 回退都被拒（"serial rejected"）。 */
                if (s.empty()) return true;
                for (char ch : s)
                    if (!(isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-' ||
                          ch == ':' || ch == '_'))
                        return false;
                return true;
            };
            std::string adb_bin = cfg_.adb;
            if (!adb_safe(adb_bin)) {
                last_error_ = "adb path rejected (unsafe chars): " + adb_bin;
                return GGERR_NO_DEVICE;
            }
            if (!serial_safe(cfg_.serial)) {
                last_error_ = "serial rejected (unsafe chars): " + cfg_.serial;
                return GGERR_NO_DEVICE;
            }
            std::string cmd = adb_bin + " forward tcp:" + std::to_string(cfg_.agent_port) +
                              " tcp:" + std::to_string(cfg_.agent_port);
            if (!cfg_.serial.empty())
                cmd = adb_bin + " -s " + cfg_.serial +
                      " forward tcp:" + std::to_string(cfg_.agent_port) +
                      " tcp:" + std::to_string(cfg_.agent_port);
            run_cmd(cmd);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
    }
    last_error_ = "connect 127.0.0.1:" + std::to_string(cfg_.agent_port) +
                  " failed (is memko-agentd running? adb forward ok?)";
    /* 两种连接方式都失败了。区分原因决定要不要让上层退避：
     *   设备在   → +2，允许重试（agentd 重启窗口，P0-6 的场景）
     *   设备不在 → -4，立刻失败。重试预算 30 秒对"没有设备"没有任何意义，
     *              只会让每一次无设备的工具调用都挂成假死。 */
    if (!adb_device_present(cfg_.adb, cfg_.serial)) {
        GG_LOG(1, "[wire] no adb device attached - failing fast instead of retrying (%s)\n",
               last_error_.c_str());
        return -4;
    }
    return GGERR_NO_DEVICE;
}

// 建立一次 TCP 连接（不跑 adb）。成功返回 0 并置 fd_。
int agent_client_t::tcp_connect() {
    if (!wsa_init()) {
        last_error_ = "WSAStartup failed";
        return -1;
    }
    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) {
        last_error_ = "socket() failed";
        return -1;
    }

#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode); // 非阻塞 + select 实现超时
#endif

    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(cfg_.agent_port));
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);

    /* connect 必须按平台各调用一次。原实现先在平台无关位置 connect 一次，
     * POSIX 分支切非阻塞后又 connect 一次 —— 第一次若已成功，第二次返回
     * EISCONN(106)，被判为连接失败，Linux/macOS 上客户端根本连不上。 */
    int rc;
#ifdef _WIN32
    rc = ::connect(fd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa));
    if (rc != 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(fd, &w);
        timeval tv{};
        tv.tv_sec = cfg_.connect_timeout_ms / 1000;
        tv.tv_usec = (cfg_.connect_timeout_ms % 1000) * 1000;
        rc = select(0, nullptr, &w, nullptr, &tv);
        if (rc > 0) {
            /* Winsock 的「可写」同时覆盖「连上」与「被拒」：127.0.0.1 上无人监听时
             * connect 失败也会立刻可写。不复核 SO_ERROR 就会把失败判成成功，随后
             * write_frame 必然失败，整条链被归因成「鉴权失败/权限不足」，而第
             * 205 行的 adb forward 自愈分支永远走不到（POSIX 分支一直有这一步）。 */
            int sockerr = 0;
            int sl = static_cast<int>(sizeof(sockerr));
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&sockerr), &sl) !=
                    0 ||
                sockerr != 0)
                rc = -1;
            else
                rc = 0;
        } else {
            rc = -1;
        }
    }
    if (rc == 0) {
        u_long mode0 = 0;
        ioctlsocket(fd, FIONBIO, &mode0); // 恢复阻塞
        // ⚠️ Winsock 的 SO_RCVTIMEO/SO_SNDTIMEO 是 DWORD 毫秒值，不是 timeval！
        // 之前传 timeval{300, 0} → Winsock 只取前 4 字节 = 300 → 实际 300ms 超时，
        // 慢调用（如 memko_search 全内存扫描，可持续数秒）读响应必超时 WSAETIMEDOUT(10060)。
        DWORD io_ms = static_cast<DWORD>(cfg_.io_timeout_ms);
        GG_LOG(2, "[wire] timeout cfg: io=%dms (winsock DWORD ms)\n", static_cast<int>(io_ms));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&io_ms),
                   sizeof(io_ms));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&io_ms),
                   sizeof(io_ms));
    }
#else
    // POSIX：非阻塞 connect + poll 超时；之后 SO_RCVTIMEO/SO_SNDTIMEO 控制 recv/send
#ifndef EINPROGRESS
#define EINPROGRESS 115
#endif
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        last_error_ = "fcntl(O_NONBLOCK) failed";
        GG_CLOSE_SOCK(fd);
        return -1;
    }
    rc = ::connect(fd, reinterpret_cast<sockaddr *>(&sa), sizeof(sa));
    if (rc != 0 && errno != EINPROGRESS) {
        rc = -1;
    } else {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int pr = poll(&pfd, 1, cfg_.connect_timeout_ms);
        if (pr <= 0) {
            rc = -1; // 超时或 poll 错误
        } else {
            int sockerr = 0;
            socklen_t sl = sizeof(sockerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockerr, &sl) != 0 || sockerr != 0)
                rc = -1; // 连接被拒/失败
            else
                rc = 0;
        }
        fcntl(fd, F_SETFL, flags); // 恢复阻塞模式
        if (rc == 0) {
            // POSIX 的 SO_RCVTIMEO/SO_SNDTIMEO 用 timeval（秒+微秒）
            struct timeval tv{};
            tv.tv_sec = cfg_.io_timeout_ms / 1000;
            tv.tv_usec = (cfg_.io_timeout_ms % 1000) * 1000;
            GG_LOG(2, "[wire] timeout cfg: io=%dms (posix timeval)\n",
                   static_cast<int>(cfg_.io_timeout_ms));
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }
    }
#endif

    if (rc != 0) {
        /* 平台错误码先取到局部变量再记日志：原写法把 #ifdef 塞进宏参数，
         * g++ 能过但可读性差，静态分析工具也解析不了。 */
#ifdef _WIN32
        const int last_err = static_cast<int>(WSAGetLastError());
#else
        const int last_err = errno;
#endif
        GG_LOG(1, "[wire] connect failed: rc=%d err=%d\n", rc, last_err);
        GG_CLOSE_SOCK(fd);
        return -1;
    }
    fd_ = static_cast<int>(fd);
    return 0;
}

void agent_client_t::close() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (fd_ >= 0) {
        GG_CLOSE_SOCK(static_cast<sock_t>(fd_));
        fd_ = -1;
    }
}

int agent_client_t::write_frame(int fd, uint16_t cmd, uint32_t seq, const std::string &payload,
                                clock_t::time_point deadline) {
    // 发送端也要守住同一个负载上限，否则超长负载会被静默截断成 32 位长度，
    // 对端按截断后的长度解析必然错位。
    if (payload.size() > GGWM_MAX_PAYLOAD) {
        GG_LOG(1, "[wire] payload too large to send: %zu > %u\n", payload.size(),
               (unsigned)GGWM_MAX_PAYLOAD);
        return -4;
    }
    gg_wire_header_t h{};
    h.magic = GGWM_MAGIC;
    h.ver = GGWM_VERSION;
    h.cmd = cmd;
    h.seq = seq;
    /* 请求负载混淆: 收到过 GGWF_ENC 响应后启用（自适应, 兼容旧 agentd 明文请求）。
     * 加密在发头之前完成——头里的 flags/payload_len 必须与实际发送内容一致。 */
    h.flags = GGWF_REQ;
    h.payload_len = static_cast<uint32_t>(payload.size());
    std::string enc = payload;
    /* 空负载时不能对 &enc[0] 取址（C++11 起 s[0] 在 size()==0 时返回不可修改的
     * 引用，取非 const 指针是 UB）。当前调用点都非空，但接口不该依赖这一点。 */
    if (enc_on_ && !enc.empty()) {
        gg_xor_payload(reinterpret_cast<unsigned char *>(&enc[0]), enc.size());
        h.flags |= GGWF_ENC;
        h.payload_len = static_cast<uint32_t>(enc.size());
    }
    size_t off = 0;
    const char *p = reinterpret_cast<const char *>(&h);
    while (off < sizeof(h)) {
        int wait = gg_remain_ms(deadline);
        if (wait <= 0) return -2;
        gg_set_sock_timeout(fd, wait);
        int n = ::send(fd, p + off, static_cast<int>(sizeof(h) - off), GG_SEND_FLAGS);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && gg_is_eintr()) continue; // 信号中断重试
        if (n < 0 && gg_is_sock_timeout()) return -2;
        /* 一个字节都没发出去 → 远端什么都没收到，调用方可以安全重连重放。
         * 发过一部分就只能断开：远端会读到半个帧头（返回 -1 表示不可重放）。 */
        return (off == 0) ? -3 : -1;
    }
    {
        char hex[64] = {0};
        for (size_t i = 0; i < sizeof(h); i++)
            snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned char>(p[i]));
        GG_LOG(3, "[wire] sent hdr[%zu]: %s cmd=%d seq=%u flags=%u plen=%zu\n", sizeof(h), hex,
               h.cmd, h.seq, h.flags, enc.size());
    }
    off = 0;
    while (off < enc.size()) {
        int wait = gg_remain_ms(deadline);
        if (wait <= 0) return -2;
        gg_set_sock_timeout(fd, wait);
        int n = ::send(fd, enc.data() + off, static_cast<int>(enc.size() - off), GG_SEND_FLAGS);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && gg_is_eintr()) continue;
        if (n < 0 && gg_is_sock_timeout()) return -2;
        return -1;
    }
    return 0;
}

// 返回：0 成功；-1 对端关闭或 IO 错误；-2 整体截止时间到期；-3 帧头非法
int agent_client_t::read_frame(int fd, gg_wire_header_t *h, std::string *payload,
                               clock_t::time_point deadline) {
    size_t off = 0;
    char *p = reinterpret_cast<char *>(h);
    while (off < sizeof(gg_wire_header_t)) {
        int wait = gg_remain_ms(deadline);
        if (wait <= 0) return -2;
        gg_set_sock_timeout(fd, wait);
        int n = ::recv(fd, p + off, static_cast<int>(sizeof(gg_wire_header_t) - off), 0);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) return -1; // 对端有序关闭
        if (gg_is_eintr()) continue;
        if (gg_is_sock_timeout()) return -2;
        return -1;
    }
    if (h->magic != GGWM_MAGIC || h->ver != GGWM_VERSION || h->payload_len > GGWM_MAX_PAYLOAD)
        return -3;
    payload->resize(h->payload_len);
    off = 0;
    while (off < payload->size()) {
        int wait = gg_remain_ms(deadline);
        if (wait <= 0) return -2;
        gg_set_sock_timeout(fd, wait);
        int n = ::recv(fd, payload->data() + off, static_cast<int>(payload->size() - off), 0);
        if (n > 0) {
            off += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) return -1;
        if (gg_is_eintr()) continue;
        if (gg_is_sock_timeout()) return -2;
        return -1;
    }
    /* 响应负载解密（agentd 统一置 GGWF_ENC; 兼容未加密的旧 agentd） */
    if ((h->flags & GGWF_ENC) && h->payload_len) {
        // 大负载解码（64KB 起要动 13 万字符）是这份代码里少见的 O(n) 段，
        // 测量时单列出来，否则会被算进「等待响应」里。
        const bool prof = g_wire_prof_on.load(std::memory_order_relaxed);
        const uint64_t tx0 = prof ? wire_now_ns() : 0;
        gg_xor_payload(reinterpret_cast<unsigned char *>(&(*payload)[0]), h->payload_len);
        if (prof) g_wire_xor_ns += wire_now_ns() - tx0;
        enc_on_ = true; /* 握手: agentd 支持混淆 → 后续请求也加密 */
    }
    return 0;
}

// 读一个完整响应，必要时拼装 GGWF_MORE 分片。分片只在客户端 AUTH 声明 "frag":1
// 后出现，旧 agentd 永不触发。上限 GGWM_MAX_REASSEMBLED 是必需的 —— 对端可以
// 一直发 MORE 帧，不能无限吃内存。
int agent_client_t::read_full_frame(int fd, gg_wire_header_t *h, std::string *payload,
                                    clock_t::time_point deadline, size_t *partial_bytes) {
    if (partial_bytes) *partial_bytes = 0;
    int rr = read_frame(fd, h, payload, deadline);
    if (rr != 0) return rr;
    if (!(h->flags & GGWF_MORE)) return 0;

    const uint32_t seq = h->seq;
    const uint32_t base_flags = h->flags & ~GGWF_MORE; // 语义位取第一片
    std::string full = std::move(*payload);
    for (;;) {
        gg_wire_header_t part_h{};
        std::string part;
        rr = read_frame(fd, &part_h, &part, deadline);
        if (rr != 0) {
            /* 分片读失败：对端已经发过前 full.size() 字节，请求**确实执行了**。
             * 用 -5 单独标记，call() 才能把它与"还没收到任何字节"区分开；
             * 顺带把进度带出去，否则上层看日志只能知道"断了"。 */
            GG_LOG(1, "[wire] fragmented read broke at %zu bytes (rc=%d)\n", full.size(), rr);
            if (partial_bytes) *partial_bytes = full.size();
            return -5;
        }
        if (part_h.seq != seq || (part_h.flags & GGWF_RESP) == 0 || part_h.cmd != h->cmd) {
            GG_LOG(1, "[wire] fragmented read: unexpected frame (seq %u vs %u, cmd %u vs %u)\n",
                   part_h.seq, seq, (unsigned)part_h.cmd, (unsigned)h->cmd);
            if (partial_bytes) *partial_bytes = full.size();
            return -3;
        }
        if (full.size() + part.size() > static_cast<size_t>(GGWM_MAX_REASSEMBLED)) {
            GG_LOG(1, "[wire] fragmented read: exceeds %u bytes\n", (unsigned)GGWM_MAX_REASSEMBLED);
            if (partial_bytes) *partial_bytes = full.size();
            return -3;
        }
        full += part;
        if (!(part_h.flags & GGWF_MORE)) break;
    }
    h->flags = base_flags;
    h->seq = seq;
    h->payload_len = static_cast<uint32_t>(full.size());
    *payload = std::move(full);
    return 0;
}

int agent_client_t::call(uint16_t cmd, const json_t &params, json_t *out, int budget_ms) {
    std::lock_guard<std::mutex> lk(mtx_);
    last_outcome_ = call_outcome_t::Ok;

    // 整体截止时间：io_timeout_ms 是整个请求的预算（建连 + 发送 + 收完响应），
    // 不是单次 recv/send 的上限。否则对端持续吐杂散帧或每次只给几个字节，
    // 就能把一次调用拖到远超预期。
    // budget_ms > 0 用于"重放"路径：那次不该再拿一份完整预算（见头文件说明）。
    const int eff_budget = (budget_ms > 0) ? budget_ms : cfg_.io_timeout_ms;
    const clock_t::time_point deadline = clock_t::now() + std::chrono::milliseconds(eff_budget);

    if (fd_ < 0) {
        int cr = ensure_connected_retry(deadline);
        if (cr != 0) {
            if (cr == -2) {
                // 鉴权被明确拒绝：重连没有意义，也不能归入 ConnectFailed（否则上层会重放）
                last_outcome_ = call_outcome_t::RemoteError;
                return GGERR_PERM;
            }
            if (cr == -3) {
                // 握手应答 cmd 不对：协议错误，last_error_ 已由 auth_locked 写明
                last_outcome_ = call_outcome_t::ProtocolError;
                return GGERR_INTERNAL;
            }
            last_outcome_ = call_outcome_t::ConnectFailed;
            return GGERR_NO_DEVICE;
        }
    }
    // 计时起点落在建连之后：建连只在首次发生，混进来会把第一条样本拉高。
    const bool prof = wire_prof_on();
    const uint64_t t_call0 = prof ? wire_now_ns() : 0;
    json_t req;
    req[GG_J_REQ] = params;
    std::string payload = req.dump();
    const uint64_t t_prep = prof ? wire_now_ns() : 0;

    uint32_t seq = ++seq_;
    int wr = write_frame(fd_, cmd, seq, payload, deadline);
    const uint64_t t_send = prof ? wire_now_ns() : 0;
    /* 发送失败 → 这一帧没有完整交给内核，对端不可能执行完整请求，可安全重连重放一次
     * （wr == -4 是本地负载超限，重放没意义）。
     *
     * 判据不是「一个字节都没发」：agentd 重启后帧头 20 字节往往能塞进发送缓冲，失败
     * 发生在 payload 阶段。真正的边界是「整帧是否发完」—— 发完（wr == 0）绝不重放，
     * 对端可能已执行，重放会让 write 做两次；没发完则对端连帧都解析不出来。
     * 只重放一次，且必须换新 seq。 */
    if (wr < 0 && wr != -4) {
        GG_CLOSE_SOCK(static_cast<sock_t>(fd_));
        fd_ = -1;
        GG_LOG(1, "[wire] write failed (wr=%d), reconnect and replay once\n", wr);
        int cr = ensure_connected_retry(deadline);
        if (cr == 0) {
            seq = ++seq_;
            wr = write_frame(fd_, cmd, seq, payload, deadline);
        } else if (cr == -2) {
            last_outcome_ = call_outcome_t::RemoteError;
            return GGERR_PERM;
        } else if (cr == -3) {
            last_outcome_ = call_outcome_t::ProtocolError;
            return GGERR_INTERNAL;
        }
    }
    if (wr != 0) {
        GG_CLOSE_SOCK(static_cast<sock_t>(fd_));
        fd_ = -1;
        if (wr == -4) {
            last_outcome_ = call_outcome_t::SendFailed;
            last_error_ = "request payload exceeds wire frame limit";
            return GGERR_BAD_REQUEST;
        }
        // 帧可能只发出一部分：远端是否已收到无法判断，语义归为「不可安全重放」。
        last_outcome_ = call_outcome_t::SendFailed;
        last_error_ =
            (wr == -2) ? "send to agentd timed out" : "write to agentd failed (device offline?)";
        return GGERR_NO_DEVICE;
    }
    gg_wire_header_t h{};
    std::string resp;
    g_wire_xor_ns = 0;
    for (;;) {
        size_t part_bytes = 0;
        int rr = read_full_frame(fd_, &h, &resp, deadline, &part_bytes);
        if (rr < 0) {
            /* 平台错误码先取到局部变量：#ifdef 不能放进宏参数，
             * 否则 cppcheck 报 directiveAsMacroParameter 且读代码的人要跨条件编译看。 */
#ifdef _WIN32
            const int io_err = static_cast<int>(WSAGetLastError());
#else
            const int io_err = errno;
#endif
            GG_LOG(1, "[wire] read_frame failed: fd=%d rc=%d err=%d t=%lldms\n", fd_, rr, io_err,
                   static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count()));
            GG_CLOSE_SOCK(static_cast<sock_t>(fd_));
            fd_ = -1;
            if (rr == -3) {
                last_outcome_ = call_outcome_t::ProtocolError;
                /* 分片阶段与普通帧的非法原因不同：前者是 seq/cmd/累计上限，
                 * 后者是 magic/ver/长度。合成一句话会让日志丢掉现场。 */
                last_error_ =
                    part_bytes > 0
                        ? "malformed fragment from agentd (seq/cmd/reassembly cap); reassembled " +
                              std::to_string(part_bytes) + " bytes"
                        : "malformed frame from agentd (magic/ver/len)";
                return GGERR_INTERNAL;
            }
            if (rr == -5) {
                /* 分片重组被 IO 打断：对端已经执行过本命令并发出过前 part_bytes 字节，
                 * 与"一个字节都没收到"不同 —— 这里绝不重放，也绝不报成超时。 */
                last_outcome_ = call_outcome_t::OutcomeUnknown;
                last_error_ =
                    "fragmented response broke at " + std::to_string(part_bytes) +
                    " bytes (peer already ran the command; replay would duplicate side effects)";
                return GGERR_NO_DEVICE;
            }
            if (rr == -2) {
                last_outcome_ = call_outcome_t::ResponseTimeout;
                last_error_ = "no matching response within request deadline";
                return GGERR_TIMEOUT;
            }
            // 请求已完整发出，读中途断连：远端是否执行过无从判断。
            last_outcome_ = call_outcome_t::OutcomeUnknown;
            last_error_ = "connection lost while awaiting response";
            return GGERR_NO_DEVICE;
        }
        if (h.flags & GGWF_EVENT) {
            // 订阅后事件帧会穿插在响应流里：打印并跳过，继续等本请求的响应
            GG_LOG(2, "[event] %s\n", resp.c_str());
            continue;
        }
        if (h.seq != seq) {
            // 订阅响应等杂散帧（seq 不匹配）：跳过，避免错配
            GG_LOG(3, "[wire] skip stray frame cmd=%u seq=%u (want %u)\n", (unsigned)h.cmd,
                   (unsigned)h.seq, (unsigned)seq);
            continue;
        }
        /* seq 对上但 cmd 不对：请求与应答错位。旧实现只看 seq，会把另一条命令的
         * 响应体当成自己的结果返回给上层（实测 cmd=999 的帧被静默接受）。
         * 这里不能 continue —— 流已经不同步，继续读只会把后续合法帧也错配；
         * 按协议错误断开连接并明确报错。 */
        if (h.cmd != cmd) {
            GG_LOG(1, "[wire] response cmd mismatch: got %u want %u (seq %u)\n", (unsigned)h.cmd,
                   (unsigned)cmd, (unsigned)seq);
            GG_CLOSE_SOCK(static_cast<sock_t>(fd_));
            fd_ = -1;
            last_outcome_ = call_outcome_t::ProtocolError;
            last_error_ = "response cmd mismatch from agentd";
            return GGERR_INTERNAL;
        }
        break;
    }
    const uint64_t t_recv = prof ? wire_now_ns() : 0;
    const uint64_t recv_xor_ns = g_wire_xor_ns;
    if (h.flags & GGWF_ERR) {
        last_outcome_ = call_outcome_t::RemoteError;
        try {
            json_t e = json_t::parse(resp);
            int code = GGERR_INTERNAL;
            std::string msg = "error";
            if (e.contains("e")) {
                if (e["e"].contains("code")) code = e["e"]["code"].get<int>();
                if (e["e"].contains("message")) msg = e["e"]["message"].get<std::string>();
            }
            last_error_ = msg;
            return code;
        } catch (...) {
            /* agentd 回了 ERR 帧，但负载不是合法 JSON 或字段类型不对。
             * 静默返回 INTERNAL 会让上层只看到「内部错误」，查不出是协议错位。 */
            last_error_ = "agentd returned an unparsable error frame";
            return GGERR_INTERNAL;
        }
    }
    const uint64_t t_parse0 = prof ? wire_now_ns() : 0;
    try {
        json_t j = json_t::parse(resp);
        if (prof) {
            // 只记成功样本：超时与错误路径的时间是另一回事，混进来会把 p50 带偏。
            const uint64_t t_parse = wire_now_ns();
            wire_sample_t s;
            s.ns[0] = t_prep - t_call0;
            s.ns[1] = t_send - t_prep;
            s.ns[2] = t_recv - t_send - recv_xor_ns; // 纯等待，不含响应解码
            s.ns[3] = recv_xor_ns;
            s.ns[4] = t_parse - t_parse0;
            s.total = t_parse - t_call0;
            wire_profiler_t::instance().add(cmd, wire_size_bucket(resp.size()), s);
        }
        if (j.contains("r")) {
            *out = j["r"];
            return 0;
        }
        *out = j;
        return 0;
    } catch (...) {
        last_outcome_ = call_outcome_t::ProtocolError;
        last_error_ = "bad response from agentd";
        return GGERR_INTERNAL;
    }
}

} // namespace gg
