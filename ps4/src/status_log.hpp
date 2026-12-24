#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <time.h>

namespace app_log {

struct TimingStats {
    const char* current_stage = "startup";
    const char* last_stage = "startup";
    const char* last_slow_stage = "none";
    uint64_t last_slow_ms = 0;
    char last_slow_detail[128] = {};
    uint64_t usb_poll_last_ms = 0, usb_poll_max_ms = 0;
    uint64_t usb_send_last_ms = 0, usb_send_max_ms = 0;
    uint64_t mux_step_last_ms = 0, mux_step_max_ms = 0;
    uint64_t dns_last_ms = 0, dns_max_ms = 0;
    uint64_t connect_last_ms = 0, connect_max_ms = 0;
    uint64_t ui_last_ms = 0, ui_max_ms = 0;
    uint64_t http_last_ms = 0, http_max_ms = 0;
    uint64_t loop_last_ms = 0, loop_max_ms = 0;
    uint64_t usb_connect_last_ms = 0, usb_connect_max_ms = 0;
    uint64_t tunnel_open_last_ms = 0, tunnel_open_max_ms = 0;
    uint64_t tv_flip_last_ms = 0, tv_flip_max_ms = 0;
};

inline TimingStats& timings() {
    static TimingStats stats;
    return stats;
}

inline uint64_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

inline std::string& buffer() {
    static std::string buf;
    return buf;
}

inline uint32_t& seq() {
    static uint32_t s = 0;
    return s;
}

inline std::string last_lines(size_t count) {
    const auto& text = buffer();
    size_t start = 0;
    size_t end = text.size();
    if (end > 0 && text[end - 1] == '\n') --end;
    while (count > 0 && end > 0) {
        size_t newline = text.rfind('\n', end - 1);
        if (newline == std::string::npos) return text;
        --count;
        if (count == 0) {
            start = newline + 1;
            break;
        }
        end = newline;
    }
    return text.substr(start);
}

inline void log(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    std::printf("%s\n", line);
    auto& b = buffer();
    b += line;
    b += '\n';
    if (b.size() > 16384) b.erase(0, b.size() - 12288);
    seq()++;
}

inline void record_timing(const char* stage, uint64_t elapsed_ms, const char* detail) {
    auto& stats = timings();
    stats.last_stage = stage;
    uint64_t* last = nullptr;
    uint64_t* maximum = nullptr;
    if (std::strcmp(stage, "usb_poll") == 0) { last = &stats.usb_poll_last_ms; maximum = &stats.usb_poll_max_ms; }
    else if (std::strcmp(stage, "usb_send") == 0) { last = &stats.usb_send_last_ms; maximum = &stats.usb_send_max_ms; }
    else if (std::strcmp(stage, "mux_step") == 0) { last = &stats.mux_step_last_ms; maximum = &stats.mux_step_max_ms; }
    else if (std::strcmp(stage, "dns") == 0) { last = &stats.dns_last_ms; maximum = &stats.dns_max_ms; }
    else if (std::strcmp(stage, "connect") == 0) { last = &stats.connect_last_ms; maximum = &stats.connect_max_ms; }
    else if (std::strcmp(stage, "ui") == 0) { last = &stats.ui_last_ms; maximum = &stats.ui_max_ms; }
    else if (std::strcmp(stage, "http") == 0) { last = &stats.http_last_ms; maximum = &stats.http_max_ms; }
    else if (std::strcmp(stage, "loop_total") == 0) { last = &stats.loop_last_ms; maximum = &stats.loop_max_ms; }
    else if (std::strcmp(stage, "usb_connect") == 0) { last = &stats.usb_connect_last_ms; maximum = &stats.usb_connect_max_ms; }
    else if (std::strcmp(stage, "tunnel_open") == 0) { last = &stats.tunnel_open_last_ms; maximum = &stats.tunnel_open_max_ms; }
    else if (std::strcmp(stage, "tv_flip") == 0) { last = &stats.tv_flip_last_ms; maximum = &stats.tv_flip_max_ms; }
    if (!last) return;
    *last = elapsed_ms;
    if (elapsed_ms > *maximum) *maximum = elapsed_ms;
    if (elapsed_ms > 50) {
        if (elapsed_ms > stats.last_slow_ms) {
            stats.last_slow_stage = stage;
            stats.last_slow_ms = elapsed_ms;
            std::snprintf(stats.last_slow_detail, sizeof(stats.last_slow_detail), "%s", detail ? detail : "-");
        }
        log("[slow] stage=%s ms=%llu detail=%s", stage, static_cast<unsigned long long>(elapsed_ms), detail ? detail : "-");
    }
}

} // namespace app_log
