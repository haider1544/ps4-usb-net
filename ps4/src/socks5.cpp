#include "socks5.hpp"
#include "status_log.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>
namespace socks5 {
static bool tune(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0); if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int one = 1;
    if (::setsockopt(fd, SOL_SOCKET, 0x1200, &one, sizeof(one)) != 0) return false;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv{0, 200000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return true;
}
enum class St { GREET, REQ, CONNECTING, RELAY, CLOSED };
struct Cli { int cfd=-1, rfd=-1; St st=St::GREET; std::vector<uint8_t> in, c2r, r2c; };
static std::vector<Cli> g_c;
Server::Server() = default;
Server::~Server() { stop(); }
bool Server::start(uint16_t port) {
    stop();
    int fd = ::socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return false;
    int one = 1; ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (!tune(fd)) { ::close(fd); app_log::log("[s5] nonblocking setup failed err=%d", errno); return false; }
    struct sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons(port);
    if (::bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || ::listen(fd, 16) != 0) {
        ::close(fd); app_log::log("[s5] bind :%u failed err=%d", port, errno); return false;
    }
    listen_fd_ = fd; app_log::log("[s5] SOCKS5 listening on :%u", port); return true;
}
void Server::stop() {
    for (auto& c : g_c) { if (c.cfd >= 0) ::close(c.cfd); if (c.rfd >= 0) ::close(c.rfd); }
    g_c.clear(); if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; } active_conns_ = 0;
}
static bool s_nb(int fd, std::vector<uint8_t>& b, uint64_t& cnt) {
    while (!b.empty()) {
        ssize_t n = ::send(fd, b.data(), b.size(), MSG_DONTWAIT);
        if (n > 0) { cnt += n; b.erase(b.begin(), b.begin() + n); }
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN || errno == EINPROGRESS || errno == EALREADY)) return true;
        else return false;
    }
    return true;
}
static void handshake(Cli& c, uint64_t& txb) {
    if (c.st == St::GREET) {
        if (c.in.size() < 2) return;
        if (c.in[0] != 5) { c.st = St::CLOSED; return; }
        size_t nm = c.in[1]; if (c.in.size() < 2 + nm) return;
        c.in.erase(c.in.begin(), c.in.begin() + 2 + nm);
        c.r2c.push_back(5); c.r2c.push_back(0); c.st = St::REQ;
    }
    if (c.st == St::REQ) {
        if (c.in.size() < 4) return;
        if (c.in[0] != 5 || c.in[1] != 1) { c.st = St::CLOSED; return; }
        uint8_t at = c.in[3]; struct sockaddr_in dst{}; dst.sin_family = AF_INET; size_t need = 0;
        if (at == 1) { need = 10; if (c.in.size() < need) return; std::memcpy(&dst.sin_addr.s_addr, c.in.data()+4, 4); std::memcpy(&dst.sin_port, c.in.data()+8, 2); }
        else if (at == 3) {
            if (c.in.size() < 5) return; size_t hl = c.in[4]; need = 5 + hl + 2; if (c.in.size() < need) return;
            char host[256]; if (hl >= sizeof(host)) { c.st = St::CLOSED; return; }
            std::memcpy(host, c.in.data()+5, hl); host[hl] = 0; std::memcpy(&dst.sin_port, c.in.data()+5+hl, 2);
            struct addrinfo h{}, *res = nullptr; h.ai_family = AF_INET; h.ai_socktype = SOCK_STREAM;
            app_log::timings().current_stage = "dns";
            uint64_t dns_start = app_log::now_ms();
            int dns_rc = ::getaddrinfo(host, nullptr, &h, &res);
            app_log::record_timing("dns", app_log::now_ms() - dns_start, host);
            app_log::timings().current_stage = "mux_step";
            if (dns_rc != 0 || !res) {
                uint8_t r[10]={5,4,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); s_nb(c.cfd,c.r2c,txb); c.st=St::CLOSED; return;
            }
            dst.sin_addr = ((struct sockaddr_in*)res->ai_addr)->sin_addr; ::freeaddrinfo(res);
        } else { uint8_t r[10]={5,8,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); s_nb(c.cfd,c.r2c,txb); c.st=St::CLOSED; return; }
        c.in.erase(c.in.begin(), c.in.begin() + need);
        int rfd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (rfd < 0 || !tune(rfd)) {
            if (rfd >= 0) ::close(rfd);
            uint8_t r[10]={5,1,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); s_nb(c.cfd,c.r2c,txb); c.st=St::CLOSED; return;
        }
        app_log::timings().current_stage = "connect";
        uint64_t connect_start = app_log::now_ms();
        int rc = ::connect(rfd, (struct sockaddr*)&dst, sizeof(dst));
        app_log::record_timing("connect", app_log::now_ms() - connect_start, "socks5");
        app_log::timings().current_stage = "mux_step";
        if (rc != 0 && errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EALREADY) { ::close(rfd); uint8_t r[10]={5,5,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); s_nb(c.cfd,c.r2c,txb); c.st=St::CLOSED; return; }
        c.rfd = rfd;
        if (rc == 0) {
            uint8_t r[10]={5,0,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); c.st = St::RELAY;
        } else {
            c.st = St::CONNECTING;
        }
        if (!c.in.empty()) { c.c2r.insert(c.c2r.end(), c.in.begin(), c.in.end()); c.in.clear(); }
    }
}
void Server::poll(int timeout_ms) {
    if (listen_fd_ < 0) return;
    for (int k = 0; k < 4; ++k) {
        struct pollfd spfd{listen_fd_, POLLIN, 0}; if (::poll(&spfd, 1, 0) <= 0 || !(spfd.revents & POLLIN)) break;
        int cfd = ::accept(listen_fd_, nullptr, nullptr); if (cfd < 0) break;
        if (!tune(cfd)) { ::close(cfd); continue; }
        g_c.push_back(Cli{cfd,-1,St::GREET,{},{},{} }); total_conns_++;
    }
    if (g_c.empty()) { if (timeout_ms > 0) usleep(timeout_ms * 1000); active_conns_ = 0; return; }
    std::vector<struct pollfd> fds; fds.reserve(g_c.size()*2);
    for (const auto& c : g_c) {
        fds.push_back({c.cfd, short(POLLIN | (c.r2c.empty()?0:POLLOUT)), 0});
        short re = 0;
        if (c.rfd >= 0) re = c.st == St::CONNECTING ? POLLOUT : short(POLLIN | (c.c2r.empty()?0:POLLOUT));
        fds.push_back({c.rfd, re, 0});
    }
    ::poll(fds.data(), (nfds_t)fds.size(), timeout_ms);
    uint8_t tmp[4096];
    for (size_t i = 0; i < g_c.size(); ++i) {
        auto& c = g_c[i]; short cr = fds[i*2].revents, rr = fds[i*2+1].revents;
        if (cr & POLLIN) {
            ssize_t n = ::recv(c.cfd, tmp, sizeof(tmp), MSG_DONTWAIT);
            if (n > 0) { rx_bytes_ += n; (c.st==St::RELAY?c.c2r:c.in).insert((c.st==St::RELAY?c.c2r:c.in).end(), tmp, tmp+n); }
            else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) c.st = St::CLOSED;
        }
        if (c.st != St::CLOSED && c.st != St::RELAY) handshake(c, tx_bytes_);
        if (c.st == St::CONNECTING && (rr & (POLLOUT|POLLERR|POLLHUP))) {
            int err = 0; socklen_t el = sizeof(err);
            if (::getsockopt(c.rfd, SOL_SOCKET, SO_ERROR, &err, &el) != 0) err = errno;
            if (err != 0) {
                uint8_t r[10]={5,5,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); s_nb(c.cfd,c.r2c,tx_bytes_); c.st=St::CLOSED;
            } else {
                uint8_t r[10]={5,0,0,1,0,0,0,0,0,0}; c.r2c.insert(c.r2c.end(),r,r+10); c.st=St::RELAY;
            }
        }
        if (c.st != St::CLOSED && !c.r2c.empty() && !s_nb(c.cfd, c.r2c, tx_bytes_)) c.st = St::CLOSED;
        if (c.st == St::RELAY && c.rfd >= 0) {
            if (!c.c2r.empty() && !s_nb(c.rfd, c.c2r, rx_bytes_)) c.st = St::CLOSED;
            if (rr & POLLIN) {
                ssize_t n = ::recv(c.rfd, tmp, sizeof(tmp), MSG_DONTWAIT);
                if (n > 0) c.r2c.insert(c.r2c.end(), tmp, tmp+n);
                else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) c.st = St::CLOSED;
            }
            if (!c.r2c.empty() && !s_nb(c.cfd, c.r2c, tx_bytes_)) c.st = St::CLOSED;
        }
        if (((cr|rr) & (POLLERR|POLLHUP)) && c.r2c.empty() && c.c2r.empty()) c.st = St::CLOSED;
    }
    for (int i = (int)g_c.size()-1; i >= 0; --i) if (g_c[i].st == St::CLOSED) {
        if (g_c[i].cfd >= 0) ::close(g_c[i].cfd); if (g_c[i].rfd >= 0) ::close(g_c[i].rfd); g_c.erase(g_c.begin()+i);
    }
    active_conns_ = g_c.size();
}
}
