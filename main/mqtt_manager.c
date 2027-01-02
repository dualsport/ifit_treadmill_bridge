/**
 * @file mqtt_manager.c
 * @brief MQTT client with Home Assistant discovery for iFit treadmill telemetry.
 *
 * esp_mqtt_client based. Publishes Home Assistant MQTT discovery configs for
 * raw speed, incline, and connectivity once on connect, then publishes telemetry
 * samples when requested by the main loop. Derived workout metrics belong in HA.
 *
 * A Last Will & Testament marks the device offline on the availability topic
 * ("<prefix>/availability"); "online" is published on connect.
 */

#include "mqtt_manager.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_err.h"
#include "mqtt_client.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "mqtt_manager";

static esp_mqtt_client_handle_t mqtt_client = NULL;
static bool mqtt_connected = false;
static bool telemetry_availability_known = false;
static bool telemetry_available = false;

/* Device ID based on MAC address (e.g. "treadmill_d0cf132fdfdc"). */
static char device_id[40] = {0};
static uint8_t device_mac[6] = {0};

/* Topic prefix (e.g. "treadmill") used for telemetry + availability topics. */
static char topic_prefix[48] = {0};
static char availability_topic[80] = {0};
static char telemetry_availability_topic[96] = {0};

static bool publish_telemetry_availability(bool available)
{
    const char *payload = available ? "online" : "offline";
    int msg_id = esp_mqtt_client_publish(mqtt_client,
                                         telemetry_availability_topic,
                                         payload, 0, 1, 1);
    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish telemetry availability: %s", payload);
        return false;
    }

    telemetry_available = available;
    telemetry_availability_known = true;
    return true;
}

void mqtt_manager_mark_telemetry_stale(void)
{
    if (!mqtt_connected || mqtt_client == NULL) {
        return;
    }
    if (!telemetry_availability_known || telemetry_available) {
        publish_telemetry_availability(false);
    }
}

static void log_mqtt_error(const char *event_name,
                           const esp_mqtt_event_handle_t event)
{
    if (event == NULL || event->error_handle == NULL) {
        ESP_LOGE(TAG, "%s without MQTT error details", event_name);
        return;
    }

    const esp_mqtt_error_codes_t *error = event->error_handle;
    ESP_LOGE(TAG,
             "%s: type=%d esp_err=%s (0x%08x) tls_stack=%d cert_flags=0x%x socket_errno=%d (%s) connack=%d",
             event_name, (int)error->error_type,
             esp_err_to_name(error->esp_tls_last_esp_err),
             (unsigned)error->esp_tls_last_esp_err,
             error->esp_tls_stack_err,
             (unsigned)error->esp_tls_cert_verify_flags,
             error->esp_transport_sock_errno,
             strerror(error->esp_transport_sock_errno),
             (int)error->connect_return_code);
}

/* Object IDs for each entity (used as the trailing topic segment + unique_id). */
#define OBJ_SPEED      "speed"
#define OBJ_INCLINE    "incline"
#define OBJ_CONNECTED  "connected"

/* km/h -> mph conversion factor. */
#define KMH_TO_MPH 0.6214f

/* Generate the unique device ID + availability topic from the MAC address. */
static void generate_device_id(void)
{
    esp_efuse_mac_get_default(device_mac);

    snprintf(device_id, sizeof(device_id), "treadmill_%02x%02x%02x%02x%02x%02x",
             device_mac[0], device_mac[1], device_mac[2],
             device_mac[3], device_mac[4], device_mac[5]);

    snprintf(availability_topic, sizeof(availability_topic),
             "%s/availability", topic_prefix);
    snprintf(telemetry_availability_topic, sizeof(telemetry_availability_topic),
             "%s/telemetry/availability", topic_prefix);

    ESP_LOGI(TAG, "Device ID: %s", device_id);
    ESP_LOGI(TAG, "MAC Address: %02X:%02X:%02X:%02X:%02X:%02X",
             device_mac[0], device_mac[1], device_mac[2],
             device_mac[3], device_mac[4], device_mac[5]);
    ESP_LOGI(TAG, "Availability topic: %s", availability_topic);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected to broker");
        mqtt_connected = true;
        /* Until a fresh treadmill page arrives, cached telemetry is stale. */
        telemetry_availability_known = false;
        publish_telemetry_availability(false);
        /* Announce availability immediately (retained) and (re)publish the HA
         * discovery configs so the entities reappear after a broker restart. */
        if (esp_mqtt_client_publish(mqtt_client, availability_topic,
                                    "online", 0, 1, 1) < 0) {
            ESP_LOGE(TAG, "Failed to queue MQTT availability message");
        }
        mqtt_manager_publish_discovery();
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        mqtt_connected = false;
        telemetry_availability_known = false;
        break;
    case MQTT_EVENT_ERROR:
        mqtt_connected = false;
        telemetry_availability_known = false;
        log_mqtt_error("MQTT error", event);
        break;
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGD(TAG, "Broker acknowledged MQTT publish msg_id=%d",
                 event != NULL ? event->msg_id : -1);
        break;
    default:
        break;
    }
}

