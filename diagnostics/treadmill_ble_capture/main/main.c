#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_err.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "esp_gatt_defs.h"
#include "esp_gattc_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/gpio.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "ble_capture";

#define APP_ID                  0
#define TARGET_NAME             "I_TL"
#define POLL_INTERVAL_MS        200
#define NOTIFY_DATA_MAX         512
#define NOTIFY_QUEUE_LENGTH     24
#define POLL_INTERVAL_US        ((int64_t)POLL_INTERVAL_MS * 1000)

static const uint8_t SVC_UUID[16] = {
    0x23, 0xd1, 0xbc, 0xea, 0x5f, 0x78, 0x23, 0x15,
    0xde, 0xef, 0x12, 0x14, 0x33, 0x15, 0x00, 0x00
};
static const uint8_t WRITE_UUID[16] = {
    0x23, 0xd1, 0xbc, 0xea, 0x5f, 0x78, 0x23, 0x15,
    0xde, 0xef, 0x12, 0x14, 0x34, 0x15, 0x00, 0x00
};
static const uint8_t NOTIFY_UUID[16] = {
    0x23, 0xd1, 0xbc, 0xea, 0x5f, 0x78, 0x23, 0x15,
    0xde, 0xef, 0x12, 0x14, 0x35, 0x15, 0x00, 0x00
};

