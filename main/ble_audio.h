#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/**
 * @brief 初始化 BLE GATT 音频服务并开始广播。
 */
esp_err_t ble_audio_init(void);

/**
 * @brief 是否有客户端已订阅音频通知。
 */
bool ble_audio_is_streaming(void);

/**
 * @brief 将 PCM 数据放入发送队列。未订阅时直接丢弃。
 *
 * 只在按住屏幕时调用，松手即为一句话的结束。
 *
 * @return 实际入队的字节数（缓冲区满时返回 0）。
 */
size_t ble_audio_send(const void *data, size_t len);

/**
 * @brief 标记本次按住说话结束。
 *
 * 队列里剩余的音频发完之后，会补发一个只有包头的通知，
 * flags 置 NOTIFY_FLAG_TALK_END，服务器据此立刻开始转写，
 * 不必再靠“静默多久算说完”来猜。
 */
void ble_audio_mark_talk_end(void);
