#include "mux_relay.hpp"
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
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

struct AppCtx {
    usb_adb::AdbUsb* adb;
    std::vector<uint8_t> rx_buf;
    mux_relay::Relay* relay;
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
        struct pollfd hpfd{g_http_fd, POLLIN, 0}; if (::poll(&hpfd, 1, 0) <= 0 || !(hpfd.revents & POLLIN)) break;
        int c = ::accept(g_http_fd, nullptr, nullptr);
        if (c < 0) break;
        char req[256];
        (void)::recv(c, req, sizeof(req), MSG_DONTWAIT);
        std::string body = app_log::last_lines(40);
        const auto& timing = app_log::timings();
        char sb[1024];
        if (g_ctx_ptr) {
            unsigned int active = g_ctx_ptr->relay ? static_cast<unsigned int>(g_ctx_ptr->relay->active_chans()) : 0;
            unsigned int total = g_ctx_ptr->relay ? g_ctx_ptr->relay->total_chans() : 0;
            int size = std::snprintf(sb, sizeof(sb),
                "\n--- LIVE timings ---\nrx=%llu tx=%llu open=%d q=%zu ready=%d okay=%u wtx=%u wrx=%u rtry=%u loop_ms=%llu loops=%llu rrc=%d S5=%u/%u current_stage=%s last_stage=%s last_slow=%s/%llums detail=%s\n"
                "usb_poll_ms=%llu/%llu usb_send_ms=%llu/%llu mux_step_ms=%llu/%llu dns_ms=%llu/%llu connect_ms=%llu/%llu ui_ms=%llu/%llu http_ms=%llu/%llu\n"
                "loop_total_ms=%llu/%llu usb_connect_ms=%llu/%llu tunnel_open_ms=%llu/%llu tv_flip_ms=%llu/%llu\n",
                static_cast<unsigned long long>(g_ctx_ptr->rx_bytes), static_cast<unsigned long long>(g_ctx_ptr->tx_bytes),
                g_ctx_ptr->adb->is_tunnel_open() ? 1 : 0, g_ctx_ptr->adb->tx_queue_len(),
                g_ctx_ptr->adb->is_peer_ready() ? 1 : 0, g_ctx_ptr->adb->okay_rx(), g_ctx_ptr->adb->wrte_tx(),
                g_ctx_ptr->adb->wrte_rx(), g_ctx_ptr->adb->retries(), static_cast<unsigned long long>(g_loop_ms),
                static_cast<unsigned long long>(g_loops), g_ctx_ptr->adb->last_rrc(), active, total, timing.current_stage,
                timing.last_stage, timing.last_slow_stage, static_cast<unsigned long long>(timing.last_slow_ms), timing.last_slow_detail,
                static_cast<unsigned long long>(timing.usb_poll_last_ms), static_cast<unsigned long long>(timing.usb_poll_max_ms),
                static_cast<unsigned long long>(timing.usb_send_last_ms), static_cast<unsigned long long>(timing.usb_send_max_ms),
                static_cast<unsigned long long>(timing.mux_step_last_ms), static_cast<unsigned long long>(timing.mux_step_max_ms),
                static_cast<unsigned long long>(timing.dns_last_ms), static_cast<unsigned long long>(timing.dns_max_ms),
                static_cast<unsigned long long>(timing.connect_last_ms), static_cast<unsigned long long>(timing.connect_max_ms),
                static_cast<unsigned long long>(timing.ui_last_ms), static_cast<unsigned long long>(timing.ui_max_ms),
                static_cast<unsigned long long>(timing.http_last_ms), static_cast<unsigned long long>(timing.http_max_ms),
                static_cast<unsigned long long>(timing.loop_last_ms), static_cast<unsigned long long>(timing.loop_max_ms),
                static_cast<unsigned long long>(timing.usb_connect_last_ms), static_cast<unsigned long long>(timing.usb_connect_max_ms),
                static_cast<unsigned long long>(timing.tunnel_open_last_ms), static_cast<unsigned long long>(timing.tunnel_open_max_ms),
                static_cast<unsigned long long>(timing.tv_flip_last_ms), static_cast<unsigned long long>(timing.tv_flip_max_ms));
            if (size > 0) body.append(sb, static_cast<size_t>(size) < sizeof(sb) ? static_cast<size_t>(size) : sizeof(sb) - 1);
        } else {
            int size = std::snprintf(sb, sizeof(sb), "\n--- LIVE timings ---\nstage=%s\n", timing.current_stage);
            if (size > 0) body.append(sb, static_cast<size_t>(size));
        }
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
    if (!ctx || !ctx->adb->is_tunnel_open() || len == 0) return;
    ctx->tx_bytes += len;
    ctx->adb->send_tunnel_data(pkt, len);
}

