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

enum class St { GREET, REQ, RELAY, CLOSED };

static void tune(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv{0, 200000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

struct Chan {
    uint16_t id = 0;
    int rfd = -1;
    St st = St::GREET;
    bool conn_ok = false;
    std::vector<uint8_t> in;
    std::vector<uint8_t> c2r;
};

struct Relay::Impl {
    SendFn send_fn;
    void* user;
    std::vector<uint8_t> rx_buf;
    std::vector<Chan> chans;
    uint32_t total = 0;
    uint64_t rxb = 0, txb = 0;
    bool first_greet = false, first_rx = false, first_tx = false;

    void send_frame(uint16_t id, uint8_t cmd, const uint8_t* data, uint16_t len) {
        if (!send_fn) return;
        std::vector<uint8_t> pkt(5 + len);
        pkt[0] = (uint8_t)((id >> 8) & 0xFF);
        pkt[1] = (uint8_t)(id & 0xFF);
        pkt[2] = cmd;
        pkt[3] = (uint8_t)((len >> 8) & 0xFF);
        pkt[4] = (uint8_t)(len & 0xFF);
        if (len > 0 && data) std::memcpy(pkt.data() + 5, data, len);
        send_fn(pkt.data(), pkt.size(), user);
        if (cmd == CMD_DATA) {
            txb += len;
            if (!first_tx && len > 0) { first_tx = true; app_log::log("[s5] FIRST TX->USB %u B", (unsigned)len); }
        }
    }

    int find(uint16_t id) {
        for (size_t i = 0; i < chans.size(); ++i)
            if (chans[i].id == id) return (int)i;
        return -1;
    }

    void close_chan(Chan& c) {
        if (c.st != St::CLOSED) {
            c.st = St::CLOSED;
            send_frame(c.id, CMD_CLOSE, nullptr, 0);
        }
    }

    void step_handshake(Chan& c) {
        if (c.st == St::GREET) {
            if (c.in.size() < 2) return;
            if (c.in[0] != 5) { close_chan(c); return; }
            size_t nm = c.in[1];
            if (c.in.size() < 2 + nm) return;
            c.in.erase(c.in.begin(), c.in.begin() + 2 + nm);
            uint8_t rep[2] = {5, 0};
            send_frame(c.id, CMD_DATA, rep, 2);
            if (!first_greet) { first_greet = true; app_log::log("[s5] GREET OK chan=%u", (unsigned)c.id); }
            c.st = St::REQ;
        }
        if (c.st == St::REQ) {
            if (c.in.size() < 4) return;
            if (c.in[0] != 5 || c.in[1] != 1) {
                uint8_t r[10] = {5, 7, 0, 1, 0, 0, 0, 0, 0, 0};
                send_frame(c.id, CMD_DATA, r, 10);
                close_chan(c);
                return;
            }
            uint8_t at = c.in[3];
            struct sockaddr_in dst{};
            dst.sin_family = AF_INET;
            size_t need = 0;
            char label[128] = "?";
            if (at == 1) {
                need = 10;
                if (c.in.size() < need) return;
                std::memcpy(&dst.sin_addr.s_addr, c.in.data() + 4, 4);
                std::memcpy(&dst.sin_port, c.in.data() + 8, 2);
                const uint8_t* p = c.in.data() + 4;
                std::snprintf(label, sizeof(label), "%u.%u.%u.%u:%u", p[0], p[1], p[2], p[3], (unsigned)ntohs(dst.sin_port));
            } else if (at == 3) {
                if (c.in.size() < 5) return;
                size_t hl = c.in[4];
                need = 5 + hl + 2;
                if (c.in.size() < need) return;
                char host[256];
                if (hl >= sizeof(host)) { close_chan(c); return; }
                std::memcpy(host, c.in.data() + 5, hl);
                host[hl] = 0;
                std::memcpy(&dst.sin_port, c.in.data() + 5 + hl, 2);
                std::snprintf(label, sizeof(label), "%.96s:%u", host, (unsigned)ntohs(dst.sin_port));
                struct addrinfo h{}, *res = nullptr;
                h.ai_family = AF_INET;
                h.ai_socktype = SOCK_STREAM;
                int grc = ::getaddrinfo(host, nullptr, &h, &res);
                if (grc != 0 || !res) {
                    app_log::log("[s5] DNS fail %s rc=%d", host, grc);
                    uint8_t r[10] = {5, 4, 0, 1, 0, 0, 0, 0, 0, 0};
                    send_frame(c.id, CMD_DATA, r, 10);
                    close_chan(c);
                    return;
                }
                dst.sin_addr = ((struct sockaddr_in*)res->ai_addr)->sin_addr;
                ::freeaddrinfo(res);
            } else {
                uint8_t r[10] = {5, 8, 0, 1, 0, 0, 0, 0, 0, 0};
                send_frame(c.id, CMD_DATA, r, 10);
                close_chan(c);
                return;
            }
            c.in.erase(c.in.begin(), c.in.begin() + need);
            int rfd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (rfd < 0) { close_chan(c); return; }
            tune(rfd);
            int rc = ::connect(rfd, (struct sockaddr*)&dst, sizeof(dst));
            if (rc != 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
                app_log::log("[s5] conn fail %s err=%d", label, errno);
                ::close(rfd);
                uint8_t r[10] = {5, 5, 0, 1, 0, 0, 0, 0, 0, 0};
                send_frame(c.id, CMD_DATA, r, 10);
                close_chan(c);
                return;
            }
            c.rfd = rfd;
            c.conn_ok = (rc == 0);
            c.st = St::RELAY;
            app_log::log("[s5] -> %s", label);
            uint8_t r[10] = {5, 0, 0, 1, 0, 0, 0, 0, 0, 0};
            send_frame(c.id, CMD_DATA, r, 10);
            if (!c.in.empty()) {
                c.c2r.insert(c.c2r.end(), c.in.begin(), c.in.end());
                c.in.clear();
            }
        }
    }
};

Relay::Relay(SendFn fn, void* u) : impl_(new Impl{fn, u, {}, {}, 0, 0, 0, false, false, false}) {}
Relay::~Relay() { reset(); delete impl_; }

void Relay::reset() {
    for (auto& c : impl_->chans) if (c.rfd >= 0) ::close(c.rfd);
    impl_->chans.clear();
    impl_->rx_buf.clear();
}

void Relay::on_usb_bytes(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    auto& b = impl_->rx_buf;
    b.insert(b.end(), data, data + len);
    while (b.size() >= 5) {
        uint16_t id = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
        uint8_t cmd = b[2];
        uint16_t flen = (uint16_t)(((uint16_t)b[3] << 8) | b[4]);
        if (flen > 16384 || (cmd != CMD_OPEN && cmd != CMD_DATA && cmd != CMD_CLOSE)) {
            b.erase(b.begin());
            continue;
        }
        if (b.size() < 5u + flen) break;
        const uint8_t* pay = b.data() + 5;
        if (cmd == CMD_OPEN) {
            int old = impl_->find(id);
            if (old >= 0) {
                if (impl_->chans[old].rfd >= 0) ::close(impl_->chans[old].rfd);
                impl_->chans.erase(impl_->chans.begin() + old);
            }
            impl_->chans.push_back(Chan{id, -1, St::GREET, false, {}, {}});
            impl_->total++;
        } else if (cmd == CMD_DATA) {
            int i = impl_->find(id);
            if (i >= 0 && impl_->chans[i].st != St::CLOSED) {
                auto& c = impl_->chans[i];
                impl_->rxb += flen;
                if (!impl_->first_rx && flen > 0) {
                    impl_->first_rx = true;
                    app_log::log("[s5] FIRST RX<-USB %u B", (unsigned)flen);
                }
                if (c.st == St::RELAY) c.c2r.insert(c.c2r.end(), pay, pay + flen);
                else {
                    c.in.insert(c.in.end(), pay, pay + flen);
                    impl_->step_handshake(c);
                }
            }
        } else if (cmd == CMD_CLOSE) {
            int i = impl_->find(id);
            if (i >= 0) impl_->chans[i].st = St::CLOSED;
        }
        b.erase(b.begin(), b.begin() + 5u + flen);
    }
}

void Relay::poll(int timeout_ms, bool allow_read) {
    std::vector<struct pollfd> fds;
    std::vector<size_t> idxs;
    for (size_t i = 0; i < impl_->chans.size(); ++i) {
        const auto& c = impl_->chans[i];
        if (c.st == St::RELAY && c.rfd >= 0) {
            short ev = 0;
            if (allow_read && c.conn_ok) ev |= POLLIN;
            if (!c.conn_ok || !c.c2r.empty()) ev |= POLLOUT;
            fds.push_back({c.rfd, ev, 0});
            idxs.push_back(i);
        }
    }
    if (fds.empty()) {
        if (timeout_ms > 0) usleep((useconds_t)timeout_ms * 1000);
    } else {
        ::poll(fds.data(), (nfds_t)fds.size(), timeout_ms);
        uint8_t tmp[4096];
        for (size_t k = 0; k < fds.size(); ++k) {
            auto& c = impl_->chans[idxs[k]];
            short rev = fds[k].revents;
            if (!c.conn_ok && (rev & (POLLOUT | POLLERR | POLLHUP))) {
                int err = 0;
                socklen_t el = sizeof(err);
                ::getsockopt(c.rfd, SOL_SOCKET, SO_ERROR, &err, &el);
                if (err == 0) c.conn_ok = true;
                else { impl_->close_chan(c); continue; }
            }
            if (c.conn_ok && !c.c2r.empty()) {
                while (!c.c2r.empty()) {
                    ssize_t n = ::send(c.rfd, c.c2r.data(), c.c2r.size(), MSG_DONTWAIT);
                    if (n > 0) c.c2r.erase(c.c2r.begin(), c.c2r.begin() + n);
                    else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN || errno == EINPROGRESS || errno == EALREADY)) break;
                    else { impl_->close_chan(c); break; }
                }
            }
            if (c.st == St::RELAY && c.conn_ok && allow_read && (rev & (POLLIN | POLLHUP))) {
                ssize_t n = ::recv(c.rfd, tmp, sizeof(tmp), MSG_DONTWAIT);
                if (n > 0) impl_->send_frame(c.id, CMD_DATA, tmp, (uint16_t)n);
                else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN && errno != EINPROGRESS)) impl_->close_chan(c);
            }
        }
    }
    for (int i = (int)impl_->chans.size() - 1; i >= 0; --i) {
        if (impl_->chans[i].st == St::CLOSED) {
            if (impl_->chans[i].rfd >= 0) ::close(impl_->chans[i].rfd);
            impl_->chans.erase(impl_->chans.begin() + i);
        }
    }
}

size_t Relay::active_chans() const { return impl_->chans.size(); }
uint32_t Relay::total_chans() const { return impl_->total; }
uint64_t Relay::rx_bytes() const { return impl_->rxb; }
uint64_t Relay::tx_bytes() const { return impl_->txb; }

} // namespace mux_relay
