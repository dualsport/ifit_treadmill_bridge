/**
 * @file main.c
 * @brief iFit Treadmill Bridge -- boot orchestration.
 *
 * ESP32 BLE central to a NordicTrack/iFit "I_TL"
 * treadmill. Publishes telemetry to MQTT with Home Assistant discovery.
 *
 * Boot paths:
 *   PROV mode -- persisted PROV mode, no WiFi creds, or FORCE_PROV held low:
 *                LED_PROV, BLE GATTS provisioning + SoftAP captive portal.
 *                captive_portal_start() blocks until a valid config is saved
 *                and the device reboots into RUN mode.
 *   RUN  mode -- provisioned: LED_CONNECTING, WiFi STA connect, MQTT client,
 *                BLE GATTC to the treadmill, then a poll/publish loop. A
 *                debounced 5-second BOOT hold persists PROV mode and reboots.
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/gpio.h"

#include "nvs_config.h"
#include "led_status.h"
#include "ota_handler.h"
#include "ble_prov.h"
#include "captive_portal.h"
#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "ble_treadmill.h"

static const char *TAG = "MAIN";

#define WIFI_CONNECT_TIMEOUT_MS 30000
#define TELEMETRY_STALE_GRACE_US 3000000LL
#define PROV_BUTTON_DEBOUNCE_MS 50
#define PROV_BUTTON_HOLD_MS 5000
#define PROV_CONFIRMATION_MS 700
#define PROV_BUTTON_POLL_MS 20

static esp_err_t configure_prov_button(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << CONFIG_FORCE_PROV_GPIO),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    return gpio_config(&io);
}

/**
 * @brief Read the force-provisioning button (CONFIG_FORCE_PROV_GPIO).
 * @return true if the button is held low at boot (request PROV mode).
 */