esp_err_t mqtt_manager_init(const char *host, int port,
                            const char *user, const char *pass,
                            const char *prefix)
{
    /* Capture the topic prefix first; generate_device_id() needs it. */
    if (prefix != NULL && prefix[0] != '\0') {
        snprintf(topic_prefix, sizeof(topic_prefix), "%s", prefix);
    } else {
        snprintf(topic_prefix, sizeof(topic_prefix), "treadmill");
    }

    generate_device_id();

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.hostname = host,
        .broker.address.port = port,
        .broker.address.transport = MQTT_TRANSPORT_OVER_TCP,
        /* Last Will & Testament: broker publishes "offline" (retained) if we
         * drop without a clean disconnect. */
        .session.last_will.topic = availability_topic,
        .session.last_will.msg = "offline",
        .session.last_will.msg_len = 0,   /* 0 => strlen() */
        .session.last_will.qos = 1,
        .session.last_will.retain = 1,
    };

    if (user != NULL && user[0] != '\0') {
        mqtt_cfg.credentials.username = user;
    }
    if (pass != NULL && pass[0] != '\0') {
        mqtt_cfg.credentials.authentication.password = pass;
    }

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize MQTT client");
        return ESP_FAIL;
    }

    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID,
                                   mqtt_event_handler, NULL);

    esp_err_t err = esp_mqtt_client_start(mqtt_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start MQTT client: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "MQTT client started, broker: %s:%d, prefix: %s",
             host ? host : "(null)", port, topic_prefix);
    return ESP_OK;
}

/*
 * Publish one Home Assistant discovery config (retained).
 *
 * component   "sensor" or "binary_sensor"
 * object_id   entity object id (also the state-topic trailing segment)
 * name        friendly name (becomes the entity name)
 * unit        unit_of_measurement, or NULL to omit
 * device_class HA device_class, or NULL to omit
 * state_class HA state_class (e.g. "measurement", "total_increasing"), or NULL
 */
static void publish_discovery_entity(const char *component,
                                     const char *object_id,
                                     const char *name,
                                     const char *unit,
                                     const char *device_class,
                                     const char *state_class,
                                     bool telemetry_required)
{
    if (mqtt_client == NULL) {
        return;
    }

    char topic[160];
    char payload[768];
    char availability_config[320];

    int availability_len = snprintf(
        availability_config, sizeof(availability_config),
        "\"availability\":[{\"topic\":\"%s\","
        "\"payload_available\":\"online\","
        "\"payload_not_available\":\"offline\"}",
        availability_topic);
    if (availability_len < 0 || availability_len >= (int)sizeof(availability_config)) {
        ESP_LOGE(TAG, "Availability config overflow for %s", object_id);
        return;
    }
    if (telemetry_required) {
        int n = snprintf(availability_config + availability_len,
                         sizeof(availability_config) - availability_len,
                         ",{\"topic\":\"%s\","
                         "\"payload_available\":\"online\","
                         "\"payload_not_available\":\"offline\"}",
                         telemetry_availability_topic);
        if (n < 0 || n >= (int)(sizeof(availability_config) - availability_len)) {
            ESP_LOGE(TAG, "Telemetry availability config overflow for %s", object_id);
            return;
        }
        availability_len += n;
    }
    int availability_append_len = snprintf(
        availability_config + availability_len,
        sizeof(availability_config) - availability_len,
        "],\"availability_mode\":\"all\",");
    if (availability_append_len < 0 ||
        availability_append_len >= (int)(sizeof(availability_config) - availability_len)) {
        ESP_LOGE(TAG, "Availability config overflow for %s", object_id);
        return;
    }

    /* homeassistant/<component>/<device_id>/<object_id>/config */
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s/%s/config",
             component, device_id, object_id);

    int payload_len = snprintf(payload, sizeof(payload),
        "{"
        "\"name\":\"%s\","
        "\"state_topic\":\"%s/%s/state\","
        "%s"
        "\"unique_id\":\"%s_%s\","
        "\"device\":{"
            "\"identifiers\":[\"%s\"],"
            "\"name\":\"iFit Treadmill\","
            "\"manufacturer\":\"NordicTrack\","
            "\"model\":\"iFit I_TL\","
            "\"connections\":[[\"mac\",\"%02x:%02x:%02x:%02x:%02x:%02x\"]]"
        "}",
        name,
        topic_prefix, object_id,
        availability_config,
        device_id, object_id,
        device_id,
        device_mac[0], device_mac[1], device_mac[2],
        device_mac[3], device_mac[4], device_mac[5]);

    if (payload_len < 0 || payload_len >= (int)sizeof(payload)) {
        ESP_LOGE(TAG, "Discovery payload overflow for %s", object_id);
        return;
    }

    int append_len;
    if (unit != NULL && unit[0] != '\0') {
        append_len = snprintf(payload + payload_len,
                              sizeof(payload) - payload_len,
                              ",\"unit_of_measurement\":\"%s\"", unit);
        if (append_len < 0 ||
            append_len >= (int)(sizeof(payload) - payload_len)) {
            ESP_LOGE(TAG, "Discovery payload overflow for %s", object_id);
            return;
        }
        payload_len += append_len;
    }
    if (device_class != NULL && device_class[0] != '\0') {
        append_len = snprintf(payload + payload_len,
                              sizeof(payload) - payload_len,
                              ",\"device_class\":\"%s\"", device_class);
        if (append_len < 0 ||
            append_len >= (int)(sizeof(payload) - payload_len)) {
            ESP_LOGE(TAG, "Discovery payload overflow for %s", object_id);
            return;
        }
        payload_len += append_len;
    }
    if (state_class != NULL && state_class[0] != '\0') {
        append_len = snprintf(payload + payload_len,
                              sizeof(payload) - payload_len,
                              ",\"state_class\":\"%s\"", state_class);
        if (append_len < 0 ||
            append_len >= (int)(sizeof(payload) - payload_len)) {
            ESP_LOGE(TAG, "Discovery payload overflow for %s", object_id);
            return;
        }
        payload_len += append_len;
    }
    /* binary_sensor on/off payloads (HA defaults are ON/OFF). */
    if (strcmp(component, "binary_sensor") == 0) {
        append_len = snprintf(payload + payload_len,
                              sizeof(payload) - payload_len,
                              ",\"payload_on\":\"ON\",\"payload_off\":\"OFF\"");
        if (append_len < 0 ||
            append_len >= (int)(sizeof(payload) - payload_len)) {
            ESP_LOGE(TAG, "Discovery payload overflow for %s", object_id);
            return;
        }
        payload_len += append_len;
    }

    if (payload_len < 0 || payload_len >= (int)sizeof(payload) - 1) {
        ESP_LOGE(TAG, "Discovery payload overflow for %s", object_id);
        return;
    }

    strcat(payload, "}");

    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 1, 1);
    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish discovery for %s", object_id);
        return;
    }
    ESP_LOGI(TAG, "Queued discovery for %s (msg_id=%d)", object_id, msg_id);
}

