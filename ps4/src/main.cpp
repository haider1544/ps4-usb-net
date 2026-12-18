#include "net_relay.hpp"
#include "status_log.hpp"
#include "tv_ui.hpp"
#include "usb_adb.hpp"
#include "updater.hpp"
#include "socks5.hpp"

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
static AppCtx* g_ctx_ptr = nullptr;
static uint64_t g_loop_ms = 0;
static uint64_t g_loops = 0;
static tv_ui::Screen g_screen;
static socks5::Server g_socks5;
static uint32_t g_last_seq = 0;
static uint64_t g_last_draw_ms = 0;

static uint64_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

static void maybe_redraw(const char* status, const AppCtx* ctx) {
    uint64_t t = now_ms();
    if (app_log::seq() != g_last_seq || (t - g_last_draw_ms >= 500)) {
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
        (void)::recv(c, req, sizeof(req), MSG_DONTWAIT);
        std::string body = app_log::buffer();
        if (g_ctx_ptr) { uint32_t utx=0,urx=0,syn=0,est=0,rst=0,td=0; if (g_ctx_ptr->relay) g_ctx_ptr->relay->get_stats(utx,urx,syn,est,rst,td); char sb[220]; std::snprintf(sb, sizeof(sb), "\n--- LIVE v28 ---\nrx=%llu tx=%llu open=%d q=%zu ready=%d okay=%u wtx=%u wrx=%u rtry=%u loop_ms=%llu loops=%llu rrc=%d\nutx=%u urx=%u syn=%u est=%u rst=%u tdata=%u\n", (unsigned long long)g_ctx_ptr->rx_bytes, (unsigned long long)g_ctx_ptr->tx_bytes, g_ctx_ptr->adb->is_tunnel_open()?1:0, g_ctx_ptr->adb->tx_queue_len(), g_ctx_ptr->adb->is_peer_ready()?1:0, g_ctx_ptr->adb->okay_rx(), g_ctx_ptr->adb->wrte_tx(), g_ctx_ptr->adb->wrte_rx(), g_ctx_ptr->adb->retries(), (unsigned long long)g_loop_ms, (unsigned long long)g_loops, g_ctx_ptr->adb->last_rrc(), utx, urx, syn, est, rst, td); body += sb; }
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
    if (!ctx || !data || len == 0) return;
    ctx->rx_buf.insert(ctx->rx_buf.end(), data, data + len);
    while (ctx->rx_buf.size() >= 2) {
        uint16_t pkt_len = (static_cast<uint16_t>(ctx->rx_buf[0]) << 8) | ctx->rx_buf[1];
        if (pkt_len == 0 || pkt_len > 2048) {
            app_log::log("[usb] drop bad frame len=%u", static_cast<unsigned>(pkt_len));
            ctx->rx_buf.erase(ctx->rx_buf.begin(), ctx->rx_buf.begin() + 1);
            continue;
        }
        if (ctx->rx_buf.size() < 2u + pkt_len) break;
        ctx->rx_bytes += pkt_len;
        if (ctx->relay) ctx->relay->handle_phone_packet(ctx->rx_buf.data() + 2, pkt_len);
        ctx->rx_buf.erase(ctx->rx_buf.begin(), ctx->rx_buf.begin() + 2 + pkt_len);
    }
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_screen.init();
    app_log::log("PS4 USB Net build #%d starting...", updater::kCurrentBuild);
    init_http_status();
    g_socks5.start(1080);
    int g_avail_build = -1;
    app_log::log("[upd] Checking latest build...");
    maybe_redraw("CHECKING UPDATE", nullptr);
    if (updater::init()) {
        int lat = updater::check_latest_build();
        if (lat > updater::kCurrentBuild) {
            g_avail_build = lat;
            app_log::log("[UPDATE] Build #%d ready! [X]=Install  [TRIANGLE]=Skip", lat);
            while (g_avail_build > 0) {
                poll_http_status();
                maybe_redraw("UPDATE AVAILABLE", nullptr);
                if (updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                if (updater::is_triangle_pressed()) { app_log::log("[upd] Skipped by user"); break; }
                usleep(100000);
            }
        } else if (lat > 0) {
            app_log::log("[upd] Up to date (#%d)", updater::kCurrentBuild);
        }
    }
    if (g_socks5.start(1080)) {
        app_log::log("[s5] READY! Point SocksDroid to PS4_IP:1080");
        for (;;) {
            poll_http_status();
            g_socks5.poll(10);
            if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
            char s5[64];
            std::snprintf(s5, sizeof(s5), "SOCKS5 :1080 C:%zu/%u", g_socks5.active_conns(), g_socks5.total_conns());
            static AppCtx dummy{nullptr, {}, nullptr, 0, 0};
            dummy.rx_bytes = g_socks5.rx_bytes();
            dummy.tx_bytes = g_socks5.tx_bytes();
            maybe_redraw(s5, &dummy);
        }
    }
    if (g_socks5.start(1080)) {
        app_log::log("[s5] READY! Point Super Proxy to PS4_IP:1080");
        for (;;) {
            poll_http_status();
            g_socks5.poll(10);
            if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
            char s5[64];
            std::snprintf(s5, sizeof(s5), "SOCKS5 :1080 C:%zu/%u", g_socks5.active_conns(), g_socks5.total_conns());
            static AppCtx dummy{nullptr, {}, nullptr, 0, 0};
            dummy.rx_bytes = g_socks5.rx_bytes();
            dummy.tx_bytes = g_socks5.tx_bytes();
            maybe_redraw(s5, &dummy);
        }
    }
    maybe_redraw("INITIALIZING", nullptr);

    maybe_redraw("1:USB_INIT", nullptr);
    usb_adb::AdbUsb adb;
    if (!adb.init()) {
        app_log::log("Failed to init libSceUsbd.");
        for (;;) { poll_http_status();
                if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                maybe_redraw("USB INIT ERROR", nullptr); usleep(100000); }
    }

    maybe_redraw("2:INIT_OK", nullptr);
    AppCtx ctx{&adb, {}, nullptr, 0, 0};
    net_relay::Relay relay(on_relay_to_phone, &ctx);
    ctx.relay = &relay;
    g_ctx_ptr = &ctx;
    adb.set_idle([]{ poll_http_status(); maybe_redraw("CONNECTING ADB", g_ctx_ptr); });

    for (;;) {
        app_log::log("Waiting for Android device (USB Debugging ON)...");
        maybe_redraw("3:SEARCH_USB", &ctx);
        while (!adb.connect_device()) {
            for (int k = 0; k < 20; ++k) {
                poll_http_status();
                if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                g_socks5.poll(1); maybe_redraw("WAITING FOR USB", &ctx);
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
                g_loops++;
                poll_http_status();
                if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                if (now_ms() - last_stat >= 4000 && (ctx.rx_bytes != lrx || ctx.tx_bytes != ltx)) { last_stat = now_ms(); lrx = ctx.rx_bytes; ltx = ctx.tx_bytes; app_log::log("[stat] rx=%llu tx=%llu q=%zu ready=%d", (unsigned long long)lrx, (unsigned long long)ltx, adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0); }
                uint32_t utx=0,urx=0,syn=0,est=0,rst=0,td=0; relay.get_stats(utx,urx,syn,est,rst,td); char st[96]; std::snprintf(st, sizeof(st), "%s Q:%zu R:%d E:%u D:%u", adb.is_tunnel_open() ? "OPEN" : "ADB", adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0, est, td); maybe_redraw(st, &ctx);
                uint64_t t0 = now_ms();
                int pr = adb.poll_usb(on_usb_data, &ctx, 50);
                g_loop_ms = now_ms() - t0;
                if (pr < 0) { ok = false; }
                if (ok) { relay.poll_sockets(2, !adb.tx_busy()); g_socks5.poll(0); adb.flush_tx(); }
            }
            app_log::log("Tunnel closed, retrying...");
            for (int k = 0; k < 10; ++k) {
                poll_http_status();
                if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                maybe_redraw("RETRYING TUNNEL", &ctx);
                usleep(100000);
            }
        }
    }
    return 0;
}
