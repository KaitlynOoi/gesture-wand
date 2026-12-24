// Gesture wand firmware: ESP32-S3-DevKitC-1 + GY-521 (MPU6050)
//
// What it does:
//   1. Reads the MPU6050 at 100 Hz over I2C.
//   2. Watches motion energy. When the wand starts moving, it captures a
//      1.5 s window (150 samples x 6 axes, int16) including 200 ms before
//      the trigger.
//   3. Publishes the window as 1800 raw bytes to MQTT topic wand/imu/window.
//   4. Lights the onboard RGB LED when the laptop publishes "r,g,b" to wand/led.
//



#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "driver/i2c_master.h"
#include "led_strip.h"

static const char *TAG = "wand";

// ---------------------------------------------------------------- settings
#define MPU_ADDR          0x68
#define FS_HZ             100          // sample rate
#define WIN_LEN           150          // 1.5 s window
#define PRE_LEN           20           // samples kept from before the trigger
#define TRIG_G            0.30f        // | |a| - 1 g | must exceed this ...
#define TRIG_COUNT        5            // ... for 5 samples in a row (50 ms)
#define COOLDOWN_SAMPLES  50           // ignore motion 500 ms after a window
#define ACC_LSB_PER_G     8192.0f      // +-4 g range
#define GYR_LSB_PER_DPS   65.5f        // +-500 deg/s range

// MPU6050 registers
#define REG_SMPLRT_DIV    0x19
#define REG_CONFIG        0x1A
#define REG_GYRO_CONFIG   0x1B
#define REG_ACCEL_CONFIG  0x1C
#define REG_ACCEL_XOUT_H  0x3B
#define REG_PWR_MGMT_1    0x6B
#define REG_WHO_AM_I      0x75

// ---------------------------------------------------------------- globals
static i2c_master_dev_handle_t s_mpu;
static led_strip_handle_t s_led;
static esp_timer_handle_t s_led_off_timer;
static esp_mqtt_client_handle_t s_mqtt;
static volatile bool s_mqtt_up = false;

static int16_t s_ring[PRE_LEN][6];     // pre-trigger ring buffer
static int16_t s_window[WIN_LEN][6];   // the window that gets sent (1800 bytes)

// ---------------------------------------------------------------- LED
static void led_off_cb(void *arg) { led_strip_clear(s_led); }

static void led_flash(uint8_t r, uint8_t g, uint8_t b, int ms)
{
    led_strip_set_pixel(s_led, 0, r, g, b);
    led_strip_refresh(s_led);
    esp_timer_stop(s_led_off_timer);                 // restart if already running
    esp_timer_start_once(s_led_off_timer, (uint64_t)ms * 1000);
}

static void led_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = CONFIG_WAND_LED_GPIO,
        .max_leds = 1,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .led_model = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_led));
    led_strip_clear(s_led);

    const esp_timer_create_args_t targs = { .callback = led_off_cb, .name = "led_off" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_led_off_timer));
}

// ---------------------------------------------------------------- MPU6050
static esp_err_t mpu_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_mpu, buf, 2, 100);
}

static esp_err_t mpu_read(uint8_t reg, uint8_t *out, size_t len)
{
    return i2c_master_transmit_receive(s_mpu, &reg, 1, out, len, 100);
}

