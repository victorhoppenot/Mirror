#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_log.h"
#include "bsp_board_extra.h"
#include "ble_audio.h"
#include "audio_play.h"
#include "touch.h"
#include "display.h"

#define TAG "audio_capture"

#define N_SAMPLES           1024
#define SAMPLE_RATE         16000
#define CHANNELS            2

/* ES7210 模拟增益，最大 37.5 dB（3 dB 步进） */
#define MIC_ANALOG_GAIN_DB  37.5f
/* 数字增益倍数，带饱和限幅 */
#define MIC_DIGITAL_GAIN    8

__attribute__((aligned(16))) int16_t raw_data[N_SAMPLES * CHANNELS];
__attribute__((aligned(16))) int16_t mono_data[N_SAMPLES];

/* ------------------ 麦克风采集任务 ------------------ */
void audio_capture_task(void *pvParameters)
{
    if (bsp_extra_codec_init() != ESP_OK)
    {
        ESP_LOGE(TAG, "Audio codec init failed");
        vTaskDelete(NULL);
    }

    audio_play_codec_ready();

    esp_err_t gain_ret = bsp_extra_codec_mic_gain_set(MIC_ANALOG_GAIN_DB);
    if (gain_ret != ESP_OK)
    {
        ESP_LOGW(TAG, "Mic gain set failed: %d", gain_ret);
    }

    size_t bytes_read;
    uint32_t dropped = 0;
    bool was_talking = false;

    while (1)
    {
        esp_err_t ret = bsp_extra_i2s_read(raw_data, sizeof(raw_data), &bytes_read, portMAX_DELAY);
        if (ret != ESP_OK || bytes_read != sizeof(raw_data))
        {
            ESP_LOGW(TAG, "I2S read error: %d, bytes: %d", ret, bytes_read);
            continue;
        }

        // 合并左右声道为单声道 16-bit PCM，并施加数字增益（饱和限幅）
        for (int i = 0; i < N_SAMPLES; i++)
        {
            int32_t left = raw_data[i * CHANNELS];
            int32_t right = raw_data[i * CHANNELS + 1];
            int32_t sample = ((left + right) / 2) * MIC_DIGITAL_GAIN;

            if (sample > INT16_MAX)
            {
                sample = INT16_MAX;
            }
            else if (sample < INT16_MIN)
            {
                sample = INT16_MIN;
            }
            mono_data[i] = (int16_t)sample;
        }

        /* 按住说话：只有手指在屏幕上时才录音 */
        bool talking = touch_is_pressed();

        if (talking && !was_talking)
        {
            /* 抢话：用户要说话，就别再把上一段回复播完 */
            audio_play_stop();
            ESP_LOGI(TAG, "talk start");
        }
        else if (!talking && was_talking)
        {
            /* 松手即一句话的结束，明确告诉服务器，不用它靠静默去猜 */
            ble_audio_mark_talk_end();
            ESP_LOGI(TAG, "talk end");
        }
        was_talking = talking;

        if (!talking)
        {
            continue;
        }

        /* 一次按住就是一句话，端点由按下/松手决定，不做本地 VAD */
        if (ble_audio_send(mono_data, sizeof(mono_data)) == 0)
        {
            dropped++;
            if ((dropped % 100) == 1)
            {
                ESP_LOGW(TAG, "BLE buffer full, dropped %" PRIu32 " blocks", dropped);
            }
        }
    }
}

/* ------------------ 主函数 ------------------ */
void app_main(void)
{
    ESP_LOGI(TAG, "Starting microphone capture over BLE (%d Hz mono s16le)", SAMPLE_RATE);

    /* 放音初始化失败不致命：麦克风上行仍然可用，只是听不到回复 */
    esp_err_t play_ret = audio_play_init();
    if (play_ret != ESP_OK)
    {
        ESP_LOGE(TAG, "playback disabled: %s", esp_err_to_name(play_ret));
    }

    /* 屏幕和触摸都不是语音链路的必需项，失败只记录不中断 */
    esp_err_t display_ret = display_init();
    if (display_ret == ESP_OK)
    {
        display_ret = display_fill(DISPLAY_WHITE);
    }
    if (display_ret != ESP_OK)
    {
        ESP_LOGE(TAG, "display disabled: %s", esp_err_to_name(display_ret));
    }

    /* 触摸失败同样不致命：语音链路不依赖它 */
    esp_err_t touch_ret = touch_init();
    if (touch_ret != ESP_OK)
    {
        ESP_LOGE(TAG, "touch disabled: %s", esp_err_to_name(touch_ret));
    }

    ESP_ERROR_CHECK(ble_audio_init());

    xTaskCreate(audio_capture_task, "audio_capture", 6 * 1024, NULL, 5, NULL);
}
