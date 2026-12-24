#include "mux_relay.hpp"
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

namespace mux_relay {

static constexpr uint8_t CMD_OPEN  = 1;
static constexpr uint8_t CMD_DATA  = 2;
static constexpr uint8_t CMD_CLOSE = 3;

enum class St { GREET, REQ, CONNECTING, RELAY, CLOSED };

static bool tune(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int one = 1;
    if (::setsockopt(fd, SOL_SOCKET, 0x1200, &one, sizeof(one)) != 0) return false;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv{0, 500000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return true;
}

struct DnsEntry { char host[128]; uint32_t ip; };
static std::vector<DnsEntry> g_dns_cache;

static bool dns_udp_query(const char* host, const char* dns_ip, uint32_t* out_ip) {
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return false;
    struct timeval tv{0, 350000};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t q[512];
    std::memset(q, 0, 12);
    static uint16_t tid = 0x1234;
    tid++;
    q[0] = (uint8_t)(tid >> 8); q[1] = (uint8_t)(tid & 0xFF);
    q[2] = 0x01; q[5] = 0x01;
    size_t pos = 12;
    const char* p = host;
    while (*p && pos + 64 < sizeof(q)) {
        const char* dot = std::strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : std::strlen(p);
        if (l == 0 || l > 63) return (::close(s), false);
        q[pos++] = (uint8_t)l;
        std::memcpy(q + pos, p, l);
        pos += l;
        if (!dot) break;
        p = dot + 1;
    }
    q[pos++] = 0; q[pos++] = 0; q[pos++] = 1; q[pos++] = 0; q[pos++] = 1;

    struct sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr.s_addr = ::inet_addr(dns_ip);
    if (::sendto(s, q, pos, 0, (struct sockaddr*)&dst, sizeof(dst)) < 0) { ::close(s); return false; }
    uint8_t r[512];
    struct pollfd dpfd{s, POLLIN, 0}; if (::poll(&dpfd, 1, 250) <= 0) { ::close(s); return false; }
    ssize_t n = ::recvfrom(s, r, sizeof(r), 0, nullptr, nullptr);
    ::close(s);
    if (n < 12) return false;
    uint16_t anc = (uint16_t)(((uint16_t)r[6] << 8) | r[7]);
    if (anc == 0) return false;
    size_t idx = pos;
    for (uint16_t i = 0; i < anc && idx + 12 <= (size_t)n; ++i) {
        if ((r[idx] & 0xC0) == 0xC0) idx += 2;
        else { while (idx < (size_t)n && r[idx] != 0) idx += 1 + r[idx]; idx++; }
        if (idx + 10 > (size_t)n) break;
        uint16_t rtype = (uint16_t)(((uint16_t)r[idx] << 8) | r[idx + 1]);
        uint16_t rdlen = (uint16_t)(((uint16_t)r[idx + 8] << 8) | r[idx + 9]);
        idx += 10;
        if (rtype == 1 && rdlen == 4 && idx + 4 <= (size_t)n) { std::memcpy(out_ip, r + idx, 4); return true; }
        idx += rdlen;
    }
    return false;
}

static bool resolve_host(const char* host, uint32_t* out_ip) {
    struct in_addr ina{};
    if (::inet_pton(AF_INET, host, &ina) == 1) { *out_ip = ina.s_addr; return true; }
    for (const auto& e : g_dns_cache) if (std::strcmp(e.host, host) == 0) { *out_ip = e.ip; return true; }
    bool ok = dns_udp_query(host, "1.1.1.1", out_ip) || dns_udp_query(host, "8.8.8.8", out_ip);
    // skip slow getaddrinfo fallback on PS4
    if (ok && std::strlen(host) < 127) {
        if (g_dns_cache.size() >= 128) g_dns_cache.erase(g_dns_cache.begin());
        DnsEntry e{}; std::strncpy(e.host, host, 127); e.ip = *out_ip; g_dns_cache.push_back(e);
    }
    return ok;
}

struct Chan { uint16_t id = 0; int rfd = -1; St st = St::GREET; bool conn_ok = false; std::vector<uint8_t> in, c2r; uint32_t up = 0, dn = 0; };

struct Relay::Impl {
    SendFn send_fn; void* user;
    std::vector<uint8_t> rx_buf;
    std::vector<Chan> chans;
    uint32_t total = 0; uint64_t rxb = 0, txb = 0;
    bool first_greet = false, first_rx = false, first_tx = false;

    void send_frame(uint16_t id, uint8_t cmd, const uint8_t* data, uint16_t len) {
        if (!send_fn) return;
        std::vector<uint8_t> pkt(5 + len);
        pkt[0] = (uint8_t)((id >> 8) & 0xFF); pkt[1] = (uint8_t)(id & 0xFF); pkt[2] = cmd;
        pkt[3] = (uint8_t)((len >> 8) & 0xFF); pkt[4] = (uint8_t)(len & 0xFF);
        if (len > 0 && data) std::memcpy(pkt.data() + 5, data, len);
        send_fn(pkt.data(), pkt.size(), user);
        if (cmd == CMD_DATA) { txb += len; if (!first_tx && len > 0) { first_tx = true; app_log::log("[s5] FIRST TX->USB %u B", (unsigned)len); } }
    }

    int find(uint16_t id) { for (size_t i = 0; i < chans.size(); ++i) if (chans[i].id == id) return (int)i; return -1; }
    void close_chan(Chan& c) { if (c.st != St::CLOSED) { c.st = St::CLOSED; send_frame(c.id, CMD_CLOSE, nullptr, 0); } }

    void step_handshake(Chan& c) {
        if (c.st == St::GREET) {
            if (c.in.size() < 2) return;
            if (c.in[0] != 5) { close_chan(c); return; }
            size_t nm = c.in[1]; if (c.in.size() < 2 + nm) return;
            c.in.erase(c.in.begin(), c.in.begin() + 2 + nm);
            uint8_t rep[2] = {5, 0}; send_frame(c.id, CMD_DATA, rep, 2);
            if (!first_greet) { first_greet = true; app_log::log("[s5] GREET OK chan=%u", (unsigned)c.id); }
            c.st = St::REQ;
        }
        if (c.st == St::REQ) {
            if (c.in.size() < 4) return;
            if (c.in[0] != 5 || c.in[1] != 1) {
                uint8_t r[10] = {5, 7, 0, 1, 0, 0, 0, 0, 0, 0}; send_frame(c.id, CMD_DATA, r, 10); close_chan(c); return;
            }
            uint8_t at = c.in[3]; struct sockaddr_in dst{}; dst.sin_family = AF_INET; size_t need = 0; char label[128] = "?";
            if (at == 1) {
                need = 10; if (c.in.size() < need) return;
                std::memcpy(&dst.sin_addr.s_addr, c.in.data() + 4, 4); std::memcpy(&dst.sin_port, c.in.data() + 8, 2);
                const uint8_t* p = c.in.data() + 4;
                std::snprintf(label, sizeof(label), "%u.%u.%u.%u:%u", p[0], p[1], p[2], p[3], (unsigned)ntohs(dst.sin_port));
            } else if (at == 3) {
                if (c.in.size() < 5) return; size_t hl = c.in[4]; need = 5 + hl + 2; if (c.in.size() < need) return;
                char host[256]; if (hl >= sizeof(host)) { close_chan(c); return; }
                std::memcpy(host, c.in.data() + 5, hl); host[hl] = 0; std::memcpy(&dst.sin_port, c.in.data() + 5 + hl, 2);
                std::snprintf(label, sizeof(label), "%.96s:%u", host, (unsigned)ntohs(dst.sin_port));
                size_t hlen = strlen(host);
                if ((hlen > 4 && strcmp(host + hlen - 4, ".lan") == 0) ||
                    (hlen > 6 && strcmp(host + hlen - 6, ".local") == 0) ||
                    (hlen > 9 && strcmp(host + hlen - 9, ".internal") == 0)) {
                    uint8_t r[10] = {5, 4, 0, 1, 0, 0, 0, 0, 0, 0}; send_frame(c.id, CMD_DATA, r, 10); close_chan(c); return;
                }
                uint32_t ip = 0;
                app_log::timings().current_stage = "dns";
                uint64_t dns_start = app_log::now_ms();
                if (!resolve_host(host, &ip)) {
                    app_log::record_timing("dns", app_log::now_ms() - dns_start, host);
                    app_log::timings().current_stage = "usb_poll";
                    app_log::log("[s5] DNS fail %s", host);
                    uint8_t r[10] = {5, 4, 0, 1, 0, 0, 0, 0, 0, 0}; send_frame(c.id, CMD_DATA, r, 10); close_chan(c); return;
                }
                app_log::record_timing("dns", app_log::now_ms() - dns_start, host);
                app_log::timings().current_stage = "usb_poll";
                dst.sin_addr.s_addr = ip;
            } else {
                uint8_t r[10] = {5, 8, 0, 1, 0, 0, 0, 0, 0, 0}; send_frame(c.id, CMD_DATA, r, 10); close_chan(c); return;
            }
            c.in.erase(c.in.begin(), c.in.begin() + need);
            {
                uint32_t iph = ntohl(dst.sin_addr.s_addr);
                uint8_t o0 = (uint8_t)(iph >> 24), o1 = (uint8_t)((iph >> 16) & 0xFF);
                if (o0 == 10 || o0 == 127 || (o0 == 198 && (o1 == 18 || o1 == 19)) || (o0 == 100 && o1 >= 64 && o1 <= 127)) {
                    uint8_t r[10] = {5, 5, 0, 1, 0, 0, 0, 0, 0, 0}; send_frame(c.id, CMD_DATA, r, 10); close_chan(c); return;
                }
            }
            int rfd = ::socket(AF_INET, SOCK_STREAM, 0); if (rfd < 0) { close_chan(c); return; }
            if (!tune(rfd)) {
                app_log::log("[s5] nonblocking setup failed %s err=%d", label, errno);
                ::close(rfd);
                uint8_t r[10] = {5, 1, 0, 1, 0, 0, 0, 0, 0, 0};
                send_frame(c.id, CMD_DATA, r, 10);
                close_chan(c);
                return;
            }
            app_log::timings().current_stage = "connect";
            uint64_t connect_start = app_log::now_ms();
            int rc = ::connect(rfd, (struct sockaddr*)&dst, sizeof(dst));
            app_log::record_timing("connect", app_log::now_ms() - connect_start, label);
            app_log::timings().current_stage = "usb_poll";
            if (rc != 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
                app_log::log("[s5] conn fail %s err=%d", label, errno);
                ::close(rfd); uint8_t r[10] = {5, 5, 0, 1, 0, 0, 0, 0, 0, 0}; send_frame(c.id, CMD_DATA, r, 10); close_chan(c); return;
            }
            c.rfd = rfd;
            c.conn_ok = (rc == 0);
            c.st = c.conn_ok ? St::RELAY : St::CONNECTING;
            if (c.conn_ok) {
                uint8_t r[10] = {5, 0, 0, 1, 0, 0, 0, 0, 0, 0};
                send_frame(c.id, CMD_DATA, r, 10);
            }
            if (!c.in.empty()) { c.c2r.insert(c.c2r.end(), c.in.begin(), c.in.end()); c.in.clear(); }
        }
    }
};

Relay::Relay(SendFn fn, void* u) : impl_(new Impl{fn, u, {}, {}, 0, 0, 0, false, false, false}) {}
Relay::~Relay() { reset(); delete impl_; }
void Relay::reset() { for (auto& c : impl_->chans) if (c.rfd >= 0) ::close(c.rfd); impl_->chans.clear(); impl_->rx_buf.clear(); }

void Relay::on_usb_bytes(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    auto& b = impl_->rx_buf; b.insert(b.end(), data, data + len);
    while (b.size() >= 5) {
        uint16_t id = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
        uint8_t cmd = b[2]; uint16_t flen = (uint16_t)(((uint16_t)b[3] << 8) | b[4]);
        if (flen > 16384 || (cmd != CMD_OPEN && cmd != CMD_DATA && cmd != CMD_CLOSE)) { b.erase(b.begin()); continue; }
        if (b.size() < 5u + flen) break;
        const uint8_t* pay = b.data() + 5;
        if (cmd == CMD_OPEN) {
            int old = impl_->find(id);
            if (old >= 0) { if (impl_->chans[old].rfd >= 0) ::close(impl_->chans[old].rfd); impl_->chans.erase(impl_->chans.begin() + old); }
            impl_->chans.push_back(Chan{id, -1, St::GREET, false, {}, {}, 0, 0}); impl_->total++;
        } else if (cmd == CMD_DATA) {
            int i = impl_->find(id);
            if (i >= 0 && impl_->chans[i].st != St::CLOSED) {
                auto& c = impl_->chans[i]; impl_->rxb += flen;
                if (!impl_->first_rx && flen > 0) { impl_->first_rx = true; app_log::log("[s5] FIRST RX<-USB %u B", (unsigned)flen); }
                if (c.st == St::RELAY) c.c2r.insert(c.c2r.end(), pay, pay + flen);
                else { c.in.insert(c.in.end(), pay, pay + flen); impl_->step_handshake(c); }
            }
        } else if (cmd == CMD_CLOSE) {
            int i = impl_->find(id); if (i >= 0) impl_->chans[i].st = St::CLOSED;
        }
        b.erase(b.begin(), b.begin() + 5u + flen);
    }
}

void Relay::poll(int timeout_ms, bool allow_read) {
    std::vector<struct pollfd> fds; std::vector<size_t> idxs;
    for (size_t i = 0; i < impl_->chans.size(); ++i) {
        const auto& c = impl_->chans[i];
        if (c.st == St::CONNECTING && c.rfd >= 0) {
            fds.push_back({c.rfd, POLLOUT, 0});
            idxs.push_back(i);
            continue;
        }
        if (c.st == St::RELAY && c.rfd >= 0) {
            short ev = 0; if (allow_read && c.conn_ok) ev |= POLLIN; if (!c.conn_ok || !c.c2r.empty()) ev |= POLLOUT;
            fds.push_back({c.rfd, ev, 0}); idxs.push_back(i);
        }
    }
    if (fds.empty()) { if (timeout_ms > 0) usleep((useconds_t)timeout_ms * 1000); }
    else {
        ::poll(fds.data(), (nfds_t)fds.size(), timeout_ms);
        uint8_t tmp[4096];
        for (size_t k = 0; k < fds.size(); ++k) {
            auto& c = impl_->chans[idxs[k]]; short rev = fds[k].revents;
            if (c.st == St::CONNECTING && (rev & (POLLOUT | POLLERR | POLLHUP))) {
                int err = 0; socklen_t el = sizeof(err);
                if (::getsockopt(c.rfd, SOL_SOCKET, SO_ERROR, &err, &el) != 0) err = errno;
                if (err != 0) {
                    app_log::log("[s5] conn failed err=%d", err);
                    uint8_t r[10] = {5, 5, 0, 1, 0, 0, 0, 0, 0, 0};
                    impl_->send_frame(c.id, CMD_DATA, r, 10);
                    impl_->close_chan(c);
                    continue;
                }
                c.conn_ok = true;
                c.st = St::RELAY;
                uint8_t r[10] = {5, 0, 0, 1, 0, 0, 0, 0, 0, 0};
                impl_->send_frame(c.id, CMD_DATA, r, 10);
            }
            if (!c.conn_ok && (rev & (POLLOUT | POLLERR | POLLHUP))) {
                int err = 0; socklen_t el = sizeof(err); ::getsockopt(c.rfd, SOL_SOCKET, SO_ERROR, &err, &el);
                if (err == 0) c.conn_ok = true; else { app_log::log("[s5] X so=%d", err); impl_->close_chan(c); continue; }
            }
            if (c.conn_ok && !c.c2r.empty()) {
                while (!c.c2r.empty()) {
                    ssize_t n = ::send(c.rfd, c.c2r.data(), c.c2r.size(), MSG_DONTWAIT);
                    if (n > 0) { c.up += (uint32_t)n; c.c2r.erase(c.c2r.begin(), c.c2r.begin() + n); }
                    else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN || errno == EINPROGRESS || errno == EALREADY)) break;
                    else { if (errno != 0) { app_log::log("[s5] X se=%d", errno); impl_->close_chan(c); } break; }
                }
            }
            if (c.st == St::RELAY && c.conn_ok && allow_read && (rev & (POLLIN | POLLHUP))) {
                for (int r = 0; r < 4; ++r) {
                    ssize_t n = ::recv(c.rfd, tmp, sizeof(tmp), MSG_DONTWAIT);
                    if (n > 0) { c.dn += (uint32_t)n; impl_->send_frame(c.id, CMD_DATA, tmp, (uint16_t)n); if ((size_t)n < sizeof(tmp)) break; }
                    else if (n == 0) { /* quiet */ impl_->close_chan(c); break; }
                    else { if (errno != 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN && errno != EINPROGRESS) { app_log::log("[s5] X re=%d", errno); impl_->close_chan(c); } break; }
                }
            }
        }
    }
    for (int i = (int)impl_->chans.size() - 1; i >= 0; --i) {
        if (impl_->chans[i].st == St::CLOSED) { if (impl_->chans[i].rfd >= 0) ::close(impl_->chans[i].rfd); impl_->chans.erase(impl_->chans.begin() + i); }
    }
}

size_t Relay::active_chans() const { return impl_->chans.size(); }
uint32_t Relay::total_chans() const { return impl_->total; }
uint64_t Relay::rx_bytes() const { return impl_->rxb; }
uint64_t Relay::tx_bytes() const { return impl_->txb; }
}
