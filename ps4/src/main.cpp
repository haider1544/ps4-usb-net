#include "net_relay.hpp"
#include "usb_adb.hpp"

#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <vector>

struct AppCtx {
    usb_adb::AdbUsb* adb;
    std::vector<uint8_t> rx_buf;
    net_relay::Relay* relay;
};

static void on_relay_to_phone(const uint8_t* pkt, size_t len, void* user) {
    auto* ctx = static_cast<AppCtx*>(user);
    if (!ctx->adb->is_tunnel_open() || len > 1500) return;
    uint8_t frame[1502];
    frame[0] = static_cast<uint8_t>((len >> 8) & 0xFF);
    frame[1] = static_cast<uint8_t>(len & 0xFF);
    std::memcpy(frame + 2, pkt, len);
    ctx->adb->send_tunnel_data(frame, len + 2);
}

static void on_usb_data(const uint8_t* data, size_t len, void* user) {
    auto* ctx = static_cast<AppCtx*>(user);
    ctx->rx_buf.insert(ctx->rx_buf.end(), data, data + len);
    while (ctx->rx_buf.size() >= 2) {
        uint16_t pkt_len = (static_cast<uint16_t>(ctx->rx_buf[0]) << 8) | ctx->rx_buf[1];
        if (pkt_len == 0 || pkt_len > 2048) { ctx->rx_buf.clear(); break; }
        if (ctx->rx_buf.size() < 2u + pkt_len) break;
        ctx->relay->handle_phone_packet(ctx->rx_buf.data() + 2, pkt_len);
        ctx->rx_buf.erase(ctx->rx_buf.begin(), ctx->rx_buf.begin() + 2 + pkt_len);
    }
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("PS4 USB Net starting...\n");

    usb_adb::AdbUsb adb;
    if (!adb.init()) {
        std::printf("Failed to init libSceUsbd.\n");
        for (;;) sleep(5);
    }

    AppCtx ctx{&adb, {}, nullptr};
    net_relay::Relay relay(on_relay_to_phone, &ctx);
    ctx.relay = &relay;

    for (;;) {
        std::printf("Waiting for Android device (USB Debugging ON)...\n");
        while (!adb.connect_device()) sleep(1);

        while (true) {
            ctx.rx_buf.clear();
            relay.reset();
            std::printf("Opening localabstract:ps4usbnet...\n");
            adb.open_tunnel("localabstract:ps4usbnet");
            bool ok = true;
            while (ok) {
                ok = adb.poll_usb(on_usb_data, &ctx, 10);
                relay.poll_sockets(5);
            }
            std::printf("Tunnel closed, retrying...\n");
            sleep(1);
        }
    }
    return 0;
}
