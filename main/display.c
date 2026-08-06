#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "bsp/esp32_c6_touch_amoled_2_06.h"
#include "bsp/display.h"
#include "display.h"

#define TAG "display"

/* 每次推送的横条高度。410 x 20 x 2B = 16 KB，内部 RAM 扛得住 */
#define STRIP_ROWS      20
#define STRIP_BYTES     (BSP_LCD_H_RES * STRIP_ROWS * (BSP_LCD_BITS_PER_PIXEL / 8))

static esp_lcd_panel_handle_t panel;

esp_err_t display_init(void)
{
    const bsp_display_config_t cfg = {
        .max_transfer_sz = STRIP_BYTES,
    };

    esp_err_t ret = bsp_display_new(&cfg, &panel, NULL);
    if (ret != ESP_OK || panel == NULL) {
        ESP_LOGE(TAG, "panel init failed: %s", esp_err_to_name(ret));
        return ret == ESP_OK ? ESP_FAIL : ret;
    }

    /* bsp_display_new 已经做了 reset/init/disp_on，这里只管亮度 */
    if (bsp_display_brightness_set(100) != ESP_OK) {
        ESP_LOGW(TAG, "brightness set failed");
    }

    ESP_LOGI(TAG, "panel ready (%dx%d, %d bpp)",
             BSP_LCD_H_RES, BSP_LCD_V_RES, BSP_LCD_BITS_PER_PIXEL);
    return ESP_OK;
}

esp_err_t display_fill(uint16_t rgb565)
{
    if (panel == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint16_t *strip = heap_caps_malloc(STRIP_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    if (strip == NULL) {
        ESP_LOGE(TAG, "strip buffer alloc failed (%d bytes)", STRIP_BYTES);
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < BSP_LCD_H_RES * STRIP_ROWS; i++) {
        strip[i] = rgb565;
    }

    esp_err_t ret = ESP_OK;
    for (int y = 0; y < BSP_LCD_V_RES; y += STRIP_ROWS) {
        int rows = BSP_LCD_V_RES - y;
        if (rows > STRIP_ROWS) {
            rows = STRIP_ROWS;
        }
        /* draw_bitmap 的结束坐标是开区间 */
        ret = esp_lcd_panel_draw_bitmap(panel, 0, y, BSP_LCD_H_RES, y + rows, strip);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "draw_bitmap failed at y=%d: %s", y, esp_err_to_name(ret));
            break;
        }
    }

    free(strip);
    return ret;
}
