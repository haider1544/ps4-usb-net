#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

namespace app_log {

inline std::string& buffer() {
    static std::string buf;
    return buf;
}

inline uint32_t& seq() {
    static uint32_t s = 0;
    return s;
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

} // namespace app_log
