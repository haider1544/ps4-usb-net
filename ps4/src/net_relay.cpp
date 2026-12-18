#include <sys/ioctl.h>
#include "status_log.hpp"
#include "net_relay.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace net_relay {

static uint32_t checksum_acc(const uint8_t* data, size_t len, uint32_t sum) {
    while (len > 1) {
        sum += (static_cast<uint32_t>(data[0]) << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) sum += static_cast<uint32_t>(data[0]) << 8;
    return sum;
}

static uint16_t checksum_finish(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

uint16_t ip_checksum(const void* data, size_t len) {
    return htons(checksum_finish(checksum_acc(static_cast<const uint8_t*>(data), len, 0)));
}

uint16_t transport_checksum(uint32_t saddr_be, uint32_t daddr_be, uint8_t proto, const void* payload, size_t len) {
    uint32_t sum = 0;
    uint32_t s = ntohl(saddr_be), d = ntohl(daddr_be);
    sum += ((s >> 16) & 0xFFFFu) + (s & 0xFFFFu);
    sum += ((d >> 16) & 0xFFFFu) + (d & 0xFFFFu);
    sum += static_cast<uint32_t>(proto) + static_cast<uint32_t>(len);
    return htons(checksum_finish(checksum_acc(static_cast<const uint8_t*>(payload), len, sum)));
}

static void set_nonblock(int fd) {
    int f = fcntl(fd, F_GETFL, 0);
    if (f >= 0) fcntl(fd, F_SETFL, f | O_NONBLOCK);
    struct timeval tv{0, 100000};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static uint64_t now_sec() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec);
}

struct UdpSession {
    uint32_t phone_ip, remote_ip;
    uint16_t phone_port, remote_port;
    int fd;
    uint64_t last_active;
};

enum class TcpState { SYN_SENT, ESTABLISHED, CLOSED };

struct TcpSession {
    uint32_t phone_ip, remote_ip;
    uint16_t phone_port, remote_port;
    int fd;
    TcpState state;
    uint32_t my_seq, phone_seq;
    uint16_t ip_id;
    uint64_t last_active;
    std::vector<uint8_t> tx_to_remote;
    bool fin_pending;
};

struct Relay::Impl {
    SendPacketFn send_fn;
    void* user;
    std::vector<UdpSession> udp_sessions;
    std::vector<TcpSession> tcp_sessions;
    uint16_t next_ip_id = 1;
    uint32_t c_utx=0, c_urx=0, c_syn=0, c_est=0, c_rst=0, c_tdata=0, c_tpay=0, c_tbad=0;
    int c_err=0, c_so=0; short c_rev=0;

    void send_udp_to_phone(const UdpSession& s, const uint8_t* payload, size_t len) {
        if (len > 1472) len = 1472;
        uint8_t pkt[1500];
        auto* ip = reinterpret_cast<IpHeader*>(pkt);
        auto* udp = reinterpret_cast<UdpHeader*>(pkt + sizeof(IpHeader));
        std::memset(ip, 0, sizeof(IpHeader));
        ip->ver_ihl = 0x45;
        ip->tot_len = htons(static_cast<uint16_t>(sizeof(IpHeader) + sizeof(UdpHeader) + len));
        ip->id = htons(next_ip_id++);
        ip->frag_off = htons(0x4000);
        ip->ttl = 64;
        ip->protocol = 17;
        ip->saddr = s.remote_ip;
        ip->daddr = s.phone_ip;
        ip->check = ip_checksum(ip, sizeof(IpHeader));

        udp->source = s.remote_port;
        udp->dest = s.phone_port;
        udp->len = htons(static_cast<uint16_t>(sizeof(UdpHeader) + len));
        udp->check = 0;
        if (len > 0) std::memcpy(pkt + sizeof(IpHeader) + sizeof(UdpHeader), payload, len);
        udp->check = transport_checksum(ip->saddr, ip->daddr, 17, udp, sizeof(UdpHeader) + len);
        if (udp->check == 0) udp->check = 0xFFFF;
        send_fn(pkt, sizeof(IpHeader) + sizeof(UdpHeader) + len, user);
    }

    size_t send_tcp_to_phone(TcpSession& s, uint8_t flags, const uint8_t* payload, size_t len) {
        if (len > 1460) len = 1460;
        uint8_t pkt[1500];
        auto* ip = reinterpret_cast<IpHeader*>(pkt);
        auto* tcp = reinterpret_cast<TcpHeader*>(pkt + sizeof(IpHeader));
        std::memset(ip, 0, sizeof(IpHeader));
        std::memset(tcp, 0, sizeof(TcpHeader));
        ip->ver_ihl = 0x45;
        ip->tot_len = htons(static_cast<uint16_t>(sizeof(IpHeader) + sizeof(TcpHeader) + len));
        ip->id = htons(s.ip_id++);
        ip->frag_off = htons(0x4000);
        ip->ttl = 64;
        ip->protocol = 6;
        ip->saddr = s.remote_ip;
        ip->daddr = s.phone_ip;
        ip->check = ip_checksum(ip, sizeof(IpHeader));

        tcp->source = s.remote_port;
        tcp->dest = s.phone_port;
        tcp->seq = htonl(s.my_seq);
        tcp->ack_seq = htonl(s.phone_seq);
        tcp->doff_res = (sizeof(TcpHeader) / 4) << 4;
        tcp->flags = flags;
        tcp->window = htons(65535);
        if (len > 0) std::memcpy(pkt + sizeof(IpHeader) + sizeof(TcpHeader), payload, len);
        tcp->check = transport_checksum(ip->saddr, ip->daddr, 6, tcp, sizeof(TcpHeader) + len);

        if (flags & (TCP_SYN | TCP_FIN)) s.my_seq += 1;
        s.my_seq += static_cast<uint32_t>(len);
        send_fn(pkt, sizeof(IpHeader) + sizeof(TcpHeader) + len, user);
        return len;
    }

    bool flush_tcp_remote(TcpSession& s) {
        while (!s.tx_to_remote.empty()) {
            ssize_t sent = ::send(s.fd, s.tx_to_remote.data(), s.tx_to_remote.size(), MSG_DONTWAIT);
            if (sent > 0) {
                s.tx_to_remote.erase(s.tx_to_remote.begin(), s.tx_to_remote.begin() + sent);
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                return false;
            }
        }
        return true;
    }

    void handle_udp(const IpHeader* ip, const uint8_t* l4, size_t l4_len) {
        if (l4_len < sizeof(UdpHeader)) return;
        const auto* udp = reinterpret_cast<const UdpHeader*>(l4);
        uint16_t udp_len = ntohs(udp->len);
        if (udp_len < sizeof(UdpHeader) || udp_len > l4_len) return;
        uint64_t t = now_sec();
        UdpSession* sess = nullptr;
        for (auto& s : udp_sessions) {
            if (s.phone_ip == ip->saddr && s.remote_ip == ip->daddr &&
                s.phone_port == udp->source && s.remote_port == udp->dest) {
                sess = &s; break;
            }
        }
        if (!sess) {
            int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) return;
            set_nonblock(fd);
            udp_sessions.push_back({ip->saddr, ip->daddr, udp->source, udp->dest, fd, t});
            sess = &udp_sessions.back();
        }
        sess->last_active = t;
        struct sockaddr_in dst {};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = sess->remote_ip;
        dst.sin_port = sess->remote_port;
        c_utx++;
        ::sendto(sess->fd, l4 + sizeof(UdpHeader), udp_len - sizeof(UdpHeader), 0,
                 reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
    }

    void handle_tcp(const IpHeader* ip, const uint8_t* l4, size_t l4_len) {
        if (l4_len < sizeof(TcpHeader)) return;
        const auto* tcp = reinterpret_cast<const TcpHeader*>(l4);
        size_t doff = static_cast<size_t>((tcp->doff_res >> 4) * 4);
        if (doff < sizeof(TcpHeader) || doff > l4_len) return;
        const uint8_t* payload = l4 + doff;
        size_t payload_len = l4_len - doff;
        uint32_t seq = ntohl(tcp->seq);
        uint64_t t = now_sec();

        int idx = -1;
        for (size_t i = 0; i < tcp_sessions.size(); ++i) {
            auto& s = tcp_sessions[i];
            if (s.phone_ip == ip->saddr && s.remote_ip == ip->daddr &&
                s.phone_port == tcp->source && s.remote_port == tcp->dest) {
                idx = static_cast<int>(i); break;
            }
        }
        if (tcp->flags & TCP_RST) {
            if (idx >= 0) { ::close(tcp_sessions[idx].fd); tcp_sessions.erase(tcp_sessions.begin() + idx); }
            return;
        }
        if (tcp->flags & TCP_SYN) {
            c_syn++;
            if (idx >= 0 && tcp_sessions[idx].state == TcpState::SYN_SENT) return;
            if (idx >= 0 && tcp_sessions[idx].state == TcpState::ESTABLISHED) { send_tcp_to_phone(tcp_sessions[idx], TCP_SYN | TCP_ACK, nullptr, 0); return; }
            if (idx >= 0) { ::close(tcp_sessions[idx].fd); tcp_sessions.erase(tcp_sessions.begin() + idx); }
            int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) return;
            set_nonblock(fd);
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            struct sockaddr_in dst {};
            dst.sin_family = AF_INET;
            dst.sin_addr.s_addr = ip->daddr;
            dst.sin_port = tcp->dest;
            int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
            if (rc != 0 && errno != EINPROGRESS) { c_err = errno; app_log::log("[tcp] conn err=%d", errno); }
            TcpSession ns{ip->saddr, ip->daddr, tcp->source, tcp->dest, fd, TcpState::SYN_SENT,
                          0x10000000u + static_cast<uint32_t>(t * 1024), seq + 1, 1, t, {}, false};
            if (rc == 0) {
                c_est++;
                ns.state = TcpState::ESTABLISHED;
                send_tcp_to_phone(ns, TCP_SYN | TCP_ACK, nullptr, 0);
            } else if (errno != EINPROGRESS) {
                c_rst++;
                send_tcp_to_phone(ns, TCP_RST | TCP_ACK, nullptr, 0);
                ::close(fd);
                return;
            }
            tcp_sessions.push_back(ns);
            return;
        }
        if (idx < 0) return;
        auto& s = tcp_sessions[idx];
        s.last_active = t;
        if (payload_len > 0 && s.state == TcpState::ESTABLISHED) {
            if (c_tpay == 0) app_log::log("[tcp] first payload len=%zu", payload_len);
            c_tpay++;
            if (seq == s.phone_seq) {
                s.tx_to_remote.insert(s.tx_to_remote.end(), payload, payload + payload_len);
                s.phone_seq += static_cast<uint32_t>(payload_len);
                if (!flush_tcp_remote(s)) {
                    send_tcp_to_phone(s, TCP_RST | TCP_ACK, nullptr, 0);
                    ::close(s.fd);
                    tcp_sessions.erase(tcp_sessions.begin() + idx);
                    return;
                }
            }
            else { if (c_tbad == 0) app_log::log("[tcp] seq mismatch %u != %u", seq, s.phone_seq); c_tbad++; }
            send_tcp_to_phone(s, TCP_ACK, nullptr, 0);
        }
        if (tcp->flags & TCP_FIN) {
            if (seq + payload_len == s.phone_seq || payload_len == 0) s.phone_seq += 1;
            if (s.tx_to_remote.empty()) {
                send_tcp_to_phone(s, TCP_FIN | TCP_ACK, nullptr, 0);
                ::close(s.fd);
                tcp_sessions.erase(tcp_sessions.begin() + idx);
            } else {
                s.fin_pending = true;
            }
        }
    }
};

