#pragma once
#include <cstdint>
#include <string>

namespace tv_ui {

class Screen {
public:
    bool init();
    void render(const char* status, uint64_t rx_bytes, uint64_t tx_bytes, const std::string& log_text);

private:
    int video_ = -1;
    void* video_mem_ = nullptr;
    long direct_off_ = 0;
    size_t direct_size_ = 0;
    uint32_t* fb_[2] = {nullptr, nullptr};
    int cur_fb_ = 0;
    uint64_t frame_id_ = 0;
    static constexpr int W = 1280;
    static constexpr int H = 720;

    void fill_rect(uint32_t* fb, int x, int y, int w, int h, uint32_t argb);
    void draw_char(uint32_t* fb, int x, int y, char c, uint32_t argb, int scale);
    void draw_text(uint32_t* fb, int x, int y, const char* s, uint32_t argb, int scale);
};

} // namespace tv_ui
