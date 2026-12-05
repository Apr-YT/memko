// test_wire_malformed.cpp — 响应解析对畸形输入的回归用例（真 socket，假 agentd）
//
// 来源：2026-11-27 畸形输入审计的临时探针 C1–C6，收进仓库作为长期护栏。
// 做法与 test_wire_io 相同：本机 127.0.0.1 起临时监听当假 agentd，让真实的
// agent_client_t::call() 走完整的 auth/写帧/读帧路径，假对端按用例制造畸形响应。
//
// 覆盖：
//   C1 声明长度 2MiB（超 GGWM_MAX_PAYLOAD）→ 协议错误，且不能先分配再校验
//   C2 声明 1MiB 只给 10 字节后关闭 → 未执行判定（OutcomeUnknown），分配有上界
//   C3 版本号不符 → 协议错误
//   C4 seq 正确但 cmd 不符 → **必须报错**（旧实现静默接受并把别人的响应体返回）
//   C5 200 个错 seq 帧后给正确响应 → 仍能取到自己的响应（seq 杂散帧只是跳过）
//   C6 事件帧轰炸后关闭 → 明确失败，不会把事件帧当响应
//   C7 分片 seq 错位 → 协议错误（分片必须同 seq/cmd/RESP）
//   C8 首片带 MORE 后断连 → 分片中断专属码，last_error_ 写明已重组字节数
//   C9 累计分片超 8MiB → 在拼装边界处拒绝
//
// 断言只看 call() 的返回码 + last_outcome_ + last_error_，这是上层判断
// 「能否安全重放 / 是否协议错位」的唯一依据。
#include "../../server/device/agent_client.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET tsock_t;
#define TSOCK_INVALID INVALID_SOCKET
#define TSOCK_CLOSE closesocket
#define TSOCK_SHUTDOWN(s) ::shutdown(s, SD_BOTH)
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int tsock_t;
#define TSOCK_INVALID (-1)
#define TSOCK_CLOSE ::close
#define TSOCK_SHUTDOWN(s) ::shutdown(s, SHUT_RDWR)
#endif

namespace {

bool net_init() {
#ifdef _WIN32
    static bool inited = false;
    if (inited) return true;
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return false;
    inited = true;
#endif
    return true;
}

// 127.0.0.1 临时端口上的假对端（每个用例只接受一条连接）
struct Peer {
    tsock_t lfd = TSOCK_INVALID;
    int port = 0;

    bool listen_loopback() {
        if (!net_init()) return false;
        lfd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (lfd == TSOCK_INVALID) return false;
        int on = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = 0;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(lfd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) return false;
        if (::listen(lfd, 1) != 0) return false;
        sockaddr_in got{};
        socklen_t gl = sizeof(got);
        if (getsockname(lfd, reinterpret_cast<sockaddr*>(&got), &gl) != 0) return false;
        port = ntohs(got.sin_port);
        return port > 0;
    }

    tsock_t accept_one() { return ::accept(lfd, nullptr, nullptr); }

    /* 先 shutdown 再 close：Windows 上单靠 closesocket 不保证打断阻塞的 accept。
     * 用例失败（客户端根本没连上）时靠它让 peer 线程退出，避免 join 卡死。 */
    void stop_listen() {
        if (lfd != TSOCK_INVALID) {
            TSOCK_SHUTDOWN(lfd);
            TSOCK_CLOSE(lfd);
            lfd = TSOCK_INVALID;
        }
    }

