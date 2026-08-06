#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* 下行播放包头：flags(1) + format(1)，其后为音频数据 */
#define AUDIO_PLAY_HEADER_LEN       2
#define AUDIO_PLAY_FLAG_START       0x01   /* 新一段回复的开头，丢弃上一段残留 */
#define AUDIO_PLAY_FLAG_END         0x02   /* 该包是回复的最后一包 */

/* 音频格式。µ-law 只要 8 kB/s，是 16 kHz PCM 的四分之一，
 * 同样大小的缓冲区因此能存下四倍时长的回复 */
#define AUDIO_PLAY_FMT_PCM16_16K    0
#define AUDIO_PLAY_FMT_ULAW_8K      1

/**
 * @brief 创建播放缓冲区与播放任务。可在 codec 初始化之前调用。
 */
esp_err_t audio_play_init(void);

/**
 * @brief 通知播放任务 codec 已就绪，可以开始写 I2S。
 */
void audio_play_codec_ready(void);

/**
 * @brief 将服务器下发的一包 PCM 放入播放队列。
 *
 * 由 NimBLE host 任务调用，不阻塞：缓冲区满时丢弃。
 *
 * @return 入队的 PCM 字节数（丢弃时为 0）。
 */
size_t audio_play_write(const uint8_t *packet, size_t len);

/**
 * @brief 立刻停止放音并丢弃未播完的回复。
 *
 * 用户按下屏幕要说话时调用：抢话比把上一段回复播完更重要。
 */
void audio_play_stop(void);

/**
 * @brief 是否正在放音（含放音结束后的一小段回声拖尾）。
 *
 * 采集任务据此屏蔽麦克风，避免把喇叭放出来的回复又当成用户说话。
 */
bool audio_play_is_active(void);
