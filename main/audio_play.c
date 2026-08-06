#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "bsp_board_extra.h"
#include "audio_play.h"

#define TAG "audio_play"

/* ESP32-C6 没有 PSRAM，缓冲区只能放在内部 RAM，因此不指望在设备上存下整段回复：
 * 整段缓冲由服务器负责，这里只需要吸收 BLE 抖动。64 KiB = 2 秒 @ 16 kHz 单声道。
 * 内存紧张时按 PLAY_RINGBUF_SIZES 依次降级，宁可缓冲短一点也不要开不起来 */
static const size_t PLAY_RINGBUF_SIZES[] = {64 * 1024, 48 * 1024, 32 * 1024};
static size_t play_rb_size;
/* 攒够这么多毫秒的音频（或收到结束标志）才开始出声。
 * 换算成字节要看格式，所以这里用时间表示 */
#define PLAY_PREBUFFER_MS    800
/* 只有连续这么多块（约 1 秒）都取不到数据才放弃本段回复。
 * 必须是“连续”：整段回复里零星的欠载是正常的，不该把回复拦腰截断 */
#define PLAY_MAX_STARVED     32
/* 每次写 I2S 的单声道采样数；codec 是双声道，写出的字节数是它的两倍 */
#define PLAY_CHUNK_SAMPLES  512
/* 放音结束后继续屏蔽麦克风的时间，覆盖喇叭与房间的回声拖尾 */
#define PLAY_TAIL_MS        250
/* 播放输出音量（0..100） */
#define PLAY_VOLUME         70

static RingbufHandle_t play_rb;
static volatile bool codec_ready;
static volatile bool flush_request;
static volatile bool end_seen;
static volatile int64_t last_play_us;
static volatile bool playing;

/* true 表示正在放音；false 表示还在攒预缓冲 */
static bool draining;
/* 本段回复的统计：喂不上数据的次数，以及实际播出的字节数 */
static uint32_t underruns;
static uint32_t starved;     /* 连续欠载的块数 */
static size_t played_bytes;
/* xRingbufferReceiveUpTo 可能在一个 16-bit 采样中间截断，留住这半个采样，
 * 否则丢掉一个字节会让后面所有采样错位，听起来就是持续的爆音 */
static bool have_odd_byte;
static uint8_t odd_byte;

static int16_t stereo_buf[PLAY_CHUNK_SAMPLES * 2];
static int16_t mono_buf[PLAY_CHUNK_SAMPLES + 1];
/* 一次最多读入的编码字节数，PCM 时和 mono_buf 等长 */
static uint8_t in_buf[PLAY_CHUNK_SAMPLES * sizeof(int16_t)];

/* 当前回复的编码格式，由包头带过来 */
static volatile uint8_t stream_format = AUDIO_PLAY_FMT_PCM16_16K;
/* G.711 µ-law 解码表 */
static int16_t ulaw_lut[256];
/* 8 kHz 升到 16 kHz 时线性插值用的上一个采样，跨块保留 */
static int16_t upsample_prev;

