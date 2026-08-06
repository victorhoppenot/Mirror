#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "ble_audio.h"
#include "audio_play.h"

#define TAG "ble_audio"

#define DEVICE_NAME         "MirrorMic"
#define RINGBUF_SIZE        (16 * 1024)
/* 通知包头：seq(4) + flags(1) + 保留(1)，保持 PCM 数据 2 字节对齐 */
#define NOTIFY_HEADER_LEN   6
/* 只有包头、没有 PCM 的一个包，表示松手了，这句话到此为止 */
#define NOTIFY_FLAG_TALK_END        0x01

/* 服务  6e400001-c3a9-4f2e-9b11-000000000001
 * 上行  6e400002-c3a9-4f2e-9b11-000000000001 (notify) 麦克风 PCM
 * 下行  6e400003-c3a9-4f2e-9b11-000000000001 (write)  待播放的回复 PCM */
static const ble_uuid128_t svc_uuid =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x9b,
                     0x2e, 0x4f, 0xa9, 0xc3, 0x01, 0x00, 0x40, 0x6e);
static const ble_uuid128_t audio_chr_uuid =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x9b,
                     0x2e, 0x4f, 0xa9, 0xc3, 0x02, 0x00, 0x40, 0x6e);
static const ble_uuid128_t play_chr_uuid =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x9b,
                     0x2e, 0x4f, 0xa9, 0xc3, 0x03, 0x00, 0x40, 0x6e);

static uint16_t audio_chr_handle;
static uint16_t play_chr_handle;
static uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool notify_enabled;
static uint8_t own_addr_type;
static RingbufHandle_t audio_rb;
static uint32_t tx_seq;
/* 松手后置位；等队列排空再发结束标记，保证它排在最后一包音频之后 */
static volatile bool talk_end_pending;

static void ble_audio_advertise(void);

static int audio_chr_access(uint16_t conn, uint16_t attr,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    /* notify-only，不支持读写 */
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

static int play_chr_access(uint16_t conn, uint16_t attr,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_READ_NOT_PERMITTED;
    }

    uint8_t buf[BLE_ATT_ATTR_MAX_LEN > 512 ? 512 : BLE_ATT_ATTR_MAX_LEN];
    uint16_t len = 0;
    int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &len);
    if (rc != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    audio_play_write(buf, len);
    return 0;
}

static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &audio_chr_uuid.u,
                .access_cb = audio_chr_access,
                .val_handle = &audio_chr_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &play_chr_uuid.u,
                .access_cb = play_chr_access,
                .val_handle = &play_chr_handle,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ------------------ GAP ------------------ */
static int ble_audio_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "connected, handle=%d", conn_handle);
            /* 音频码率较高：优先 2M PHY，并请求较短的连接间隔 */
            ble_gap_set_prefered_le_phy(conn_handle, BLE_GAP_LE_PHY_2M_MASK,
                                        BLE_GAP_LE_PHY_2M_MASK, 0);
            struct ble_gap_upd_params params = {
                .itvl_min = 6,      /* 7.5 ms */
                .itvl_max = 12,     /* 15 ms */
                .latency = 0,
                .supervision_timeout = 400,
            };
            ble_gap_update_params(conn_handle, &params);
        } else {
            ESP_LOGW(TAG, "connect failed, status=%d", event->connect.status);
            ble_audio_advertise();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason=%d", event->disconnect.reason);
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        notify_enabled = false;
        ble_audio_advertise();
        break;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == audio_chr_handle) {
            notify_enabled = event->subscribe.cur_notify;
            tx_seq = 0;
            talk_end_pending = false;
            ESP_LOGI(TAG, "audio notify %s", notify_enabled ? "enabled" : "disabled");
        }
        break;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu = %d", event->mtu.value);
        break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_audio_advertise();
        break;

    default:
        break;
    }

    return 0;
}

static void ble_audio_advertise(void)
{
    struct ble_hs_adv_fields fields;
    struct ble_gap_adv_params adv_params;
    int rc;

    memset(&fields, 0, sizeof fields);
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)DEVICE_NAME;
    fields.name_len = strlen(DEVICE_NAME);
    fields.name_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_set_fields failed: %d", rc);
        return;
    }

    memset(&adv_params, 0, sizeof adv_params);
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, ble_audio_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "advertising as \"%s\"", DEVICE_NAME);
    }
}

