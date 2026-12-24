#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace usb_adb {

using OnTunnelDataFn = void (*)(const uint8_t* data, size_t len, void* user);

class AdbUsb {
public:
    AdbUsb();
    ~AdbUsb();

    bool init();
    bool connect_device();
    bool needs_device_reconnect() const;
    bool open_tunnel(const char* service = "tcp:31416");
    bool send_tunnel_data(const uint8_t* data, size_t len);
    void flush_tx();
    int poll_usb(OnTunnelDataFn on_data, void* user, int timeout_ms);
    void disconnect();
    void set_idle(void (*f)()) { idle_ = f; }
    bool is_tunnel_open() const { return tunnel_open_; }
    bool tx_busy() const { return tx_queue_.size() >= 256; }
    size_t tx_queue_len() const { return tx_queue_.size(); }
    bool is_peer_ready() const { return peer_ready_; }
    uint32_t okay_rx() const { return okay_rx_; }
    uint32_t wrte_tx() const { return wrte_tx_; }
    uint32_t wrte_rx() const { return wrte_rx_; }
    uint32_t retries() const { return retries_; }
    uint32_t last_cmd() const { return last_cmd_; }
    int32_t last_rrc() const { return last_rrc_; }
    int32_t last_error_code() const { return last_error_code_; }

private:
    bool send_packet(uint32_t cmd, uint32_t arg0, uint32_t arg1, const void* data, uint32_t len);
    bool recv_packet(uint32_t* cmd, uint32_t* arg0, uint32_t* arg1, uint8_t* buf, uint32_t* len, uint32_t max_len, int timeout_ms, bool complete_header = false);

    void (*idle_)() = nullptr;
    void* dev_handle_ = nullptr;
    int iface_num_ = -1;
    uint8_t ep_in_ = 0;
    uint8_t ep_out_ = 0;
    uint32_t local_id_ = 1;
    uint32_t remote_id_ = 0;
    bool tunnel_open_ = false;
    bool peer_ready_ = false;
    bool io_failed_ = false;
    uint64_t last_wrte_ms_ = 0;
    uint32_t okay_rx_ = 0, wrte_tx_ = 0, wrte_rx_ = 0, retries_ = 0, last_cmd_ = 0;
    int32_t last_rrc_ = 0;
    int32_t last_error_code_ = 0;
    uint8_t rx_header_[24] = {};
    uint32_t rx_header_bytes_ = 0;
    std::deque<std::vector<uint8_t>> tx_queue_;
};

} // namespace usb_adb