Relay::Relay(SendPacketFn send_fn, void* user) : impl_(new Impl{send_fn, user, {}, {}, 1}) {}
Relay::~Relay() { reset(); delete impl_; }

void Relay::reset() {
    for (auto& s : impl_->udp_sessions) ::close(s.fd);
    impl_->udp_sessions.clear();
    for (auto& s : impl_->tcp_sessions) ::close(s.fd);
    impl_->tcp_sessions.clear();
}

void Relay::handle_phone_packet(const uint8_t* pkt, size_t len) {
    if (len < sizeof(IpHeader)) return;
    const auto* ip = reinterpret_cast<const IpHeader*>(pkt);
    if ((ip->ver_ihl >> 4) != 4) return;
    size_t ihl = static_cast<size_t>((ip->ver_ihl & 0x0F) * 4);
    if (ihl < sizeof(IpHeader) || ihl > len) return;
    uint16_t tot = ntohs(ip->tot_len);
    if (tot < ihl || tot > len) return;
    if (ip->protocol == 17) impl_->handle_udp(ip, pkt + ihl, tot - ihl);
    else if (ip->protocol == 6) impl_->handle_tcp(ip, pkt + ihl, tot - ihl);
}

void Relay::poll_sockets(int timeout_ms, bool allow_tcp_read) {
    size_t n_udp = impl_->udp_sessions.size(), n_tcp = impl_->tcp_sessions.size();
    if (n_udp + n_tcp == 0) {
        if (timeout_ms > 0) usleep(static_cast<useconds_t>(timeout_ms) * 1000);
        return;
    }
    std::vector<struct pollfd> fds;
    fds.reserve(n_udp + n_tcp);
    for (const auto& s : impl_->udp_sessions) fds.push_back({s.fd, POLLIN, 0});
    for (const auto& s : impl_->tcp_sessions) {
        short ev = 0;
        if (s.state == TcpState::SYN_SENT) {
            ev = POLLOUT | POLLWRNORM;
        } else if (s.state == TcpState::ESTABLISHED) {
            if (allow_tcp_read) ev |= POLLIN;
            if (!s.tx_to_remote.empty()) ev |= POLLOUT;
        }
        fds.push_back({s.fd, ev, 0});
    }

    int rc = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), timeout_ms);
    uint64_t t = now_sec();
    if (rc > 0) {
        for (size_t i = 0; i < n_udp; ++i) {
            if (fds[i].revents & POLLIN) {
                uint8_t buf[1472];
                struct sockaddr_in from {}; socklen_t flen = sizeof(from);
                ssize_t n = ::recvfrom(impl_->udp_sessions[i].fd, buf, sizeof(buf), 0, reinterpret_cast<struct sockaddr*>(&from), &flen);
                if (n > 0) { impl_->c_urx++; impl_->udp_sessions[i].last_active = t; impl_->send_udp_to_phone(impl_->udp_sessions[i], buf, static_cast<size_t>(n)); }
            }
        }
        for (size_t i = 0; i < n_tcp; ++i) {
            auto& s = impl_->tcp_sessions[i];
            short rev = fds[n_udp + i].revents;
            if (s.state == TcpState::SYN_SENT && rev) { impl_->c_rev = rev;
                int err = 0; socklen_t elen = sizeof(err);
                ::getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &err, &elen); impl_->c_so = err;
                if (err == 0) { impl_->c_est++; s.state = TcpState::ESTABLISHED; s.last_active = t; impl_->send_tcp_to_phone(s, TCP_SYN | TCP_ACK, nullptr, 0); }
                else { impl_->c_rst++; app_log::log("[tcp] so_err=%d rev=%x", err, (int)rev); impl_->send_tcp_to_phone(s, TCP_RST | TCP_ACK, nullptr, 0); s.state = TcpState::CLOSED; }
            } else if (s.state == TcpState::ESTABLISHED) {
                if ((rev & POLLOUT) && !s.tx_to_remote.empty()) {
                    s.last_active = t;
                    if (!impl_->flush_tcp_remote(s)) {
                        impl_->send_tcp_to_phone(s, TCP_RST | TCP_ACK, nullptr, 0);
                        s.state = TcpState::CLOSED;
                        continue;
                    }
                    if (s.fin_pending && s.tx_to_remote.empty()) {
                        impl_->send_tcp_to_phone(s, TCP_FIN | TCP_ACK, nullptr, 0);
                        s.state = TcpState::CLOSED;
                        continue;
                    }
                }
                if (allow_tcp_read && (rev & (POLLIN | POLLERR | POLLHUP))) {
                    uint8_t buf[4096];
                    ssize_t n = ::recv(s.fd, buf, sizeof(buf), MSG_DONTWAIT);
                    if (n > 0) {
                        if (impl_->c_tdata == 0) app_log::log("[tcp] FIRST SERVER DATA %zd B!", n);
                        impl_->c_tdata++;
                        s.last_active = t;
                        size_t off = 0, total = static_cast<size_t>(n);
                        while (off < total) {
                            off += impl_->send_tcp_to_phone(s, TCP_PSH | TCP_ACK, buf + off, total - off);
                        }
                    } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                        impl_->send_tcp_to_phone(s, TCP_FIN | TCP_ACK, nullptr, 0);
                        s.state = TcpState::CLOSED;
                    }
                }
            }
        }
    }
    for (int i = static_cast<int>(impl_->udp_sessions.size()) - 1; i >= 0; --i) {
        if (t - impl_->udp_sessions[i].last_active > 90) { ::close(impl_->udp_sessions[i].fd); impl_->udp_sessions.erase(impl_->udp_sessions.begin() + i); }
    }
    for (int i = static_cast<int>(impl_->tcp_sessions.size()) - 1; i >= 0; --i) {
        if (impl_->tcp_sessions[i].state == TcpState::CLOSED || (t - impl_->tcp_sessions[i].last_active > 300)) {
            ::close(impl_->tcp_sessions[i].fd); impl_->tcp_sessions.erase(impl_->tcp_sessions.begin() + i);
        }
    }
}

void Relay::get_stats(uint32_t& utx, uint32_t& urx, uint32_t& syn, uint32_t& est, uint32_t& rst, uint32_t& tdata) const {
    utx = impl_->c_utx; urx = impl_->c_urx; syn = impl_->c_syn; est = impl_->c_est; rst = impl_->c_rst; tdata = impl_->c_tdata;
}

} // namespace net_relay
