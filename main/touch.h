#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/**
 * @brief 初始化电容触摸并启动轮询任务，每次按下打印一行坐标。
 *
 * 只依赖 I2C，不需要先初始化显示。
 */
esp_err_t touch_init(void);

/**
 * @brief 当前是否有手指按在屏幕上。
 */
bool touch_is_pressed(void);
