/**
 * @file wifi_manager.c
 * @brief WiFi station manager for RUN mode.
 *
 * STA connect with retry + exponential backoff. On IP_EVENT_STA_GOT_IP the
 * mDNS responder is started with hostname "esp_treadmill". Applies
 * CONFIG_TX_POWER_QDBM after esp_wifi_start().
 *
 * Ported from cpapdash-push-c3/mule/main/wifi_manager.c.
 */

#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "mdns.h"
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "wifi_manager.h"

static const char *TAG = "wifi";

#define WIFI_MAXIMUM_RETRY 5

// Event group for WiFi events
static EventGroupHandle_t wifi_event_group = NULL;
static const int WIFI_CONNECTED_BIT = BIT0;

// Connection state
static wifi_status_t wifi_status = WIFI_STATUS_DISCONNECTED;
static int retry_count = 0;
static bool wifi_initialized = false;
static bool disconnect_requested = false;

// Exponential backoff reconnect timer
static esp_timer_handle_t reconnect_timer = NULL;
static uint32_t backoff_ms = 1000;
#define BACKOFF_MAX_MS 300000

static void configure_wifi_antenna(void)
{
#if CONFIG_IDF_TARGET_ESP32C6
    const gpio_config_t switch_enable_config = {
        .pin_bit_mask = 1ULL << GPIO_NUM_3,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&switch_enable_config));
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_3, 0));
    vTaskDelay(pdMS_TO_TICKS(100));

    const gpio_config_t antenna_select_config = {
        .pin_bit_mask = 1ULL << GPIO_NUM_14,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&antenna_select_config));
#if CONFIG_XIAO_C6_WIFI_ANTENNA_EXTERNAL
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_14, 1));
    ESP_LOGI(TAG, "XIAO ESP32-C6 RF path: external U.FL antenna");
#else
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_14, 0));
    ESP_LOGI(TAG, "XIAO ESP32-C6 RF path: internal ceramic antenna");
#endif
#endif
}

static void schedule_reconnect(void)
{
    if (reconnect_timer == NULL || disconnect_requested ||
        esp_timer_is_active(reconnect_timer)) {
        return;
    }

    uint32_t delay_ms = backoff_ms;
    backoff_ms = backoff_ms >= BACKOFF_MAX_MS / 2
                     ? BACKOFF_MAX_MS
                     : backoff_ms * 2;

    ESP_LOGW(TAG, "Scheduling WiFi reconnect in %" PRIu32 "ms", delay_ms);
    esp_err_t ret = esp_timer_start_once(reconnect_timer,
                                         (uint64_t)delay_ms * 1000);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to schedule WiFi reconnect: %s",
                 esp_err_to_name(ret));
    }
}

static void reconnect_timer_cb(void *arg) {
    (void)arg;
    if (!wifi_initialized || disconnect_requested) {
        return;
    }

    ESP_LOGI(TAG, "Backoff WiFi reconnect attempt");
    retry_count = 0;
    wifi_status = WIFI_STATUS_CONNECTING;
    esp_err_t ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "WiFi reconnect request failed: %s", esp_err_to_name(ret));
        schedule_reconnect();
    }
}

