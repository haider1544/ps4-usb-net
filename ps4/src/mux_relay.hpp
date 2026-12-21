#pragma once
#include <cstddef>
#include <cstdint>

namespace mux_relay {
using SendFn = void (*)(const uint8_t* data, size_t len, void* user);

class Relay {
public:
    Relay(SendFn send_fn, void* user);
    ~Relay();
    void reset();
    void on_usb_bytes(const uint8_t* data, size_t len);
    void poll(int timeout_ms = 0, bool allow_read = true);
    size_t active_chans() const;
    uint32_t total_chans() const;
    uint64_t rx_bytes() const;
    uint64_t tx_bytes() const;
private:
    struct Impl;
    Impl* impl_;
};
}