static void on_usb_data(const uint8_t* data, size_t len, void* user) {
    auto* ctx = static_cast<AppCtx*>(user);
    if (!ctx || !data || len == 0) return;
    ctx->rx_bytes += len;
    if (ctx->relay) ctx->relay->on_usb_bytes(data, len);
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_screen.init();
    app_log::log("PS4 USB Net build #%d starting...", updater::kCurrentBuild);
    init_http_status();
    int g_avail_build = -1;
            if (false && updater::init()) {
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

    maybe_redraw("INITIALIZING", nullptr);

    maybe_redraw("1:USB_INIT", nullptr);
    usb_adb::AdbUsb adb;
    if (!adb.init()) {
        app_log::log("Failed to init libSceUsbd.");
        for (;;) { poll_http_status();
                if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                maybe_redraw("USB INIT ERROR", nullptr); usleep(100000); }
    }

    g_socks5.start(1080);
    maybe_redraw("2:INIT_OK", nullptr);
    AppCtx ctx{&adb, {}, nullptr, 0, 0};
    mux_relay::Relay relay(on_relay_to_phone, &ctx);
    ctx.relay = &relay;
    g_ctx_ptr = &ctx;
    adb.set_idle([]{ poll_http_status(); maybe_redraw("CONNECTING ADB", g_ctx_ptr); });

    auto connect_device = [&adb]() {
        app_log::timings().current_stage = "usb_connect";
        uint64_t start = now_ms();
        bool connected = adb.connect_device();
        app_log::record_timing("usb_connect", now_ms() - start, connected ? "connect_device success" : "connect_device failed");
        return connected;
    };

    for (;;) {
        app_log::log("Waiting for Android device (USB Debugging ON)...");
        maybe_redraw("3:SEARCH_USB", &ctx);
        app_log::log("[main] 3A:calling connect");
        maybe_redraw("3A:CALL", &ctx);
        while (!connect_device()) {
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
            app_log::timings().current_stage = "tunnel_open";
            uint64_t open_start = now_ms();
            adb.open_tunnel("tcp:31416");
            app_log::record_timing("tunnel_open", now_ms() - open_start, "open_tunnel tcp:31416");
            bool ok = true; uint64_t last_stat = now_ms(), lrx = 0, ltx = 0;
            while (ok) {
                uint64_t loop_start = now_ms();
                g_loops++;
                app_log::timings().current_stage = "http";
                uint64_t step_start = now_ms();
                poll_http_status();
                app_log::record_timing("http", now_ms() - step_start, "poll_http_status");
                if (g_avail_build > 0 && updater::is_cross_pressed()) { int tb = g_avail_build; g_avail_build = -1; updater::download_and_install(tb); }
                if (now_ms() - last_stat >= 2000 && (ctx.rx_bytes != lrx || ctx.tx_bytes != ltx)) { last_stat = now_ms(); lrx = ctx.rx_bytes; ltx = ctx.tx_bytes; app_log::log("[stat] rx=%llu tx=%llu q=%zu ready=%d", (unsigned long long)lrx, (unsigned long long)ltx, adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0); }
                char st[96]; std::snprintf(st, sizeof(st), "%s S5:%zu/%u Q:%zu R:%d", adb.is_tunnel_open() ? "OPEN" : "ADB", relay.active_chans(), relay.total_chans(), adb.tx_queue_len(), adb.is_peer_ready() ? 1 : 0);
                app_log::timings().current_stage = "ui";
                step_start = now_ms();
                maybe_redraw(st, &ctx);
                app_log::record_timing("ui", now_ms() - step_start, "maybe_redraw");
                app_log::timings().current_stage = "usb_poll";
                step_start = now_ms();
                int pr = adb.poll_usb(on_usb_data, &ctx, 5);
                g_loop_ms = now_ms() - step_start;
                app_log::record_timing("usb_poll", g_loop_ms, pr < 0 ? "poll_usb error" : "poll_usb");
                if (pr < 0) { ok = false; }
                if (ok) {
                    app_log::timings().current_stage = "mux_step";
                    step_start = now_ms();
                    g_socks5.poll(0);
                    relay.poll(2, !adb.tx_busy());
                    app_log::record_timing("mux_step", now_ms() - step_start, "socks5.poll+relay.poll");
                    app_log::timings().current_stage = "usb_send";
                    step_start = now_ms();
                    adb.flush_tx();
                    app_log::record_timing("usb_send", now_ms() - step_start, "flush_tx");
                    app_log::timings().current_stage = "mux_step";
                    step_start = now_ms();
                    g_socks5.poll(0);
                    app_log::record_timing("mux_step", now_ms() - step_start, "socks5.poll");
                    app_log::timings().current_stage = "usb_send";
                    step_start = now_ms();
                    adb.flush_tx();
                    app_log::record_timing("usb_send", now_ms() - step_start, "flush_tx");
                }
                app_log::timings().current_stage = "loop_total";
                app_log::record_timing("loop_total", now_ms() - loop_start, "main loop iteration");
            }
            app_log::log("Tunnel closed, retrying... reason=0x%08x", static_cast<uint32_t>(adb.last_error_code()));
            if (adb.needs_device_reconnect()) {
                app_log::log("[main] USB device error; reconnecting ADB device");
                relay.reset();
                ctx.rx_buf.clear();
                adb.disconnect();
                break;
            }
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