static const uint8_t INIT_FRAMES[][20] = {
    {0xFE,0x02,0x08,0x02},
    {0xFF,0x08,0x02,0x04,0x02,0x04,0x02,0x04,0x81,0x87,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0xFE,0x02,0x08,0x02},
    {0xFF,0x08,0x02,0x04,0x02,0x04,0x04,0x04,0x80,0x88,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0xFE,0x02,0x08,0x02},
    {0xFF,0x08,0x02,0x04,0x02,0x04,0x04,0x04,0x88,0x90,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0xFE,0x02,0x0A,0x02},
    {0xFF,0x0A,0x02,0x04,0x02,0x06,0x02,0x06,0x82,0x00,0x00,0x8A,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0xFE,0x02,0x0A,0x02},
    {0xFF,0x0A,0x02,0x04,0x02,0x06,0x02,0x06,0x84,0x00,0x00,0x8C,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0xFE,0x02,0x08,0x02},
    {0xFF,0x08,0x02,0x04,0x02,0x04,0x02,0x04,0x95,0x9B,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0xFE,0x02,0x2C,0x04},
    {0x00,0x12,0x02,0x04,0x02,0x28,0x04,0x28,0x90,0x04,0x00,0x61,0xD8,0x5D,0xD0,0x51,0xD0,0x55,0xE8,0x61},
    {0x01,0x12,0xF8,0x8D,0x00,0x91,0x20,0xD5,0x48,0xE1,0x98,0x3D,0xD0,0x71,0x10,0xB5,0x48,0xE1,0xB8,0x4D},
    {0xFF,0x08,0xE0,0xB1,0x40,0x80,0x02,0x00,0x00,0x75,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
};
static const uint8_t INIT_LENS[] = {
    4, 20, 4, 20, 4, 20, 4, 20, 4, 20, 4, 20, 4, 20, 20, 20,
};
#define INIT_FRAME_COUNT (sizeof(INIT_LENS) / sizeof(INIT_LENS[0]))

static const uint8_t POLL_FRAME1[] = {0xFE, 0x02, 0x14, 0x03};
static const uint8_t POLL_FRAME2[] = {
    0x00,0x12,0x02,0x04,0x02,0x10,0x04,0x10,0x02,0x00,
    0x0A,0x13,0x94,0x33,0x00,0x10,0x00,0x00,0x00,0x00,
};
static const uint8_t POLL_FRAME3[] = {
    0xFF,0x02,0x18,0xF2,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
};

typedef struct {
    int64_t timestamp_us;
    uint16_t original_len;
    uint16_t captured_len;
    uint8_t data[NOTIFY_DATA_MAX];
} notification_t;

static esp_gatt_if_t g_gattc_if = ESP_GATT_IF_NONE;
static esp_bd_addr_t g_peer_addr;
static uint16_t g_conn_id;
static uint16_t g_service_start;
static uint16_t g_service_end;
static uint16_t g_write_handle;
static uint16_t g_notify_handle;
static bool g_ready;
static QueueHandle_t g_notify_queue;
static esp_timer_handle_t g_poll_timer;

static bool uuid128_matches(const esp_bt_uuid_t *uuid, const uint8_t *target)
{
    return uuid->len == ESP_UUID_LEN_128 &&
           memcmp(uuid->uuid.uuid128, target, 16) == 0;
}

static void log_bytes(const char *label, const uint8_t *data, uint16_t length)
{
    char line[NOTIFY_DATA_MAX * 3 + 96];
    size_t line_len = (size_t)snprintf(line, sizeof(line), "%s:", label);
    if (line_len >= sizeof(line)) {
        ESP_LOGE(TAG, "Capture log prefix exceeded its buffer");
        return;
    }

    for (uint16_t i = 0; i < length && line_len + 4 <= sizeof(line); i++) {
        int written = snprintf(line + line_len, sizeof(line) - line_len,
                               " %02X", data[i]);
        if (written < 0 || (size_t)written >= sizeof(line) - line_len) {
            break;
        }
        line_len += (size_t)written;
    }
    line[line_len] = '\0';
    ESP_LOGI(TAG, "%s", line);
}

static esp_err_t write_known_frame(const uint8_t *data, uint16_t length)
{
    if (!g_ready || g_write_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    return esp_ble_gattc_write_char(g_gattc_if, g_conn_id, g_write_handle,
                                    length, (uint8_t *)data,
                                    ESP_GATT_WRITE_TYPE_NO_RSP,
                                    ESP_GATT_AUTH_REQ_NONE);
}

static void poll_timer_callback(void *arg)
{
    (void)arg;
    if (!g_ready) {
        return;
    }

    const esp_err_t results[] = {
        write_known_frame(POLL_FRAME1, sizeof(POLL_FRAME1)),
        write_known_frame(POLL_FRAME2, sizeof(POLL_FRAME2)),
        write_known_frame(POLL_FRAME3, sizeof(POLL_FRAME3)),
    };
    for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
        if (results[i] != ESP_OK) {
            ESP_LOGE(TAG, "Poll write %u failed: %s",
                     (unsigned)i + 1, esp_err_to_name(results[i]));
        }
    }
}

static void init_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Starting known read/init handshake (%u frames)",
             (unsigned)INIT_FRAME_COUNT);

    for (size_t i = 0; i < INIT_FRAME_COUNT; i++) {
        esp_err_t err = write_known_frame(INIT_FRAMES[i], INIT_LENS[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Init write %u failed: %s",
                     (unsigned)i + 1, esp_err_to_name(err));
            g_ready = false;
            esp_ble_gattc_close(g_gattc_if, g_conn_id);
            vTaskDelete(NULL);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
        if (!g_ready) {
            ESP_LOGW(TAG, "Init sequence stopped after disconnect");
            vTaskDelete(NULL);
            return;
        }
    }

    ESP_LOGI(TAG, "Init sequence complete; polling every %d ms",
             POLL_INTERVAL_MS);
    esp_err_t err = esp_timer_start_periodic(g_poll_timer, POLL_INTERVAL_US);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not start poll timer: %s", esp_err_to_name(err));
        g_ready = false;
        esp_ble_gattc_close(g_gattc_if, g_conn_id);
    }
    vTaskDelete(NULL);
}