static bool force_prov_requested(void)
{
    /* Let the pull-up settle, then debounce: require a sustained low. */
    vTaskDelay(pdMS_TO_TICKS(20));
    for (int i = 0; i < 5; i++) {
        if (gpio_get_level(CONFIG_FORCE_PROV_GPIO) != 0) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

static void provisioning_button_task(void *arg)
{
    (void)arg;
    const TickType_t debounce_ticks =
        pdMS_TO_TICKS(PROV_BUTTON_DEBOUNCE_MS);
    const TickType_t hold_ticks = pdMS_TO_TICKS(PROV_BUTTON_HOLD_MS);
    bool debounce_active = false;
    bool button_pressed = false;
    bool release_debounce_active = false;
    TickType_t low_since = 0;
    TickType_t pressed_since = 0;
    TickType_t high_since = 0;

    for (;;) {
        TickType_t now = xTaskGetTickCount();
        int level = gpio_get_level(CONFIG_FORCE_PROV_GPIO);

        if (!button_pressed) {
            if (level == 0) {
                if (!debounce_active) {
                    debounce_active = true;
                    low_since = now;
                } else if ((now - low_since) >= debounce_ticks) {
                    button_pressed = true;
                    pressed_since = low_since;
                    debounce_active = false;
                }
            } else {
                debounce_active = false;
            }
        } else if (level == 0) {
            release_debounce_active = false;
            if ((now - pressed_since) >= hold_ticks) {
                ESP_LOGW(TAG, "BOOT held for 5 seconds; requesting PROV mode");
                led_status_set(LED_PROV_CONFIRM);

                esp_err_t ret = nvs_config_set_op_mode(OP_MODE_PROV);
                if (ret != ESP_OK) {
                    ESP_LOGE(TAG,
                             "Cannot persist PROV mode; staying in RUN mode");
                    led_status_set(LED_ERROR);
                    vTaskDelete(NULL);
                    return;
                }

                vTaskDelay(pdMS_TO_TICKS(PROV_CONFIRMATION_MS));
                ESP_LOGI(TAG, "Rebooting into persisted PROV mode");
                esp_restart();
            }
        } else {
            if (!release_debounce_active) {
                release_debounce_active = true;
                high_since = now;
            } else if ((now - high_since) >= debounce_ticks) {
                button_pressed = false;
                release_debounce_active = false;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(PROV_BUTTON_POLL_MS));
    }
}

/**
 * @brief Enter PROV mode: BLE GATTS provisioning + SoftAP captive portal.
 *        captive_portal_start() blocks; on a saved config the device reboots.
 */
static void start_prov_mode(void)
{
    ESP_LOGI(TAG, "Entering PROV mode (BLE provisioning + captive portal)");
    led_status_set(LED_PROV);

    esp_err_t mode_err = nvs_config_set_op_mode(OP_MODE_PROV);
    if (mode_err != ESP_OK) {
        ESP_LOGE(TAG, "Could not persist PROV mode: %s",
                 esp_err_to_name(mode_err));
    }

    esp_err_t ret = ble_prov_init(false);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "BLE prov init failed: %s (portal still works)",
                 esp_err_to_name(ret));
    }

    /* Blocks until a valid config is saved and the device reboots. */
    captive_portal_start();
}

/**
 * @brief Enter RUN mode: WiFi STA, MQTT, BLE GATTC, poll/publish loop.
 */
static void start_run_mode(void)
{
    ESP_LOGI(TAG, "Entering RUN mode");
    led_status_set(LED_CONNECTING);

    bool ota_boot_confirmed = false;

    /* 1. WiFi credentials. */
    char ssid[33] = {0};
    char pass[65] = {0};
    nvs_config_get_wifi_ssid(ssid, sizeof(ssid));
    nvs_config_get_wifi_pass(pass, sizeof(pass));

    esp_err_t ret = wifi_manager_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi manager init failed: %s", esp_err_to_name(ret));
        led_status_set(LED_ERROR);
        return;
    }

    ESP_LOGI(TAG, "Connecting to WiFi: %s", ssid);
    ret = wifi_manager_connect(ssid, pass, WIFI_CONNECT_TIMEOUT_MS);
    if (ret == ESP_ERR_TIMEOUT) {
        ESP_LOGW(TAG, "WiFi is not connected yet; keeping credentials and continuing offline");
    } else if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi setup failed: %s; keeping credentials",
                 esp_err_to_name(ret));
        return;
    } else {
        ESP_LOGI(TAG, "Connected to WiFi: %s", ssid);

        /* WiFi + the OTA partition look healthy -- confirm the OTA boot. */
        ota_handler_confirm_boot();
        ota_boot_confirmed = true;
    }

    /* 2. MQTT broker settings. */
    char mqtt_host[128] = {0};
    char mqtt_user[64]  = {0};
    char mqtt_pass[64]  = {0};
    char prefix[64]     = {0};

    if (!nvs_config_get_mqtt_host(mqtt_host, sizeof(mqtt_host)) ||
        mqtt_host[0] == '\0') {
        ESP_LOGE(TAG, "No MQTT host configured -- rebooting to portal");
        ret = nvs_config_set_op_mode(OP_MODE_PROV);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Could not persist PROV mode: %s",
                     esp_err_to_name(ret));
            led_status_set(LED_ERROR);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
        return;
    }

    int mqtt_port = nvs_config_get_mqtt_port(1883);
    nvs_config_get_mqtt_user(mqtt_user, sizeof(mqtt_user));
    nvs_config_get_mqtt_pass(mqtt_pass, sizeof(mqtt_pass));
    if (!nvs_config_get_topic_prefix(prefix, sizeof(prefix)) ||
        prefix[0] == '\0') {
        strlcpy(prefix, CONFIG_MQTT_TOPIC_PREFIX, sizeof(prefix));
    }

    ESP_LOGI(TAG, "MQTT broker: %s:%d  prefix=%s", mqtt_host, mqtt_port, prefix);
    ret = mqtt_manager_init(mqtt_host, mqtt_port,
                            mqtt_user[0] ? mqtt_user : NULL,
                            mqtt_pass[0] ? mqtt_pass : NULL,
                            prefix);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "MQTT init failed: %s", esp_err_to_name(ret));
        led_status_set(LED_ERROR);
        /* Keep going; the BLE side is still useful and MQTT may reconnect. */
    }

    /* 3. BLE GATTC to the treadmill. */
    ret = ble_treadmill_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "BLE treadmill init failed: %s", esp_err_to_name(ret));
        led_status_set(LED_ERROR);
        return;
    }

    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "   iFit Treadmill Bridge running (RUN mode)");
    ESP_LOGI(TAG, "==================================================");

    /* 4. Poll/publish loop. */
    bool last_ble_connected  = false;
    bool last_mqtt_connected = false;

    const TickType_t poll_ticks = pdMS_TO_TICKS(CONFIG_POLL_INTERVAL_MS);
    const TickType_t mqtt_publish_ticks =
        pdMS_TO_TICKS(CONFIG_MQTT_TELEMETRY_PUBLISH_INTERVAL_S * 1000);
    TickType_t last_mqtt_publish = 0;
    TickType_t last_status_log  = xTaskGetTickCount();
    bool telemetry_was_stale = true;

    while (1) {
        bool ble_connected  = ble_treadmill_is_connected();
        bool mqtt_connected = mqtt_manager_is_connected();
        bool wifi_connected = wifi_manager_is_connected();
        TickType_t now = xTaskGetTickCount();

        if (!ota_boot_confirmed && wifi_connected) {
            ota_handler_confirm_boot();
            ota_boot_confirmed = true;
        }

        /* LED reflects the BLE link state. */
        bool ble_state_changed = ble_connected != last_ble_connected;
        if (ble_state_changed) {
            led_status_set(ble_connected ? LED_STREAMING : LED_CONNECTING);
            last_ble_connected = ble_connected;
        }
        if (mqtt_connected && (ble_state_changed || !last_mqtt_connected)) {
            mqtt_manager_publish_connectivity(ble_connected);
        }
        last_mqtt_connected = mqtt_connected;

        /* Sample telemetry and publish. */
        treadmill_telemetry_t t;
        if (ble_treadmill_get(&t)) {
            t.connected = ble_connected;
            int64_t telemetry_age_us = esp_timer_get_time() - t.received_at_us;
            t.telemetry_available =
                t.received_at_us > 0 && telemetry_age_us >= 0 &&
                telemetry_age_us <= TELEMETRY_STALE_GRACE_US;
            if (!t.telemetry_available) {
                telemetry_was_stale = true;
                if (mqtt_connected) {
                    mqtt_manager_mark_telemetry_stale();
                }
            } else if (mqtt_connected &&
                       (telemetry_was_stale ||
                        (now - last_mqtt_publish) >= mqtt_publish_ticks)) {
                mqtt_manager_publish_telemetry(&t);
                last_mqtt_publish = now;
                telemetry_was_stale = false;
            }
        }

        /* Periodic status log (every ~10s). */
        if ((now - last_status_log) >= pdMS_TO_TICKS(10000)) {
            last_status_log = now;
            char ip_str[16] = "N/A";
            wifi_manager_get_ip_str(ip_str, sizeof(ip_str));
            ESP_LOGI(TAG, "Status | WiFi:%s IP:%s | MQTT:%s | BLE:%s",
                     wifi_connected ? "UP" : "DOWN", ip_str,
                     mqtt_connected ? "UP" : "DOWN",
                     ble_connected ? "UP" : "DOWN");
        }

        vTaskDelay(poll_ticks);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "   iFit Treadmill Bridge");
    ESP_LOGI(TAG, "   Target: %s  Role: BLE central", CONFIG_IDF_TARGET);
    ESP_LOGI(TAG, "==================================================");

    /* 1. NVS flash + config. */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS (%s)", esp_err_to_name(ret));
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    nvs_config_init();
    ESP_LOGI(TAG, "NVS config initialized");

    /* 2. Status LED. */
    led_status_init();

    /* 3. Configure BOOT input and decide boot path. */
    ret = configure_prov_button();
    bool prov_button_ready = ret == ESP_OK;
    if (!prov_button_ready) {
        ESP_LOGE(TAG, "Could not configure BOOT button GPIO: %s",
                 esp_err_to_name(ret));
    }

    bool force_prov = prov_button_ready && force_prov_requested();
    op_mode_t stored_mode = nvs_config_get_op_mode();
    bool has_wifi = nvs_config_has_wifi();
    if (force_prov) {
        ESP_LOGW(TAG, "Force-provisioning button held -- entering PROV mode");
    }

    if (force_prov || stored_mode == OP_MODE_PROV || !has_wifi) {
        if (!force_prov && stored_mode == OP_MODE_PROV && has_wifi) {
            ESP_LOGI(TAG,
                     "Persisted PROV mode selected; stored WiFi credentials are retained");
        }
        start_prov_mode();
        return; /* captive_portal_start() blocks; reached only if it returns. */
    }

    if (prov_button_ready) {
        if (xTaskCreate(provisioning_button_task, "prov_button", 4096, NULL,
                        5, NULL) != pdPASS) {
            ESP_LOGE(TAG,
                     "Could not start runtime BOOT-button monitor; continuing without it");
        }
    } else {
        ESP_LOGW(TAG, "Runtime BOOT-button provisioning is unavailable");
    }

    start_run_mode();
}