static void mpu_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = CONFIG_WAND_SDA_GPIO,
        .scl_io_num = CONFIG_WAND_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   // GY-521 also has its own pull-ups
    };
    i2c_master_bus_handle_t bus;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));

    // Is anything answering at 0x68? Gives a clear message instead of a crash.
    if (i2c_master_probe(bus, MPU_ADDR, 100) != ESP_OK) {
        ESP_LOGE(TAG, "No device at 0x68. Check: VCC->3V3, GND->GND, SDA->GPIO%d, SCL->GPIO%d "
                      "(try swapping SDA/SCL). Halting.", CONFIG_WAND_SDA_GPIO, CONFIG_WAND_SCL_GPIO);
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = MPU_ADDR,
        .scl_speed_hz = 400000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dev_cfg, &s_mpu));

    uint8_t who = 0;
    ESP_ERROR_CHECK(mpu_read(REG_WHO_AM_I, &who, 1));
    ESP_LOGI(TAG, "WHO_AM_I = 0x%02X %s", who,
             who == 0x68 ? "(genuine MPU6050)" :
             (who == 0x70 || who == 0x98) ? "(clone chip, should still work)" : "(unexpected!)");

    ESP_ERROR_CHECK(mpu_write(REG_PWR_MGMT_1, 0x00));   // wake up (boots asleep)
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(mpu_write(REG_CONFIG, 0x03));       // DLPF ~44 Hz, gyro rate 1 kHz
    ESP_ERROR_CHECK(mpu_write(REG_SMPLRT_DIV, 9));      // 1 kHz / (1+9) = 100 Hz
    ESP_ERROR_CHECK(mpu_write(REG_GYRO_CONFIG, 0x08));  // +-500 deg/s
    ESP_ERROR_CHECK(mpu_write(REG_ACCEL_CONFIG, 0x08)); // +-4 g
    ESP_LOGI(TAG, "MPU6050 configured: 100 Hz, +-4 g, +-500 dps");
}

// Reads one sample into s[6] = ax, ay, az, gx, gy, gz (raw int16)
static esp_err_t mpu_sample(int16_t s[6])
{
    uint8_t raw[14];
    esp_err_t err = mpu_read(REG_ACCEL_XOUT_H, raw, sizeof(raw));
    if (err != ESP_OK) return err;
    // raw: ax ay az temp gx gy gz, each big-endian. Skip temperature (bytes 6-7).
    s[0] = (int16_t)((raw[0]  << 8) | raw[1]);
    s[1] = (int16_t)((raw[2]  << 8) | raw[3]);
    s[2] = (int16_t)((raw[4]  << 8) | raw[5]);
    s[3] = (int16_t)((raw[8]  << 8) | raw[9]);
    s[4] = (int16_t)((raw[10] << 8) | raw[11]);
    s[5] = (int16_t)((raw[12] << 8) | raw[13]);
    return ESP_OK;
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
    strncpy((char *)wcfg.sta.ssid, CONFIG_WAND_WIFI_SSID, sizeof(wcfg.sta.ssid) - 1);
    strncpy((char *)wcfg.sta.password, CONFIG_WAND_WIFI_PASS, sizeof(wcfg.sta.password) - 1);
    wcfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    // No power saving: keeps current draw steady (power bank stays on)
    // and keeps the radio awake (lower MQTT latency).
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "Connecting to \"%s\"...", CONFIG_WAND_WIFI_SSID);
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

// ---------------------------------------------------------------- MQTT
static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        s_mqtt_up = true;
        esp_mqtt_client_publish(s_mqtt, "wand/status", "online", 0, 1, 1);
        esp_mqtt_client_subscribe(s_mqtt, "wand/led", 1);
        led_flash(0, 40, 0, 300);                       // green blink = connected
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected (auto-reconnecting)");
        s_mqtt_up = false;
        break;
    case MQTT_EVENT_DATA:
        if (e->topic_len == 8 && strncmp(e->topic, "wand/led", 8) == 0) {
            char buf[32] = { 0 };
            int n = e->data_len < (int)sizeof(buf) - 1 ? e->data_len : (int)sizeof(buf) - 1;
            memcpy(buf, e->data, n);
            int r = 0, g = 0, b = 0;
            if (sscanf(buf, "%d,%d,%d", &r, &g, &b) == 3) {
                led_flash((uint8_t)r, (uint8_t)g, (uint8_t)b, 400);
            }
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
        .broker.address.uri = CONFIG_WAND_BROKER_URI,
        .buffer.size = 4096,                            // default 1 KB < one window
        .session.last_will = {
            .topic = "wand/status",
            .msg = "offline",
            .qos = 1,
            .retain = 1,
        },
    };
    s_mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt);
}

// ---------------------------------------------------------------- sampling + trigger
typedef enum { ST_IDLE, ST_CAPTURE, ST_COOLDOWN } state_t;