static void ble_audio_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer_auto failed: %d", rc);
        return;
    }
    ble_audio_advertise();
}

static void ble_audio_on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason=%d", reason);
    conn_handle = BLE_HS_CONN_HANDLE_NONE;
    notify_enabled = false;
}

static void ble_audio_host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ------------------ 发送任务 ------------------ */
static void ble_audio_tx_task(void *param)
{
    uint8_t packet[BLE_ATT_ATTR_MAX_LEN > 512 ? 512 : BLE_ATT_ATTR_MAX_LEN];

    while (1) {
        if (!ble_audio_is_streaming()) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        uint16_t mtu = ble_att_mtu(conn_handle);
        if (mtu < 23) {
            mtu = 23;
        }
        size_t payload_max = mtu - 3 - NOTIFY_HEADER_LEN;
        if (payload_max > sizeof(packet) - NOTIFY_HEADER_LEN) {
            payload_max = sizeof(packet) - NOTIFY_HEADER_LEN;
        }
        payload_max &= ~1U;   /* 保持 16-bit 采样对齐 */

        size_t got = 0;
        uint8_t *chunk = xRingbufferReceiveUpTo(audio_rb, &got, pdMS_TO_TICKS(100), payload_max);
        if (chunk == NULL) {
            /* 队列排空了，此时补发结束标记才不会插到音频前面 */
            if (talk_end_pending) {
                uint8_t tail[NOTIFY_HEADER_LEN];
                memcpy(tail, &tx_seq, sizeof(tx_seq));
                tail[4] = NOTIFY_FLAG_TALK_END;
                tail[5] = 0;
                struct os_mbuf *om = ble_hs_mbuf_from_flat(tail, sizeof(tail));
                if (om != NULL &&
                    ble_gatts_notify_custom(conn_handle, audio_chr_handle, om) == 0) {
                    tx_seq++;
                    talk_end_pending = false;
                }
            }
            continue;
        }

        memcpy(packet, &tx_seq, sizeof(tx_seq));
        packet[4] = 0;
        packet[5] = 0;
        memcpy(packet + NOTIFY_HEADER_LEN, chunk, got);
        vRingbufferReturnItem(audio_rb, chunk);

        struct os_mbuf *om = ble_hs_mbuf_from_flat(packet, got + NOTIFY_HEADER_LEN);
        if (om == NULL) {
            /* mbuf 池耗尽，等待协议栈排空 */
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        int rc = ble_gatts_notify_custom(conn_handle, audio_chr_handle, om);
        if (rc != 0) {
            ESP_LOGD(TAG, "notify failed: %d", rc);
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        tx_seq++;
    }
}

/* ------------------ 公共接口 ------------------ */
bool ble_audio_is_streaming(void)
{
    return notify_enabled && conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

size_t ble_audio_send(const void *data, size_t len)
{
    if (audio_rb == NULL || !ble_audio_is_streaming()) {
        return 0;
    }
    /* 不阻塞采集任务：缓冲区满时丢弃本次数据 */
    if (xRingbufferSend(audio_rb, data, len, 0) != pdTRUE) {
        return 0;
    }
    return len;
}

void ble_audio_mark_talk_end(void)
{
    if (ble_audio_is_streaming()) {
        talk_end_pending = true;
    }
}

esp_err_t ble_audio_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    audio_rb = xRingbufferCreate(RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (audio_rb == NULL) {
        ESP_LOGE(TAG, "ringbuffer alloc failed");
        return ESP_ERR_NO_MEM;
    }

    err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %d", err);
        return err;
    }

    ble_hs_cfg.sync_cb = ble_audio_on_sync;
    ble_hs_cfg.reset_cb = ble_audio_on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(gatt_svcs);
    if (rc != 0) {
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(gatt_svcs);
    if (rc != 0) {
        return ESP_FAIL;
    }

    rc = ble_svc_gap_device_name_set(DEVICE_NAME);
    if (rc != 0) {
        return ESP_FAIL;
    }

    ble_att_set_preferred_mtu(512);

    nimble_port_freertos_init(ble_audio_host_task);
    xTaskCreate(ble_audio_tx_task, "ble_audio_tx", 4 * 1024, NULL, 6, NULL);

    return ESP_OK;
}