static void ulaw_lut_init(void)
{
    for (int i = 0; i < 256; i++) {
        int u = ~i & 0xFF;
        int t = ((u & 0x0F) << 3) + 0x84;
        t <<= ((unsigned)u & 0x70) >> 4;
        ulaw_lut[i] = (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
    }
}

/* 每秒多少编码字节：µ-law 是 8000，16 kHz PCM 是 32000 */
static size_t audio_play_byte_rate(void)
{
    return (stream_format == AUDIO_PLAY_FMT_ULAW_8K) ? 8000 : 32000;
}

/* 一个输出块（PLAY_CHUNK_SAMPLES 个 16 kHz 采样）需要多少编码字节 */
static size_t audio_play_chunk_in_bytes(void)
{
    return (stream_format == AUDIO_PLAY_FMT_ULAW_8K)
               ? PLAY_CHUNK_SAMPLES / 2                  /* 1 字节 = 1 个 8 kHz 采样 */
               : PLAY_CHUNK_SAMPLES * sizeof(int16_t);
}

static size_t audio_play_available(void)
{
    return play_rb_size - xRingbufferGetCurFreeSize(play_rb);
}

static void audio_play_flush(void)
{
    size_t got;
    void *chunk;
    while ((chunk = xRingbufferReceiveUpTo(play_rb, &got, 0, play_rb_size / 2)) != NULL) {
        vRingbufferReturnItem(play_rb, chunk);
    }
    have_odd_byte = false;
    upsample_prev = 0;
}

static void audio_play_task(void *param)
{
    while (!codec_ready) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    int vol_set = 0;
    if (bsp_extra_codec_volume_set(PLAY_VOLUME, &vol_set) != ESP_OK) {
        ESP_LOGW(TAG, "volume set failed");
    }

    while (1) {
        if (flush_request) {
            flush_request = false;
            audio_play_flush();
            draining = false;
        }

        if (!draining) {
            /* 数据不够就先攒着，除非服务器已经说这段回复发完了 */
            size_t avail = audio_play_available();
            if (avail == 0) {
                if (playing && esp_timer_get_time() - last_play_us > PLAY_TAIL_MS * 1000) {
                    playing = false;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            if (avail < PLAY_PREBUFFER_MS * audio_play_byte_rate() / 1000 && !end_seen) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            draining = true;
            underruns = 0;
            starved = 0;
            played_bytes = 0;
            ESP_LOGI(TAG, "playback start (%u bytes buffered)", (unsigned)avail);
        }

        /* 尽量凑满一个块：第一片等一小会儿，其余立即取，
         * 避免把环形缓冲区里零碎的几十字节各写一次 I2S */
        const size_t want = audio_play_chunk_in_bytes();
        uint8_t *dst = in_buf;
        size_t len = 0;

        if (have_odd_byte) {
            dst[len++] = odd_byte;
            have_odd_byte = false;
        }

        size_t got = 0;
        uint8_t *chunk = (uint8_t *)xRingbufferReceiveUpTo(play_rb, &got,
                                                          pdMS_TO_TICKS(20), want - len);
        while (chunk != NULL) {
            memcpy(dst + len, chunk, got);
            len += got;
            vRingbufferReturnItem(play_rb, chunk);
            if (len >= want) {
                break;
            }
            got = 0;
            chunk = (uint8_t *)xRingbufferReceiveUpTo(play_rb, &got, 0, want - len);
        }

        if (len == 0) {
            if (end_seen) {
                /* 整段回复播完 */
                ESP_LOGI(TAG, "playback done (%u bytes, %" PRIu32 " underruns)",
                         (unsigned)played_bytes, underruns);
                draining = false;
                end_seen = false;
                continue;
            }
            /* 数据还没到：补一段静音喂住 DMA，而不是停下来重新预缓冲——
             * 停下来意味着每次抖动都要再等一个预缓冲，听感上就是断断续续 */
            underruns++;
            if (++starved > PLAY_MAX_STARVED) {
                ESP_LOGW(TAG, "playback starved for %d ms, giving up on this reply",
                         PLAY_MAX_STARVED * PLAY_CHUNK_SAMPLES * 1000 / 16000);
                draining = false;
                end_seen = false;
                continue;
            }
            memset(stereo_buf, 0, sizeof(stereo_buf));
            size_t dropped = 0;
            bsp_extra_i2s_write(stereo_buf, sizeof(stereo_buf), &dropped, portMAX_DELAY);
            last_play_us = esp_timer_get_time();
            continue;
        }

        size_t samples;
        if (stream_format == AUDIO_PLAY_FMT_ULAW_8K) {
            /* µ-law 解码，同时 8 kHz 线性插值升到 16 kHz */
            samples = len * 2;
            for (size_t i = 0; i < len; i++) {
                int16_t s = ulaw_lut[dst[i]];
                mono_buf[i * 2] = (int16_t)(((int32_t)upsample_prev + s) / 2);
                mono_buf[i * 2 + 1] = s;
                upsample_prev = s;
            }
        } else {
            /* 16-bit 采样可能被环形缓冲区从中间截断，留住半个采样 */
            if (len & 1) {
                have_odd_byte = true;
                odd_byte = dst[len - 1];
                len -= 1;
            }
            samples = len / sizeof(int16_t);
            memcpy(mono_buf, dst, len);
        }

        if (samples == 0) {
            continue;
        }
        for (size_t i = 0; i < samples; i++) {
            stereo_buf[i * 2] = mono_buf[i];
            stereo_buf[i * 2 + 1] = mono_buf[i];
        }

        playing = true;
        starved = 0;
        played_bytes += len;

        size_t written = 0;
        esp_err_t ret = bsp_extra_i2s_write(stereo_buf, samples * 2 * sizeof(int16_t),
                                            &written, portMAX_DELAY);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "i2s write failed: %d", ret);
        }
        /* 写完才更新，屏蔽窗口从声音真正播出去之后开始计时 */
        last_play_us = esp_timer_get_time();
    }
}

esp_err_t audio_play_init(void)
{
    ulaw_lut_init();

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    for (size_t i = 0; i < sizeof(PLAY_RINGBUF_SIZES) / sizeof(PLAY_RINGBUF_SIZES[0]); i++) {
        play_rb = xRingbufferCreate(PLAY_RINGBUF_SIZES[i], RINGBUF_TYPE_BYTEBUF);
        if (play_rb != NULL) {
            play_rb_size = PLAY_RINGBUF_SIZES[i];
            break;
        }
    }
    if (play_rb == NULL) {
        ESP_LOGE(TAG, "playback ringbuffer alloc failed (%u bytes internal free)",
                 (unsigned)free_internal);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "playback buffer %u bytes (%u ms PCM / %u ms ulaw), heap free %u",
             (unsigned)play_rb_size,
             (unsigned)(play_rb_size * 1000 / 32000),
             (unsigned)(play_rb_size * 1000 / 8000),
             (unsigned)free_internal);

    /* 比采集任务高一级：放音一旦断流就是可听见的破音 */
    if (xTaskCreate(audio_play_task, "audio_play", 4 * 1024, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void audio_play_codec_ready(void)
{
    codec_ready = true;
}

size_t audio_play_write(const uint8_t *packet, size_t len)
{
    if (play_rb == NULL || len < AUDIO_PLAY_HEADER_LEN) {
        return 0;
    }

    uint8_t flags = packet[0];
    const uint8_t *pcm = packet + AUDIO_PLAY_HEADER_LEN;
    size_t pcm_len = len - AUDIO_PLAY_HEADER_LEN;

    if (flags & AUDIO_PLAY_FLAG_START) {
        /* 上一段回复可能被打断，残留数据不再播放 */
        flush_request = true;
        end_seen = false;
        /* 格式只在段边界变化：缓冲区里始终只有一种格式的数据 */
        stream_format = packet[1];
    }
    if (flags & AUDIO_PLAY_FLAG_END) {
        /* 不足预缓冲量的短回复也要放出来 */
        end_seen = true;
    }

    if (pcm_len == 0) {
        return 0;
    }

    /* 不阻塞 BLE host 任务：缓冲区满时丢弃本包 */
    if (xRingbufferSend(play_rb, pcm, pcm_len, 0) != pdTRUE) {
        ESP_LOGW(TAG, "playback buffer full, dropped %u bytes", (unsigned)pcm_len);
        return 0;
    }

    playing = true;
    last_play_us = esp_timer_get_time();
    return pcm_len;
}

void audio_play_stop(void)
{
    /* 真正的丢弃在播放任务里做，这里只置位，避免和它抢环形缓冲区 */
    flush_request = true;
    end_seen = false;
    playing = false;
}

bool audio_play_is_active(void)
{
    if (!playing) {
        return false;
    }
    return esp_timer_get_time() - last_play_us <= PLAY_TAIL_MS * 1000;
}