/**
 * @brief WiFi event handler
 */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "WiFi started, connecting...");
        wifi_status = WIFI_STATUS_CONNECTING;
        esp_err_t ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Initial WiFi connect request failed: %s",
                     esp_err_to_name(ret));
            schedule_reconnect();
        }

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = (wifi_event_sta_disconnected_t *)event_data;
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        if (disconnect_requested) {
            wifi_status = WIFI_STATUS_DISCONNECTED;
            return;
        }

        ESP_LOGW(TAG,
                 "WiFi disconnected (reason=%d, RSSI=%d dBm, BSSID=%02X:%02X:%02X:%02X:%02X:%02X)",
                 (int)event->reason, (int)event->rssi,
                 event->bssid[0], event->bssid[1], event->bssid[2],
                 event->bssid[3], event->bssid[4], event->bssid[5]);
        wifi_status = WIFI_STATUS_CONNECTING;
        if (retry_count < WIFI_MAXIMUM_RETRY) {
            retry_count++;
            ESP_LOGI(TAG, "Retrying WiFi connection (%d/%d)",
                     retry_count, WIFI_MAXIMUM_RETRY);
            esp_err_t ret = esp_wifi_connect();
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "WiFi connect request failed: %s",
                         esp_err_to_name(ret));
                schedule_reconnect();
            }
        } else {
            retry_count = 0;
            schedule_reconnect();
        }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "WiFi connected! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        retry_count = 0;
        backoff_ms = 1000;
        if (reconnect_timer != NULL && esp_timer_is_active(reconnect_timer)) {
            esp_timer_stop(reconnect_timer);
        }
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            ESP_LOGI(TAG,
                     "Connected AP BSSID=%02X:%02X:%02X:%02X:%02X:%02X channel=%u RSSI=%d dBm auth=%d",
                     ap_info.bssid[0], ap_info.bssid[1], ap_info.bssid[2],
                     ap_info.bssid[3], ap_info.bssid[4], ap_info.bssid[5],
                     (unsigned)ap_info.primary, (int)ap_info.rssi,
                     (int)ap_info.authmode);
        }
        mdns_init();
        mdns_hostname_set("esp_treadmill");
        ESP_LOGI(TAG, "mDNS hostname: esp_treadmill.local");
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
        wifi_status = WIFI_STATUS_CONNECTED;
    }
}

/**
 * @brief Initialize WiFi manager
 */
esp_err_t wifi_manager_init(void) {
    if (wifi_initialized) {
        ESP_LOGW(TAG, "WiFi manager already initialized");
        return ESP_OK;
    }

    configure_wifi_antenna();

    // Initialize NVS (required for WiFi)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition was truncated, erasing...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NVS: %s", esp_err_to_name(ret));
        return ret;
    }

    // Initialize TCP/IP stack
    ESP_ERROR_CHECK(esp_netif_init());

    // Create default event loop
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // Create WiFi station interface
    esp_netif_create_default_wifi_sta();

    // Initialize WiFi with default config
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ret = esp_wifi_init(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize WiFi: %s", esp_err_to_name(ret));
        return ret;
    }

    // Create event group
    wifi_event_group = xEventGroupCreate();
    if (wifi_event_group == NULL) {
        ESP_LOGE(TAG, "Failed to create event group");
        return ESP_ERR_NO_MEM;
    }

    // Register event handlers
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               &wifi_event_handler, NULL));

    // Set WiFi mode to station
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconnect",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &reconnect_timer));

    wifi_initialized = true;
    wifi_status = WIFI_STATUS_DISCONNECTED;
    disconnect_requested = false;
    ESP_LOGI(TAG, "WiFi manager initialized");

    return ESP_OK;
}

/**
 * @brief Connect to WiFi network
 */