static void notification_logger_task(void *arg)
{
    (void)arg;
    notification_t item;
    char label[96];

    for (;;) {
        if (xQueueReceive(g_notify_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        snprintf(label, sizeof(label),
                 "NOTIFY +%" PRId64 " us len=%u%s",
                 item.timestamp_us,
                 (unsigned)item.original_len,
                 item.original_len > item.captured_len ? " (truncated)" : "");
        log_bytes(label, item.data, item.captured_len);
    }
}

static bool configure_internal_antenna(void)
{
    const gpio_config_t switch_enable_config = {
        .pin_bit_mask = 1ULL << GPIO_NUM_3,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&switch_enable_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not configure RF switch enable GPIO: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = gpio_set_level(GPIO_NUM_3, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not enable RF switch: %s", esp_err_to_name(err));
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    const gpio_config_t antenna_select_config = {
        .pin_bit_mask = 1ULL << GPIO_NUM_14,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&antenna_select_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not configure antenna select GPIO: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = gpio_set_level(GPIO_NUM_14, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not select internal antenna: %s",
                 esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "XIAO ESP32-C6 RF switch enabled; internal antenna selected");
    return true;
}

static void start_scan(void)
{
    esp_err_t err = esp_ble_gap_start_scanning(0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not start scan: %s", esp_err_to_name(err));
    }
}

static void gap_callback(esp_gap_ble_cb_event_t event,
                         esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        start_scan();
        break;

    case ESP_GAP_BLE_SCAN_START_COMPLETE_EVT:
        if (param->scan_start_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Scanning for treadmill named %s", TARGET_NAME);
        } else {
            ESP_LOGE(TAG, "Scan start failed: %d",
                     param->scan_start_cmpl.status);
        }
        break;

    case ESP_GAP_BLE_SCAN_RESULT_EVT: {
        if (param->scan_rst.search_evt != ESP_GAP_SEARCH_INQ_RES_EVT) {
            break;
        }

        uint8_t name_len = 0;
        uint8_t *name = esp_ble_resolve_adv_data(param->scan_rst.ble_adv,
                                                 ESP_BLE_AD_TYPE_NAME_CMPL,
                                                 &name_len);
        if (name == NULL) {
            name = esp_ble_resolve_adv_data(param->scan_rst.ble_adv,
                                            ESP_BLE_AD_TYPE_NAME_SHORT,
                                            &name_len);
        }
        if (name == NULL || name_len != strlen(TARGET_NAME) ||
            memcmp(name, TARGET_NAME, name_len) != 0) {
            break;
        }

        ESP_LOGI(TAG, "Found %s RSSI=%d; connecting",
                 TARGET_NAME, param->scan_rst.rssi);
        memcpy(g_peer_addr, param->scan_rst.bda, sizeof(g_peer_addr));
        esp_ble_gap_stop_scanning();
        esp_err_t err = esp_ble_gattc_open(g_gattc_if, param->scan_rst.bda,
                                           param->scan_rst.ble_addr_type, true);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Connect request failed: %s", esp_err_to_name(err));
            start_scan();
        }
        break;
    }

    case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT:
        break;

    default:
        break;
    }
}

static void gattc_callback(esp_gattc_cb_event_t event,
                           esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTC_REG_EVT: {
        if (param->reg.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "GATTC app registration failed: %d",
                     param->reg.status);
            break;
        }
        g_gattc_if = gattc_if;
        esp_ble_scan_params_t scan_params = {
            .scan_type = BLE_SCAN_TYPE_ACTIVE,
            .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
            .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
            .scan_interval = 0x80,
            .scan_window = 0x40,
        };
        esp_err_t err = esp_ble_gap_set_scan_params(&scan_params);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Could not configure scan: %s", esp_err_to_name(err));
        }
        break;
    }

    case ESP_GATTC_OPEN_EVT:
        if (param->open.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Connection failed: %d", param->open.status);
            start_scan();
            break;
        }
        g_conn_id = param->open.conn_id;
        ESP_LOGI(TAG, "Connected; discovering the iFit service");
        if (esp_ble_gattc_search_service(gattc_if, g_conn_id, NULL) != ESP_OK) {
            ESP_LOGE(TAG, "Could not start service discovery");
            esp_ble_gattc_close(gattc_if, g_conn_id);
        }
        break;

    case ESP_GATTC_SEARCH_RES_EVT:
        if (uuid128_matches(&param->search_res.srvc_id.uuid, SVC_UUID)) {
            g_service_start = param->search_res.start_handle;
            g_service_end = param->search_res.end_handle;
            ESP_LOGI(TAG, "iFit service handles 0x%04x-0x%04x",
                     g_service_start, g_service_end);
        }
        break;

    case ESP_GATTC_SEARCH_CMPL_EVT: {
        if (param->search_cmpl.status != ESP_GATT_OK || g_service_start == 0) {
            ESP_LOGE(TAG, "iFit service discovery failed (status=%d)",
                     param->search_cmpl.status);
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }

        uint16_t count = 0;
        esp_gatt_status_t status = esp_ble_gattc_get_attr_count(
            gattc_if, g_conn_id, ESP_GATT_DB_CHARACTERISTIC,
            g_service_start, g_service_end, 0, &count);
        if (status != ESP_GATT_OK || count == 0) {
            ESP_LOGE(TAG, "No iFit characteristics found (status=%d)", status);
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }

        esp_gattc_char_elem_t *chars = calloc(count, sizeof(*chars));
        if (chars == NULL) {
            ESP_LOGE(TAG, "Out of memory reading iFit characteristics");
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }
        status = esp_ble_gattc_get_all_char(gattc_if, g_conn_id,
                                             g_service_start, g_service_end,
                                             chars, &count, 0);
        if (status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Could not read iFit characteristics (status=%d)",
                     status);
            free(chars);
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }

        for (uint16_t i = 0; i < count; i++) {
            if (uuid128_matches(&chars[i].uuid, WRITE_UUID)) {
                g_write_handle = chars[i].char_handle;
            } else if (uuid128_matches(&chars[i].uuid, NOTIFY_UUID)) {
                g_notify_handle = chars[i].char_handle;
            }
        }
        free(chars);

        if (g_write_handle == 0 || g_notify_handle == 0) {
            ESP_LOGE(TAG, "Required iFit write/notify characteristic missing");
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }
        ESP_LOGI(TAG, "Write handle=0x%04x notify handle=0x%04x",
                 g_write_handle, g_notify_handle);
        esp_err_t err = esp_ble_gattc_register_for_notify(
            gattc_if, g_peer_addr, g_notify_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Could not register notifications: %s",
                     esp_err_to_name(err));
            esp_ble_gattc_close(gattc_if, g_conn_id);
        }
        break;
    }

    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        if (param->reg_for_notify.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Notification registration failed: %d",
                     param->reg_for_notify.status);
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }

        uint16_t count = 0;
        esp_gatt_status_t status = esp_ble_gattc_get_attr_count(
            gattc_if, g_conn_id, ESP_GATT_DB_DESCRIPTOR,
            g_service_start, g_service_end, g_notify_handle, &count);
        if (status != ESP_GATT_OK || count == 0) {
            ESP_LOGE(TAG, "CCCD descriptor not found (status=%d)", status);
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }

        esp_gattc_descr_elem_t *descs = calloc(count, sizeof(*descs));
        if (descs == NULL) {
            ESP_LOGE(TAG, "Out of memory reading notify descriptors");
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }
        status = esp_ble_gattc_get_all_descr(gattc_if, g_conn_id,
                                              g_notify_handle, descs,
                                              &count, 0);
        uint16_t cccd_handle = 0;
        if (status == ESP_GATT_OK) {
            for (uint16_t i = 0; i < count; i++) {
                if (descs[i].uuid.len == ESP_UUID_LEN_16 &&
                    descs[i].uuid.uuid.uuid16 == 0x2902) {
                    cccd_handle = descs[i].handle;
                    break;
                }
            }
        }
        free(descs);

        if (cccd_handle == 0) {
            ESP_LOGE(TAG, "Could not find the notification CCCD");
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }

        uint16_t enable_notifications = 0x0001;
        ESP_LOGI(TAG, "Enabling notifications via CCCD 0x%04x", cccd_handle);
        esp_err_t err = esp_ble_gattc_write_char_descr(
            gattc_if, g_conn_id, cccd_handle, sizeof(enable_notifications),
            (uint8_t *)&enable_notifications, ESP_GATT_WRITE_TYPE_RSP,
            ESP_GATT_AUTH_REQ_NONE);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "CCCD write request failed: %s", esp_err_to_name(err));
            esp_ble_gattc_close(gattc_if, g_conn_id);
        }
        break;
    }

    case ESP_GATTC_WRITE_DESCR_EVT:
        if (param->write.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "CCCD write failed: %d", param->write.status);
            esp_ble_gattc_close(gattc_if, g_conn_id);
            break;
        }
        ESP_LOGI(TAG, "Subscribed; starting the known init sequence");
        g_ready = true;
        if (xTaskCreate(init_task, "capture_init", 3072, NULL, 5, NULL) != pdPASS) {
            ESP_LOGE(TAG, "Could not create init task");
            g_ready = false;
            esp_ble_gattc_close(gattc_if, g_conn_id);
        }
        break;

    case ESP_GATTC_NOTIFY_EVT: {
        notification_t item = {
            .timestamp_us = esp_timer_get_time(),
            .original_len = param->notify.value_len,
            .captured_len = param->notify.value_len > NOTIFY_DATA_MAX
                                ? NOTIFY_DATA_MAX
                                : param->notify.value_len,
        };
        if (item.captured_len > 0) {
            memcpy(item.data, param->notify.value, item.captured_len);
        }
        if (xQueueSend(g_notify_queue, &item, 0) != pdTRUE) {
            ESP_LOGW(TAG, "Capture queue full; notification dropped (len=%u)",
                     (unsigned)param->notify.value_len);
        }
        break;
    }

    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGW(TAG, "Disconnected (reason=0x%x); restarting scan",
                 param->disconnect.reason);
        if (g_poll_timer != NULL) {
            esp_timer_stop(g_poll_timer);
        }
        g_ready = false;
        g_service_start = 0;
        g_service_end = 0;
        g_write_handle = 0;
        g_notify_handle = 0;
        start_scan();
        break;

    default:
        break;
    }
}

