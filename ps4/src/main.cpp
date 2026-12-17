#include "net_relay.hpp"
#include "status_log.hpp"
#include "tv_ui.hpp"
#include "usb_adb.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

struct AppCtx {
    usb_adb::AdbUsb* adb;
    std::vector<uint8_t> rx_buf;
    net_relay::Relay* relay;
    uint64_t rx_bytes = 0;
    uint64_t tx_bytes = 0;
};

static int g_http_fd = -1;
static tv_ui::Screen g_screen;
static uint32_t g_last_seq = 0;
static uint64_t g_last_draw_ms = 0;

static uint64_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

static void maybe_redraw(const char* status, const AppCtx* ctx) {
    uint64_t t = now_ms();
    if (app_log::seq() != g_last_seq || (t - g_last_draw_ms >= 1000)) {
        g_last_seq = app_log::seq();
        g_last_draw_ms = t;
        g_screen.render(status, ctx ? ctx->rx_bytes : 0, ctx ? ctx->tx_bytes : 0, app_log::buffer());
    }
}

static void init_http_status() {
    g_http_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (g_http_fd < 0) return;
    int one = 1;
    ::setsockopt(g_http_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int fl = ::fcntl(g_http_fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(g_http_fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(8899);
    if (::bind(g_http_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(g_http_fd, 4) != 0) {
        ::close(g_http_fd);
        g_http_fd = -1;
        app_log::log("[http] bind/listen 8899 failed: %d", errno);
    } else {
        app_log::log("[http] status page listening on :8899");
    }
}

static void poll_http_status() {
    if (g_http_fd < 0) return;
    for (int i = 0; i < 4; ++i) {
        int c = ::accept(g_http_fd, nullptr, nullptr);
        if (c < 0) break;
        char req[256];
        (void)::recv(c, req, sizeof(req), 0);
        const std::string& body = app_log::buffer();
        char hdr[256];
        int hlen = std::snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nRefresh: 2\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
            body.size());
        if (hlen > 0) (void)::send(c, hdr, static_cast<size_t>(hlen), 0);
        if (!body.empty()) (void)::send(c, body.data(), body.size(), 0);
        ::close(c);
    }
}

static void on_relay_to_phone(const uint8_t* pkt, size_t len, void* user) {
    auto* ctx = static_cast<AppCtx*>(user);
    if (!ctx->adb->is_tunnel_open() || len > 1500) return;
    uint8_t frame[1502];
    frame[0] = static_cast<uint8_t>((len >> 8) & 0xFF);
    frame[1] = static_cast<uint8_t>(len & 0xFF);
    std::memcpy(frame + 2, pkt, len);
    ctx->tx_bytes += len;
    ctx->adb->send_tunnel_data(frame, len + 2);
}

static void on_usb_data(const uint8_t* data, size_t len, void* user) {
    auto* ctx = static_cast<AppCtx*>(user);
    ctx->rx_buf.insert(ctx->rx_buf.end(), data, data + len);
    while (ctx->rx_buf.size() >= 2) {
        uint16_t pkt_len = (static_cast<uint16_t>(ctx->rx_buf[0]) << 8) | ctx->rx_buf[1];
        if (pkt_len == 0 || pkt_len > 2048) { ctx->rx_buf.clear(); break; }
        if (ctx->rx_buf.size() < 2u + pkt_len) break;
        ctx->rx_bytes += pkt_len;
        ctx->relay->handle_phone_packet(ctx->rx_buf.data() + 2, pkt_len);
        ctx->rx_buf.erase(ctx->rx_buf.begin(), ctx->rx_buf.begin() + 2 + pkt_len);
    }
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_screen.init();
    app_log::log("PS4 USB Net starting...");
    init_http_status();
    maybe_redraw("INITIALIZING", nullptr);

    usb_adb::AdbUsb adb;
    if (!adb.init()) {
        app_log::log("Failed to init libSceUsbd.");
        for (;;) { poll_http_status();
                if (now_ms() - last_stat >= 4000 && (ctx.rx_bytes != lrx || ctx.tx_bytes != ltx)) { last_stat = now_ms(); lrx = ctx.rx_bytes; ltx = ctx.tx_bytes; app_log::log("[stat] rx=%llu tx=%llu q=%zu ready=%d", (unsigned long long)lrx, (unsigned long long)ltx, adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0); } maybe_redraw("USB INIT ERROR", nullptr); usleep(100000); }
    }

    AppCtx ctx{&adb, {}, nullptr, 0, 0};
    net_relay::Relay relay(on_relay_to_phone, &ctx);
    ctx.relay = &relay;

    for (;;) {
        app_log::log("Waiting for Android device (USB Debugging ON)...");
        while (!adb.connect_device()) {
            for (int k = 0; k < 20; ++k) {
                poll_http_status();
                if (now_ms() - last_stat >= 4000 && (ctx.rx_bytes != lrx || ctx.tx_bytes != ltx)) { last_stat = now_ms(); lrx = ctx.rx_bytes; ltx = ctx.tx_bytes; app_log::log("[stat] rx=%llu tx=%llu q=%zu ready=%d", (unsigned long long)lrx, (unsigned long long)ltx, adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0); }
                maybe_redraw("WAITING FOR USB", &ctx);
                usleep(100000);
            }
        }
        while (true) {
            ctx.rx_buf.clear();
            relay.reset();
            app_log::log("Opening tcp:31416...");
            adb.open_tunnel("tcp:31416");
            bool ok = true; uint64_t last_stat = now_ms(), lrx = 0, ltx = 0;
            while (ok) {
                poll_http_status();
                if (now_ms() - last_stat >= 4000 && (ctx.rx_bytes != lrx || ctx.tx_bytes != ltx)) { last_stat = now_ms(); lrx = ctx.rx_bytes; ltx = ctx.tx_bytes; app_log::log("[stat] rx=%llu tx=%llu q=%zu ready=%d", (unsigned long long)lrx, (unsigned long long)ltx, adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0); }
                maybe_redraw(adb.is_tunnel_open() ? "TUNNEL OPEN" : "ADB CONNECTED", &ctx);
                for (int i = 0; i < 16; ++i) {
                    int pr = adb.poll_usb(on_usb_data, &ctx, i == 0 ? 10 : 2);
                    if (pr < 0) { ok = false; break; }
                    if (pr == 0) break;
                }
                if (ok) relay.poll_sockets(2, !adb.tx_busy());
            }
            app_log::log("Tunnel closed, retrying...");
            for (int k = 0; k < 10; ++k) {
                poll_http_status();
                if (now_ms() - last_stat >= 4000 && (ctx.rx_bytes != lrx || ctx.tx_bytes != ltx)) { last_stat = now_ms(); lrx = ctx.rx_bytes; ltx = ctx.tx_bytes; app_log::log("[stat] rx=%llu tx=%llu q=%zu ready=%d", (unsigned long long)lrx, (unsigned long long)ltx, adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0); }
                maybe_redraw("RETRYING TUNNEL", &ctx);
                usleep(100000);
            }
        }
    }
    return 0;
}
