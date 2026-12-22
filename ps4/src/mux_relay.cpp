#include "mux_relay.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace mux_relay {
static constexpr uint8_t CMD_OPEN = 1, CMD_DATA = 2, CMD_CLOSE = 3;

static void tune(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv{0, 200000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

struct Chan { uint16_t id = 0; int fd = -1; bool closed = false; std::vector<uint8_t> to_s5; };

struct Relay::Impl {
    SendFn send_fn; void* user;
    std::vector<uint8_t> rx_buf;
    std::vector<Chan> chans;
    uint32_t total = 0; uint64_t rxb = 0, txb = 0;

    void send_frame(uint16_t id, uint8_t cmd, const uint8_t* data, uint16_t len) {
        if (!send_fn) return;
        std::vector<uint8_t> pkt(5 + len);
        pkt[0] = (id >> 8) & 0xFF; pkt[1] = id & 0xFF; pkt[2] = cmd;
        pkt[3] = (len >> 8) & 0xFF; pkt[4] = len & 0xFF;
        if (len && data) std::memcpy(pkt.data() + 5, data, len);
        send_fn(pkt.data(), pkt.size(), user);
        if (cmd == CMD_DATA) txb += len;
    }

    int find(uint16_t id) {
        for (size_t i = 0; i < chans.size(); ++i) if (chans[i].id == id) return (int)i;
        return -1;
    }

    void open_chan(uint16_t id) {
        int old = find(id);
        if (old >= 0) { if (chans[old].fd >= 0) ::close(chans[old].fd); chans.erase(chans.begin() + old); }
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { send_frame(id, CMD_CLOSE, nullptr, 0); return; }
        tune(fd);
        struct sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dst.sin_port = htons(1080);
        int rc = ::connect(fd, (struct sockaddr*)&dst, sizeof(dst));
        if (rc != 0 && errno != EINPROGRESS) { ::close(fd); send_frame(id, CMD_CLOSE, nullptr, 0); return; }
        chans.push_back(Chan{id, fd, false, {}});
        total++;
    }
};

Relay::Relay(SendFn fn, void* u) : impl_(new Impl{fn, u, {}, {}, 0, 0, 0}) {}
Relay::~Relay() { reset(); delete impl_; }

void Relay::reset() {
    for (auto& c : impl_->chans) if (c.fd >= 0) ::close(c.fd);
    impl_->chans.clear(); impl_->rx_buf.clear();
}

void Relay::on_usb_bytes(const uint8_t* data, size_t len) {
    if (!data || !len) return;
    auto& b = impl_->rx_buf;
    b.insert(b.end(), data, data + len);
    while (b.size() >= 5) {
        uint16_t id = ((uint16_t)b[0] << 8) | b[1];
        uint8_t cmd = b[2];
        uint16_t flen = ((uint16_t)b[3] << 8) | b[4];
        if (flen > 16384 || (cmd != CMD_OPEN && cmd != CMD_DATA && cmd != CMD_CLOSE)) { b.erase(b.begin()); continue; }
        if (b.size() < 5u + flen) break;
        const uint8_t* pay = b.data() + 5;
        if (cmd == CMD_OPEN) impl_->open_chan(id);
        else if (cmd == CMD_DATA) {
            int i = impl_->find(id);
            if (i >= 0 && !impl_->chans[i].closed) { impl_->chans[i].to_s5.insert(impl_->chans[i].to_s5.end(), pay, pay + flen); impl_->rxb += flen; }
        } else if (cmd == CMD_CLOSE) {
            int i = impl_->find(id);
            if (i >= 0) impl_->chans[i].closed = true;
        }
        b.erase(b.begin(), b.begin() + 5u + flen);
    }
}

void Relay::poll(int timeout_ms, bool allow_read) {
    if (impl_->chans.empty()) { if (timeout_ms > 0) usleep((useconds_t)timeout_ms * 1000); return; }
    std::vector<struct pollfd> fds;
    fds.reserve(impl_->chans.size());
    for (const auto& c : impl_->chans) {
        short ev = 0;
        if (!c.closed && c.fd >= 0) { if (allow_read) ev |= POLLIN; if (!c.to_s5.empty()) ev |= POLLOUT; }
        fds.push_back({c.fd, ev, 0});
    }
    ::poll(fds.data(), (nfds_t)fds.size(), timeout_ms);
    uint8_t tmp[4096];
    for (size_t i = 0; i < impl_->chans.size(); ++i) {
        auto& c = impl_->chans[i];
        short rev = fds[i].revents;
        if (!c.closed && !c.to_s5.empty()) {
            while (!c.to_s5.empty()) {
                ssize_t n = ::send(c.fd, c.to_s5.data(), c.to_s5.size(), MSG_DONTWAIT);
                if (n > 0) c.to_s5.erase(c.to_s5.begin(), c.to_s5.begin() + n);
                else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN || errno == EINPROGRESS || errno == EALREADY)) break;
                else { c.closed = true; impl_->send_frame(c.id, CMD_CLOSE, nullptr, 0); break; }
            }
        }
        if (!c.closed && allow_read && (rev & (POLLIN | POLLHUP))) {
            ssize_t n = ::recv(c.fd, tmp, sizeof(tmp), MSG_DONTWAIT);
            if (n > 0) impl_->send_frame(c.id, CMD_DATA, tmp, (uint16_t)n);
            else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN && errno != EINPROGRESS)) { c.closed = true; impl_->send_frame(c.id, CMD_CLOSE, nullptr, 0); }
        }
    }
    for (int i = (int)impl_->chans.size() - 1; i >= 0; --i) {
        if (impl_->chans[i].closed) { if (impl_->chans[i].fd >= 0) ::close(impl_->chans[i].fd); impl_->chans.erase(impl_->chans.begin() + i); }
    }
}

size_t Relay::active_chans() const { return impl_->chans.size(); }
uint32_t Relay::total_chans() const { return impl_->total; }
uint64_t Relay::rx_bytes() const { return impl_->rxb; }
uint64_t Relay::tx_bytes() const { return impl_->txb; }
}
