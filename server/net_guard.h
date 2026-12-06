// net_guard.h — HTTP 暴露面的两个纯判定（监听地址 / 浏览器 Origin）
//
// 抽成头文件的唯一原因是可测：这两个判定决定「谁可以驱动设备内存读写」，
// 而 main.cpp 里有 main() 无法被测试链接。实现保持 inline，不引入额外编译单元。
//
// 平台依赖：inet_pton。Windows 用 ws2tcpip.h 的 InetPtonA（由 winsock2 提供），
// POSIX 用 arpa/inet.h。调用方须保证 winsock2 已在本头文件之前被包含
// （main.cpp 里 httplib.h 已做到，见其 "先于 windows.h" 注释）。
#pragma once

#include <string>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace gg {

// 监听地址是否只对本机可见。
// 不能只比较 "0.0.0.0" 字面量：::、[::]、直接绑网卡地址（192.168.x.x）都对外可达，
// 却一个都命中不了字符串相等 —— 那些配置会在「要求 token」的检查里被当成安全放行。
inline bool host_is_loopback(const std::string &host) {
    if (host.empty()) return true; // 空 → 调用方按 127.0.0.1 处理
    if (host == "localhost") return true;
    std::string h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    unsigned char buf[16] = {0};
    if (inet_pton(AF_INET, h.c_str(), buf) == 1) return buf[0] == 127;
    if (inet_pton(AF_INET6, h.c_str(), buf) == 1) {
        static const unsigned char lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        return std::memcmp(buf, lo6, sizeof(lo6)) == 0;
    }
    return false; // 无法解析成 IP → 保守当作对外，要求 token
}

// 浏览器跨源防线（DNS rebinding / CSRF）。
// MCP 客户端（stdio / SDK）不发 Origin；发 Origin 的一定是网页。
// Origin: null（file:// 与 sandbox iframe）同样拒绝 —— 那正是攻击页面的常用形态。
//
// **源（origin）是 scheme + host + port 三元组，端口也是它的一部分。**
// 只比 `scheme://host` 会把 `http://127.0.0.1:9`（本机另一个服务上托管的恶意页面）
// 当成同源放行：那个页面能直接 POST /mcp 驱动设备内存读写，正是 CSRF。
// local_port 必须是实际监听端口（main.cpp 传 cfg.http_port）。
//
// 解析按 RFC 6454 的 Origin 语法：没有 path（只允许以 '/' 开头或串尾），
// 不允许 userinfo（`https://127.0.0.1@evil.com` 的 host 是 evil.com）。
inline bool origin_allowed(const std::string &origin, int local_port) {
    if (origin.empty()) return true; // 原生 MCP 客户端不发 Origin
    if (origin == "null") return false;

    auto lower = [](std::string s) {
        for (char &c : s)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    };

    const size_t sep = origin.find("://");
    if (sep == std::string::npos) return false;
    const std::string scheme = lower(origin.substr(0, sep));
    int default_port = 0;
    if (scheme == "http")
        default_port = 80;
    else if (scheme == "https")
        default_port = 443;
    else
        return false;

    std::string rest = origin.substr(sep + 3);
    const size_t end = rest.find_first_of("/?#");
    const std::string authority = rest.substr(0, end);
    if (authority.empty()) return false;
    if (authority.find('@') != std::string::npos) return false; // userinfo 不是合法 Origin

    std::string host;
    std::string port_str;
    if (authority[0] == '[') {
        const size_t rb = authority.find(']');
        if (rb == std::string::npos) return false;
        host = authority.substr(1, rb - 1);
        if (rb + 1 < authority.size()) {
            if (authority[rb + 1] != ':') return false;
            port_str = authority.substr(rb + 2);
        }
        if (host != "::1") return false; // 只认 IPv6 回环
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            /* 无括号的 IPv6 在 Origin 里不合法；出现多个 ':' 一律拒绝，
             * 免得把 `::1` 的某一段当成端口。 */
            if (authority.find(':') != colon) return false;
            host = authority.substr(0, colon);
            port_str = authority.substr(colon + 1);
        } else {
            host = authority;
        }
        host = lower(host);
        if (host != "127.0.0.1" && host != "localhost") return false;
    }

    int port = default_port;
    if (!port_str.empty()) {
        if (port_str.size() > 5) return false;
        int v = 0;
        for (char ch : port_str) {
            if (ch < '0' || ch > '9') return false;
            v = v * 10 + (ch - '0');
        }
        port = v;
    }
    return port == local_port;
}

/* 请求级策略（main.cpp 只调这一个）。两条规则一起用，不是二选一：
 *
 * 1. 端口校验（origin_allowed）修的是"同源"的定义 —— 这是协议正确性。
 * 2. 未配置 http_token 时拒绝一切带 Origin 的请求 —— 这是 fail-closed 的兜底。
 *
 * 为什么需要 2：token 为空时没有任何凭据可校验，Origin 是唯一防线；而同一台机器
 * 上的回环来源有太多等价写法（IPv4/IPv6、大小写、默认端口、末尾点……），
 * 只要漏判一种就是无鉴权暴露。浏览器跨源请求必带 Origin，本机原生 MCP 客户端
 * 不带 —— 所以"带 Origin 就拒"在无 token 时既不误伤正常客户端，也不依赖解析完备性。
 *
 * 配了 token 时 2 不必生效：浏览器无法在不触发预检的情况下带 Authorization，
 * 主防线已经是 token；此时仍做 1，作为纵深防御（token 泄漏/被日志带出时还有一层）。
 */
inline bool origin_policy_ok(const std::string &origin, int local_port, bool token_configured) {
    if (origin.empty()) return true;
    if (!token_configured) return false;
    return origin_allowed(origin, local_port);
}

// 常量时间字符串比较（只比长度与字节异或，不提前返回）。
// 用于 Bearer token：std::string::operator!= 在首个不同字节处就返回，
// token 面向网络时可按前缀逐字节计时猜出内容。与 wire_auth.c 的 ct_equal 同款。
inline bool ct_equal(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

} // namespace gg
