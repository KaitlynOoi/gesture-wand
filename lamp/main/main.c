// Lamp node: a second ESP32 that the wand controls over MQTT.
//
// Subscribes to  home/cmd/lamp     "on" | "off" | "toggle"
// Publishes      home/status/lamp  "on" | "off"  (retained, so the dashboard
//                                   always shows the real state)
// Last Will:     home/status/lamp  "offline"     (if the board loses power/Wi-Fi)
//
// The "lamp" is the board's own LED: the onboard RGB LED on an ESP32-S3
// DevKitC-1, or the plain blue LED (GPIO 2) on an original ESP32 DevKit.


#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "driver/gpio.h"
#include "led_strip.h"

static const char *TAG = "lamp";

static esp_mqtt_client_handle_t s_mqtt;
static bool s_on = false;

// ---------------------------------------------------------------- LED
#if CONFIG_LAMP_LED_RGB
static led_strip_handle_t s_led;
#endif

static void led_init(void)
{
#if CONFIG_LAMP_LED_RGB
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = CONFIG_LAMP_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,   // led_strip v3 API
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_led));
    led_strip_clear(s_led);
#else
    gpio_reset_pin(CONFIG_LAMP_LED_GPIO);
    gpio_set_direction(CONFIG_LAMP_LED_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(CONFIG_LAMP_LED_GPIO, 0);
#endif
}

static void led_set(bool on)
{
#if CONFIG_LAMP_LED_RGB
    if (on) {
        led_strip_set_pixel(s_led, 0, 255, 180, 80);   // warm white, looks like a lamp
        led_strip_refresh(s_led);
    } else {
        led_strip_clear(s_led);
    }
#else
    gpio_set_level(CONFIG_LAMP_LED_GPIO, on ? 1 : 0);
#endif
}

// Applies a new state and reports it so every subscriber (dashboard) sees it
static void lamp_apply(bool on)
{
    s_on = on;
    led_set(on);
    esp_mqtt_client_publish(s_mqtt, "home/status/lamp", on ? "on" : "off", 0, 1, 1);
    ESP_LOGI(TAG, "Lamp %s", on ? "ON" : "OFF");
}

// ---------------------------------------------------------------- Wi-Fi
static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        ESP_LOGW(TAG, "Wi-Fi disconnected, retrying...");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t wcfg = { 0 };
    strncpy((char *)wcfg.sta.ssid, CONFIG_LAMP_WIFI_SSID, sizeof(wcfg.sta.ssid) - 1);
    strncpy((char *)wcfg.sta.password, CONFIG_LAMP_WIFI_PASS, sizeof(wcfg.sta.password) - 1);
    wcfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));    // radio always awake = commands arrive fast

    ESP_LOGI(TAG, "Connecting to \"%s\"...", CONFIG_LAMP_WIFI_SSID);
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

// ---------------------------------------------------------------- MQTT
static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected, waiting for commands on home/cmd/lamp");
        esp_mqtt_client_subscribe(s_mqtt, "home/cmd/lamp", 1);
        lamp_apply(s_on);                               // report current state (replaces "offline")
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected (auto-reconnecting)");
        break;
    case MQTT_EVENT_DATA:
        if (e->topic_len == 13 && strncmp(e->topic, "home/cmd/lamp", 13) == 0) {
            char cmd[16] = { 0 };
            int n = e->data_len < (int)sizeof(cmd) - 1 ? e->data_len : (int)sizeof(cmd) - 1;
            memcpy(cmd, e->data, n);
            ESP_LOGI(TAG, "Command: %s", cmd);
            if (strcmp(cmd, "on") == 0)          lamp_apply(true);
            else if (strcmp(cmd, "off") == 0)    lamp_apply(false);
            else if (strcmp(cmd, "toggle") == 0) lamp_apply(!s_on);
            else ESP_LOGW(TAG, "Unknown command (use on / off / toggle)");
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error (is Mosquitto running? right IP in menuconfig?)");
        break;
    default:
        break;
    }
}

static void mqtt_init(void)
{
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = CONFIG_LAMP_BROKER_URI,
        .session.last_will = {
            .topic = "home/status/lamp",
            .msg = "offline",
            .qos = 1,
            .retain = 1,
        },
    };
    s_mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
}

// ---------------------------------------------------------------- main
void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    led_init();
    led_set(true);                       // quick flash at boot = LED pin is right
    vTaskDelay(pdMS_TO_TICKS(300));
    led_set(false);

    wifi_init();
    mqtt_init();
}