    ~Peer() {
        if (lfd != TSOCK_INVALID) TSOCK_CLOSE(lfd);
    }
};

bool recv_exact(tsock_t c, void* buf, size_t n) {
    char* p = static_cast<char*>(buf);
    size_t off = 0;
    while (off < n) {
        int r = ::recv(c, p + off, static_cast<int>(n - off), 0);
        if (r <= 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

bool send_all(tsock_t c, const void* buf, size_t n) {
    const char* p = static_cast<const char*>(buf);
    size_t off = 0;
    while (off < n) {
        int r = ::send(c, p + off, static_cast<int>(n - off), 0);
        if (r <= 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

bool read_request(tsock_t c, gg_wire_header_t* h, std::string* payload) {
    if (!recv_exact(c, h, sizeof(*h))) return false;
    if (h->payload_len > GGWM_MAX_PAYLOAD) return false;
    payload->resize(h->payload_len);
    if (h->payload_len == 0) return true;
    return recv_exact(c, &(*payload)[0], payload->size());
}

void make_hdr(gg_wire_header_t* h, uint16_t cmd, uint32_t seq, uint32_t flags, uint32_t plen) {
    std::memset(h, 0, sizeof(*h));
    h->magic = GGWM_MAGIC;
    h->ver = GGWM_VERSION;
    h->cmd = cmd;
    h->seq = seq;
    h->flags = flags;
    h->payload_len = plen;
}

bool send_response(tsock_t c, uint16_t cmd, uint32_t seq, const std::string& body, uint32_t flags) {
    gg_wire_header_t rh{};
    make_hdr(&rh, cmd, seq, flags, static_cast<uint32_t>(body.size()));
    if (!send_all(c, &rh, sizeof(rh))) return false;
    return body.empty() || send_all(c, body.data(), body.size());
}

/* 握手：连接建立后第一帧必然是 AUTH（未认证只放行 PING/AUTH）。
 * 应答的 cmd 必须回填成请求里的 cmd —— 客户端现在会校验它。 */
bool serve_auth(tsock_t c) {
    gg_wire_header_t req{};
    std::string pl;
    if (!read_request(c, &req, &pl)) return false;
    if (req.cmd != GGCMD_AUTH) return false;
    return send_response(c, req.cmd, req.seq, "{\"r\":{\"authed\":true}}", GGWF_RESP);
}

struct CaseResult {
    int rc = -100;
    int outcome = -100;
    std::string err;
    std::string out;
};

// 每个用例：起 peer 线程 → 真实 call(PING) → 收集 call() 的结论
template <typename PeerFn>
CaseResult run_case(const char* name, PeerFn peer_fn, int io_ms) {
    CaseResult res;
    Peer peer;
    if (!peer.listen_loopback()) {
        std::printf("[%s] listen failed\n", name);
        return res;
    }
    gg::agent_client_t client(([&] {
        gg::agent_client_t::config_t cfg;
        cfg.agent_port = peer.port;
        cfg.io_timeout_ms = io_ms;
        cfg.connect_timeout_ms = io_ms;
        cfg.adb = "__no_adb__";   // 直连成功就不会走 adb 回退
        cfg.wire_key = "probe";
        return cfg;
    })());

    std::thread th([&] {
        tsock_t c = peer.accept_one();
        if (c == TSOCK_INVALID) return;
        if (!serve_auth(c)) {
            TSOCK_CLOSE(c);
            return;
        }
        gg_wire_header_t req{};
        std::string rpl;
        if (read_request(c, &req, &rpl)) peer_fn(c, req);
        /* 留一点时间让客户端读完后再断开：断得太快会把"协议错误"变成
         * "对端关闭"，断言就测不到真正想测的分支。 */
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        TSOCK_CLOSE(c);
    });

    nlohmann::json out;
    res.rc = client.call(GGCMD_PING, nlohmann::json::object(), &out);
    res.outcome = static_cast<int>(client.last_outcome_);
    res.err = client.last_error_;
    res.out = out.dump();
    peer.stop_listen();
    th.join();
    std::printf("[%s] rc=%d outcome=%d err=\"%s\" out=%s\n", name, res.rc, res.outcome,
                res.err.c_str(), res.out.c_str());
    return res;
}

}  // namespace

int main() {
    int fails = 0;
    auto check = [&](bool cond, const char* what) {
        if (cond) {
            std::printf("ok  : %s\n", what);
        } else {
            std::printf("FAIL: %s\n", what);
            ++fails;
        }
    };

    // ---- C1: 声明长度 2MiB（> GGWM_MAX_PAYLOAD 1MiB）----
    // 期望：帧头校验阶段就拒绝（read_frame 的 magic/ver/len 检查在 resize 之前），
    // 不会为 2MiB 分配内存，也不会先按声明长度等数据。
    {
        CaseResult r = run_case(
            "C1 plen=2MiB",
            [](tsock_t c, gg_wire_header_t req) {
                gg_wire_header_t h{};
                make_hdr(&h, req.cmd, req.seq, GGWF_RESP, 2u << 20);
                send_all(c, &h, sizeof(h));
                send_all(c, "{}", 2);
            },
            1500);
        check(r.rc == GGERR_INTERNAL, "C1) oversize payload_len -> GGERR_INTERNAL");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::ProtocolError),
              "C1) oversize payload_len -> ProtocolError");
    }

    // ---- C2: 声明 1MiB（刚好合法）只给 10 字节后关闭 ----
    // 期望：分配上界就是 1MiB；读不满 → 未执行判定（OutcomeUnknown），
    // 绝不能卡到"永远等后续字节"。
    {
        CaseResult r = run_case(
            "C2 plen=1MiB short",
            [](tsock_t c, gg_wire_header_t req) {
                gg_wire_header_t h{};
                make_hdr(&h, req.cmd, req.seq, GGWF_RESP, 1u << 20);
                send_all(c, &h, sizeof(h));
                send_all(c, "0123456789", 10);
            },
            1500);
        check(r.rc == GGERR_NO_DEVICE, "C2) truncated payload -> GGERR_NO_DEVICE");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::OutcomeUnknown),
              "C2) truncated payload -> OutcomeUnknown (no silent success)");
    }

    // ---- C3: 版本号不符 ----
    {
        CaseResult r = run_case(
            "C3 ver=2",
            [](tsock_t c, gg_wire_header_t req) {
                gg_wire_header_t h{};
                make_hdr(&h, req.cmd, req.seq, GGWF_RESP, 2);
                h.ver = 2;
                send_all(c, &h, sizeof(h));
                send_all(c, "{}", 2);
            },
            1500);
        check(r.rc == GGERR_INTERNAL, "C3) bad version -> GGERR_INTERNAL");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::ProtocolError),
              "C3) bad version -> ProtocolError");
    }