esp_err_t wifi_manager_connect(const char *ssid, const char *password, uint32_t timeout_ms) {
    if (!wifi_initialized) {
        ESP_LOGE(TAG, "WiFi manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (ssid == NULL) {
        ESP_LOGE(TAG, "NULL SSID");
        return ESP_ERR_INVALID_ARG;
    }

    // Configure WiFi connection
    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (password != NULL) {
        strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    ESP_LOGI(TAG, "Connecting to WiFi SSID: %s", ssid);

    // Set WiFi configuration
    esp_err_t ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set WiFi config: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_timer_stop(reconnect_timer);

    // Clear event bits
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);

    // Start WiFi
    disconnect_requested = false;
    backoff_ms = 1000;
    retry_count = 0;
    ret = esp_wifi_start();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WiFi: %s", esp_err_to_name(ret));
        return ret;
    }

    // Apply configured TX power (quarter-dBm) after esp_wifi_start().
    ret = esp_wifi_set_max_tx_power(CONFIG_TX_POWER_QDBM);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to set WiFi TX power: %s", esp_err_to_name(ret));
    }
    ESP_LOGI(TAG, "TX power set to %d (0.25 dBm steps)", CONFIG_TX_POWER_QDBM);

    // Disable WiFi modem power-save. With WIFI_PS_MIN_MODEM (the default), the
    // radio sleeps between DTIM beacons and starves the BLE scan/connection
    // windows under software coexistence — BLE central scans then fail to find
    // or hold the treadmill link. WIFI_PS_NONE keeps the radio awake so BLE
    // gets reliable airtime (small extra power cost, fine on always-on USB).
    ret = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to disable WiFi power-save: %s",
                 esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "WiFi power-save disabled (WIFI_PS_NONE) for BLE coexistence");
    }

    // Wait for connection; background retries continue if this times out.
    EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
                                           WIFI_CONNECTED_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           pdMS_TO_TICKS(timeout_ms));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "WiFi connected successfully");
        return ESP_OK;
    } else {
        ESP_LOGW(TAG, "WiFi connection timed out; background retries continue");
        return ESP_ERR_TIMEOUT;
    }
}

/**
 * @brief Disconnect from WiFi network
 */
esp_err_t wifi_manager_disconnect(void) {
    if (!wifi_initialized) {
        ESP_LOGW(TAG, "WiFi manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (wifi_status == WIFI_STATUS_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi already disconnected");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Disconnecting WiFi...");
    disconnect_requested = true;
    if (reconnect_timer != NULL && esp_timer_is_active(reconnect_timer)) {
        esp_timer_stop(reconnect_timer);
    }

    esp_err_t ret = esp_wifi_disconnect();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to disconnect WiFi: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = esp_wifi_stop();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop WiFi: %s", esp_err_to_name(ret));
        return ret;
    }

    wifi_status = WIFI_STATUS_DISCONNECTED;
    ESP_LOGI(TAG, "WiFi disconnected");

    return ESP_OK;
}

/**
 * @brief Get current WiFi connection status
 */
wifi_status_t wifi_manager_get_status(void) {
    return wifi_status;
}

/**
 * @brief Check if WiFi is connected
 */
bool wifi_manager_is_connected(void) {
    return (wifi_status == WIFI_STATUS_CONNECTED);
}

/**
 * @brief Wait for WiFi connection (blocking)
 */
esp_err_t wifi_manager_wait_connection(uint32_t timeout_ms) {
    if (!wifi_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
                                           WIFI_CONNECTED_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           pdMS_TO_TICKS(timeout_ms));

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    } else {
        return ESP_ERR_TIMEOUT;
    }
}

bool wifi_manager_get_ip_str(char *buf, size_t buf_size) {
    if (!wifi_initialized || wifi_status != WIFI_STATUS_CONNECTED || !buf || buf_size < 8) {
        if (buf && buf_size > 0) buf[0] = '\0';
        return false;
    }
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) { buf[0] = '\0'; return false; }
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) { buf[0] = '\0'; return false; }
    snprintf(buf, buf_size, IPSTR, IP2STR(&ip_info.ip));
    return true;
}

/**
 * @brief Deinitialize WiFi manager
 */
void wifi_manager_deinit(void) {
    if (wifi_initialized) {
        wifi_manager_disconnect();
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler);
        esp_wifi_deinit();
        if (reconnect_timer != NULL) {
            esp_timer_stop(reconnect_timer);
            esp_timer_delete(reconnect_timer);
            reconnect_timer = NULL;
        }
        if (wifi_event_group != NULL) {
            vEventGroupDelete(wifi_event_group);
            wifi_event_group = NULL;
        }
        wifi_initialized = false;
        ESP_LOGI(TAG, "WiFi manager deinitialized");
    }
}
