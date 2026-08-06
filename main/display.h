#pragma once

#include <stdint.h>
#include "esp_err.h"

/* RGB565 */
#define DISPLAY_WHITE   0xFFFF
#define DISPLAY_BLACK   0x0000

/**
 * @brief 初始化 AMOLED 面板并点亮背光。不使用 LVGL。
 */
esp_err_t display_init(void);

/**
 * @brief 用单一颜色填满整屏。
 *
 * 410x502x16bpp 的整屏缓冲要 412 KB，内部 RAM 放不下，
 * 因此按横条分块推送。
 */
esp_err_t display_fill(uint16_t rgb565);