    // ---- C4: seq 正确但 cmd 不符（核心回归点）----
    // 旧实现只校验 seq：这帧会被当成 PING 的响应，{"pong":3} 原样返回给上层。
    // 现在必须报协议错误，且不能把响应体交出去。
    {
        CaseResult r = run_case(
            "C4 cmd mismatch",
            [](tsock_t c, gg_wire_header_t req) {
                send_response(c, 999, req.seq, "{\"r\":{\"pong\":3}}", GGWF_RESP);
            },
            1500);
        check(r.rc == GGERR_INTERNAL, "C4) cmd mismatch -> GGERR_INTERNAL (not silently accepted)");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::ProtocolError),
              "C4) cmd mismatch -> ProtocolError");
        check(r.err.find("cmd mismatch") != std::string::npos,
              "C4) cmd mismatch code names the cause");
        check(r.out == "null", "C4) no payload handed to the caller");
    }

    // ---- C5: 200 个错 seq 帧后给正确响应 ----
    // 期望：seq 不匹配仍然只是跳过（那是订阅/杂散帧的正常形态），
    // 不能因为加了 cmd 校验就把"跳过"变成"报错"。
    {
        CaseResult r = run_case(
            "C5 200 stray frames",
            [](tsock_t c, gg_wire_header_t req) {
                for (int i = 0; i < 200; i++) {
                    if (!send_response(c, req.cmd, req.seq + 1, "{}", GGWF_RESP)) return;
                }
                send_response(c, req.cmd, req.seq, "{\"r\":{\"pong\":5}}", GGWF_RESP);
            },
            3000);
        check(r.rc == 0, "C5) stray-seq frames skipped, real response accepted");
        check(r.out == "{\"pong\":5}", "C5) payload belongs to the matching response");
    }

    // ---- C6: 事件帧轰炸，永远不给匹配响应 ----
    // 期望：事件帧只打印跳过，不会当响应；对端关闭后明确失败。
    {
        CaseResult r = run_case(
            "C6 event flood",
            [](tsock_t c, gg_wire_header_t req) {
                (void)req;
                for (int i = 0; i < 50; i++) {
                    if (!send_response(c, 0, 0, "{}", GGWF_EVENT)) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            },
            2000);
        check(r.rc != 0, "C6) event flood without response -> failure");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::OutcomeUnknown),
              "C6) event flood -> OutcomeUnknown after peer closes");
    }

    // ---- C7: 分片 seq 错位 ----
    // 期望：分片必须同 seq / cmd / RESP，错位是协议错误，不是"再等一片"。
    {
        CaseResult r = run_case(
            "C7 fragment seq mismatch",
            [](tsock_t c, gg_wire_header_t req) {
                if (!send_response(c, req.cmd, req.seq, "aa", GGWF_RESP | GGWF_MORE)) return;
                send_response(c, req.cmd, req.seq + 7, "bb", GGWF_RESP);
            },
            2000);
        check(r.rc == GGERR_INTERNAL, "C7) fragmented seq mismatch -> GGERR_INTERNAL");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::ProtocolError),
              "C7) fragmented seq mismatch -> ProtocolError");
    }

    // ---- C8: 首片带 MORE 后对端关闭（BACKLOG P2-5 的"半帧"）----
    // 期望：分片中断走 -5 专属码 → GGERR_NO_DEVICE + OutcomeUnknown，且
    // last_error_ 写明已经重放到第几个字节。上层据此判断"命令已执行过，不能重放"，
    // 而不是把它当普通的连接断开。不得把半截 payload 交给调用方。
    {
        CaseResult r = run_case(
            "C8 half frame",
            [](tsock_t c, gg_wire_header_t req) {
                send_response(c, req.cmd, req.seq, "abcd", GGWF_RESP | GGWF_MORE);
            },
            2000);
        check(r.rc == GGERR_NO_DEVICE, "C8) fragmented read broken -> GGERR_NO_DEVICE");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::OutcomeUnknown),
              "C8) fragmented read broken -> OutcomeUnknown (no replay)");
        check(r.err.find("fragmented response broke at 4 bytes") != std::string::npos,
              "C8) last_error names the reassembled byte count");
        check(r.out == "null", "C8) no partial payload handed to the caller");
    }

    // ---- C9: 累计分片超 GGWM_MAX_REASSEMBLED（8MiB）----
    // 期望：在拼装边界处拒绝，内存不跟着对端的节奏无限涨。
    {
        CaseResult r = run_case(
            "C9 fragment cap",
            [](tsock_t c, gg_wire_header_t req) {
                std::string chunk(1u << 20, 'x');
                for (int i = 0; i < 9; i++) {
                    uint32_t flags = GGWF_RESP | ((i == 8) ? 0u : GGWF_MORE);
                    if (!send_response(c, req.cmd, req.seq, chunk, flags)) return;
                }
            },
            20000);
        check(r.rc == GGERR_INTERNAL, "C9) reassembly cap exceeded -> GGERR_INTERNAL");
        check(r.outcome == static_cast<int>(gg::call_outcome_t::ProtocolError),
              "C9) reassembly cap exceeded -> ProtocolError");
    }

    if (fails == 0) {
        std::printf("== ALL PASS ==\n");
        return 0;
    }
    std::printf("== %d FAILED ==\n", fails);
    return 1;
}