static bool initialize_bluetooth(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed (%s); no automatic erase was attempted",
                 esp_err_to_name(err));
        return false;
    }

    err = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not release Classic BT memory: %s",
                 esp_err_to_name(err));
    }

    esp_bt_controller_config_t controller_config =
        BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    err = esp_bt_controller_init(&controller_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth controller init failed: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth controller enable failed: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = esp_bluedroid_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bluedroid init failed: %s", esp_err_to_name(err));
        return false;
    }
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bluedroid enable failed: %s", esp_err_to_name(err));
        return false;
    }
    err = esp_ble_gatt_set_local_mtu(247);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not set local GATT MTU: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_ble_gattc_register_callback(gattc_callback);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not register GATTC callback: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = esp_ble_gap_register_callback(gap_callback);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not register GAP callback: %s",
                 esp_err_to_name(err));
        return false;
    }
    err = esp_ble_gattc_app_register(APP_ID);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not register GATTC app: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

void app_main(void)
{
    ESP_LOGI(TAG, "Standalone iFit BLE notification capture");
    ESP_LOGI(TAG, "Only known init and polling frames are sent; no belt controls");

    g_notify_queue = xQueueCreate(NOTIFY_QUEUE_LENGTH, sizeof(notification_t));
    if (g_notify_queue == NULL) {
        ESP_LOGE(TAG, "Could not create notification capture queue");
        return;
    }
    if (xTaskCreate(notification_logger_task, "capture_log", 6144, NULL, 5,
                    NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create notification logger task");
        return;
    }

    if (!configure_internal_antenna()) {
        ESP_LOGE(TAG, "RF path setup failed; capture not started");
        return;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = poll_timer_callback,
        .name = "treadmill_poll",
    };
    esp_err_t err = esp_timer_create(&timer_args, &g_poll_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not create poll timer: %s", esp_err_to_name(err));
        return;
    }

    if (!initialize_bluetooth()) {
        ESP_LOGE(TAG, "Bluetooth setup failed; capture not started");
    }
}
