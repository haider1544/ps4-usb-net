#pragma once
#include <cstddef>
#include <cstdint>

namespace net_relay {

struct IpHeader {
    uint8_t ver_ihl;
    uint8_t tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t ttl;
    uint8_t protocol;
    uint16_t check;
    uint32_t saddr;
    uint32_t daddr;
} __attribute__((packed));

struct UdpHeader {
    uint16_t source;
    uint16_t dest;
    uint16_t len;
    uint16_t check;
} __attribute__((packed));

struct TcpHeader {
    uint16_t source;
    uint16_t dest;
    uint32_t seq;
    uint32_t ack_seq;
    uint8_t doff_res;
    uint8_t flags;
    uint16_t window;
    uint16_t check;
    uint16_t urg_ptr;
} __attribute__((packed));

enum TcpFlags : uint8_t {
    TCP_FIN = 0x01,
    TCP_SYN = 0x02,
    TCP_RST = 0x04,
    TCP_PSH = 0x08,
    TCP_ACK = 0x10,
};

uint16_t ip_checksum(const void* data, size_t len);
uint16_t transport_checksum(uint32_t saddr_be, uint32_t daddr_be, uint8_t proto, const void* payload, size_t len);

using SendPacketFn = void (*)(const uint8_t* pkt, size_t len, void* user);

class Relay {
public:
    Relay(SendPacketFn send_fn, void* user);
    ~Relay();
    void handle_phone_packet(const uint8_t* pkt, size_t len);
    void poll_sockets(int timeout_ms, bool allow_tcp_read = true);
    void get_stats(uint32_t& utx, uint32_t& urx, uint32_t& syn, uint32_t& est, uint32_t& rst, uint32_t& tdata) const;
    void reset();
private:
    struct Impl;
    Impl* impl_;
};

} // namespace net_relay
