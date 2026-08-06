#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lcd_touch.h"
#include "bsp/esp32_c6_touch_amoled_2_06.h"
#include "bsp/touch.h"
#include "touch.h"

#define TAG "touch"

/* 轮询周期。FT5x06 报点率约 60 Hz，20 ms 足够跟上手指 */
#define TOUCH_POLL_MS       20
/* 一次最多读取的触点数 */
#define TOUCH_MAX_POINTS    1

static esp_lcd_touch_handle_t touch_handle;
static volatile bool pressed;

static void touch_task(void *param)
{
    esp_lcd_touch_point_data_t points[TOUCH_MAX_POINTS];
    uint8_t count = 0;
    uint32_t press_count = 0;
    int64_t press_start_us = 0;

    while (1) {
        esp_err_t ret = esp_lcd_touch_read_data(touch_handle);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "read failed: %s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
            continue;
        }

        count = 0;
        ret = esp_lcd_touch_get_data(touch_handle, points, &count, TOUCH_MAX_POINTS);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "get_data failed: %s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
            continue;
        }
        bool now = count > 0;

        if (now && !pressed) {
            /* 只在按下的那一刻打印，按住不重复刷屏 */
            press_count++;
            press_start_us = esp_timer_get_time();
            ESP_LOGI(TAG, "press #%" PRIu32 " at x=%u y=%u (strength %u)",
                     press_count, points[0].x, points[0].y, points[0].strength);
        } else if (!now && pressed) {
            ESP_LOGI(TAG, "release after %" PRId64 " ms",
                     (esp_timer_get_time() - press_start_us) / 1000);
        }
        pressed = now;

        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
}

esp_err_t touch_init(void)
{
    esp_err_t ret = bsp_touch_new(NULL, &touch_handle);
    if (ret != ESP_OK || touch_handle == NULL) {
        ESP_LOGE(TAG, "touch init failed: %s", esp_err_to_name(ret));
        return ret == ESP_OK ? ESP_FAIL : ret;
    }

    if (xTaskCreate(touch_task, "touch", 3 * 1024, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "touch ready (%dx%d)", BSP_LCD_H_RES, BSP_LCD_V_RES);
    return ESP_OK;
}

bool touch_is_pressed(void)
{
    return pressed;
}
