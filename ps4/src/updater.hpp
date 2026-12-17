#pragma once
#include <cstdint>

namespace updater {

#ifndef APP_BUILD_NUM
#define APP_BUILD_NUM 1
#endif

constexpr int kCurrentBuild = APP_BUILD_NUM;

bool init();
int check_latest_build();
bool download_and_install(int target_build);
bool is_cross_pressed();
bool is_triangle_pressed();

} // namespace updater
