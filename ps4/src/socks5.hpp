#pragma once
#include <cstddef>
#include <cstdint>
namespace socks5 {
class Server {
public:
    Server(); ~Server();
    bool start(uint16_t port = 1080);
    void poll(int timeout_ms = 0);
    void stop();
    uint32_t total_conns() const { return total_conns_; }
    size_t active_conns() const { return active_conns_; }
    uint64_t rx_bytes() const { return rx_bytes_; }
    uint64_t tx_bytes() const { return tx_bytes_; }
private:
    int listen_fd_ = -1;
    uint32_t total_conns_ = 0;
    size_t active_conns_ = 0;
    uint64_t rx_bytes_ = 0, tx_bytes_ = 0;
};
}