static void send_window(void)
{
#if CONFIG_WAND_IMU_ONLY
    // Test mode: just report the window so you can check the trigger
    float peak = 0;
    for (int i = 0; i < WIN_LEN; i++) {
        float ax = s_window[i][0] / ACC_LSB_PER_G, ay = s_window[i][1] / ACC_LSB_PER_G,
              az = s_window[i][2] / ACC_LSB_PER_G;
        float m = sqrtf(ax * ax + ay * ay + az * az);
        if (m > peak) peak = m;
    }
    ESP_LOGI(TAG, ">>> WINDOW captured: %d samples, %d bytes, peak |a| = %.2f g",
             WIN_LEN, (int)sizeof(s_window), peak);
    led_flash(0, 0, 60, 200);                            // blue blink = window
#else
    if (!s_mqtt_up) {
        ESP_LOGW(TAG, "Window dropped: MQTT not connected");
        return;
    }
    int id = esp_mqtt_client_publish(s_mqtt, "wand/imu/window",
                                     (const char *)s_window, sizeof(s_window), 0, 0);
    ESP_LOGI(TAG, "Window sent (%d bytes), msg_id=%d", (int)sizeof(s_window), id);
#endif
}

static void sample_task(void *arg)
{
    state_t st = ST_IDLE;
    int ring_pos = 0, above = 0, n = 0, cooldown = 0, print_div = 0;
    int16_t s[6];
    TickType_t last = xTaskGetTickCount();

    while (1) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(1000 / FS_HZ));
        if (mpu_sample(s) != ESP_OK) {
            ESP_LOGW(TAG, "I2C read failed");
            continue;
        }

        float ax = s[0] / ACC_LSB_PER_G, ay = s[1] / ACC_LSB_PER_G, az = s[2] / ACC_LSB_PER_G;
        float amag = sqrtf(ax * ax + ay * ay + az * az);

#if CONFIG_WAND_IMU_ONLY
        if (++print_div >= 10) {                         // print at 10 Hz, not 100
            print_div = 0;
            printf("a[g] %+5.2f %+5.2f %+5.2f |a|=%4.2f   w[dps] %+7.1f %+7.1f %+7.1f\n",
                   ax, ay, az, amag, s[3] / GYR_LSB_PER_DPS, s[4] / GYR_LSB_PER_DPS,
                   s[5] / GYR_LSB_PER_DPS);
        }
#else
        (void)print_div;
#endif

        // Always keep the last PRE_LEN samples
        memcpy(s_ring[ring_pos], s, sizeof(s));
        ring_pos = (ring_pos + 1) % PRE_LEN;

        switch (st) {
        case ST_IDLE:
            above = (fabsf(amag - 1.0f) > TRIG_G) ? above + 1 : 0;
            if (above >= TRIG_COUNT) {
                // Copy ring oldest-first: these are the first PRE_LEN samples
                for (int k = 0; k < PRE_LEN; k++) {
                    memcpy(s_window[k], s_ring[(ring_pos + k) % PRE_LEN], sizeof(s));
                }
                n = PRE_LEN;
                st = ST_CAPTURE;
            }
            break;
        case ST_CAPTURE:
            memcpy(s_window[n++], s, sizeof(s));
            if (n >= WIN_LEN) {
                send_window();
                cooldown = COOLDOWN_SAMPLES;
                st = ST_COOLDOWN;
            }
            break;
        case ST_COOLDOWN:
            if (--cooldown <= 0) {
                above = 0;
                st = ST_IDLE;
            }
            break;
        }
    }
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
    led_flash(20, 20, 20, 300);                           // white blink = booted
    mpu_init();

#if CONFIG_WAND_IMU_ONLY
    ESP_LOGI(TAG, "TEST MODE: IMU only, no Wi-Fi. Wave the wand to test the trigger.");
#else
    wifi_init();
    mqtt_init();
#endif

    xTaskCreatePinnedToCore(sample_task, "sample", 4096, NULL, 5, NULL, 1);
}