void mqtt_manager_publish_discovery(void)
{
    /* Sensors */
    publish_discovery_entity("sensor", OBJ_SPEED, "Speed",
                             "mph", "speed", "measurement", true);
    publish_discovery_entity("sensor", OBJ_INCLINE, "Incline",
                             "%", NULL, "measurement", true);
    publish_discovery_entity("binary_sensor", OBJ_CONNECTED, "Connectivity",
                             NULL, "connectivity", NULL, false);

    /* Remove retained discovery entries for metrics now derived by HA. */
    static const char *legacy[] = {"elapsed", "distance", "moving"};
    for (size_t i = 0; i < sizeof(legacy) / sizeof(legacy[0]); i++) {
        char topic[128];
        snprintf(topic, sizeof(topic),
                 "homeassistant/%s/%s/%s/config",
                 strcmp(legacy[i], "moving") == 0 ? "binary_sensor" : "sensor",
                 device_id, legacy[i]);
        esp_mqtt_client_publish(mqtt_client, topic, "", 0, 1, 1);
    }
}

static void publish_state(const char *object_id, const char *payload)
{
    char topic[96];
    snprintf(topic, sizeof(topic), "%s/%s/state", topic_prefix, object_id);
    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 0, 0);
    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish state to %s", topic);
    }
}

void mqtt_manager_publish_connectivity(bool connected)
{
    if (!mqtt_connected || mqtt_client == NULL) {
        return;
    }
    publish_state(OBJ_CONNECTED, connected ? "ON" : "OFF");
}

void mqtt_manager_publish_telemetry(const treadmill_telemetry_t *t)
{
    if (t == NULL) {
        return;
    }
    if (!mqtt_connected || mqtt_client == NULL) {
        return;
    }

    char payload[32];

    if (t->telemetry_available) {
        /* Speed: internal km/h -> mph. */
        float speed_mph = t->speed_kmh * KMH_TO_MPH;
        snprintf(payload, sizeof(payload), "%.2f", speed_mph);
        publish_state(OBJ_SPEED, payload);

        /* Incline: percent grade. */
        snprintf(payload, sizeof(payload), "%.1f", t->incline_pct);
        publish_state(OBJ_INCLINE, payload);

        /* Make readings available only after publishing this fresh sample. */
        if (!telemetry_availability_known || !telemetry_available) {
            publish_telemetry_availability(true);
        }
    } else {
        mqtt_manager_mark_telemetry_stale();
    }

}

bool mqtt_manager_is_connected(void)
{
    return mqtt_connected;
}
