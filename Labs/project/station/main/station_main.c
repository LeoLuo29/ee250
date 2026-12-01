/*
 * IPS station (anchor) firmware.
 *
 * Each anchor runs a WiFi SoftAP with the FTM (802.11mc Fine Timing
 * Measurement) responder enabled. The mobile ESP32-S3 sends FTM requests to
 * it and measures the round-trip time in hardware. The mobile never joins
 * the anchor's network: FTM works without association.
 *
 * The anchor knows nothing about coordinates. Its (x, y, z) live in
 * config/anchors.json and are looked up by the mobile using the anchor ID in
 * the SSID (e.g. "IPS_ANCHOR_2" -> ID 2).
 *
 * API usage follows ESP-IDF v6.1 examples/wifi/ftm (checked against the
 * v6.1-beta1 headers).
 *
 * Serial output, besides normal ESP_LOG lines:
 *   ANCHOR,<id>,<ssid>,<bssid>,<channel>,<bw_mhz>,<offset_cm>
 *   HB,<id>,<uptime_s>,<stations_joined>
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#if CONFIG_IPS_STATUS_LED_ENABLED
#include "driver/gpio.h"
#endif

#if !CONFIG_ESP_WIFI_FTM_ENABLE || !CONFIG_ESP_WIFI_FTM_RESPONDER_SUPPORT
#error "FTM responder is disabled: set CONFIG_ESP_WIFI_FTM_ENABLE=y and CONFIG_ESP_WIFI_FTM_RESPONDER_SUPPORT=y (see sdkconfig.defaults)"
#endif

#if CONFIG_IPS_BANDWIDTH_40
#define IPS_BW          WIFI_BW40
#define IPS_BW_MHZ      40
#else
#define IPS_BW          WIFI_BW20
#define IPS_BW_MHZ      20
#endif

#define AP_STARTED_BIT      BIT0
#define AP_START_TIMEOUT_MS 5000

static const char *TAG = "ips_station";

static EventGroupHandle_t s_wifi_events;
static char s_ssid[33];
static uint8_t s_bssid[6];

/* ------------------------------------------------------------------------ */
/* Status LED (optional)                                                     */
/* ------------------------------------------------------------------------ */

#if CONFIG_IPS_STATUS_LED_ENABLED
#ifdef CONFIG_IPS_STATUS_LED_ACTIVE_HIGH
#define LED_LEVEL_ON  1
#define LED_LEVEL_OFF 0
#else
#define LED_LEVEL_ON  0
#define LED_LEVEL_OFF 1
#endif

static void led_init(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << CONFIG_IPS_STATUS_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    gpio_set_level(CONFIG_IPS_STATUS_LED_GPIO, LED_LEVEL_OFF);
}

/* Blink (ID + 1) times so anchors can be told apart by eye. */
static void led_blink_id(void)
{
    for (int i = 0; i <= CONFIG_IPS_ANCHOR_ID; i++) {
        gpio_set_level(CONFIG_IPS_STATUS_LED_GPIO, LED_LEVEL_ON);
        vTaskDelay(pdMS_TO_TICKS(120));
        gpio_set_level(CONFIG_IPS_STATUS_LED_GPIO, LED_LEVEL_OFF);
        vTaskDelay(pdMS_TO_TICKS(180));
    }
}
#else
static void led_init(void) {}
static void led_blink_id(void) {}
#endif

/* ------------------------------------------------------------------------ */
/* WiFi                                                                      */
/* ------------------------------------------------------------------------ */

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_AP_START:
        xEventGroupSetBits(s_wifi_events, AP_STARTED_BIT);
        break;
    case WIFI_EVENT_AP_STOP:
        xEventGroupClearBits(s_wifi_events, AP_STARTED_BIT);
        ESP_LOGW(TAG, "SoftAP stopped");
        break;
    case WIFI_EVENT_AP_STACONNECTED: {
        const wifi_event_ap_staconnected_t *e = data;
        /* Not an error, but unexpected: FTM does not need anyone to join. */
        ESP_LOGW(TAG, "station " MACSTR " joined the anchor AP", MAC2STR(e->mac));
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        const wifi_event_ap_stadisconnected_t *e = data;
        ESP_LOGI(TAG, "station " MACSTR " left the anchor AP", MAC2STR(e->mac));
        break;
    }
    default:
        break;
    }
}

static void check_config(void)
{
    const size_t pw_len = strlen(CONFIG_IPS_AP_PASSWORD);
    if (pw_len < 8 || pw_len > 63) {
        ESP_LOGE(TAG, "IPS_AP_PASSWORD must be 8 to 63 characters (got %u). "
                      "Fix it in menuconfig.", (unsigned)pw_len);
        abort();
    }
    const int n = snprintf(s_ssid, sizeof(s_ssid), "%s%d",
                           CONFIG_IPS_SSID_PREFIX, CONFIG_IPS_ANCHOR_ID);
    if (n <= 0 || n >= (int)sizeof(s_ssid)) {
        ESP_LOGE(TAG, "SSID prefix too long (an SSID is at most 32 bytes)");
        abort();
    }
}

/*
 * Same order as the ESP-IDF FTM example: start WiFi with no mode, switch to
 * AP, set protocol and bandwidth, then apply the AP config (which starts the
 * SoftAP because WiFi is already running).
 */
static void wifi_start_anchor_ap(void)
{
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_country_code(CONFIG_IPS_COUNTRY_CODE, false));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));

    /* 802.11n is required for 40 MHz; b/g/n is also the normal default. */
    wifi_protocols_t proto = {
        .ghz_2g = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N,
        .ghz_5g = 0,
    };
    ESP_ERROR_CHECK(esp_wifi_set_protocols(WIFI_IF_AP, &proto));
    wifi_bandwidths_t bws = { .ghz_2g = IPS_BW, .ghz_5g = 0 };
    ESP_ERROR_CHECK(esp_wifi_set_bandwidths(WIFI_IF_AP, &bws));

    wifi_config_t ap_cfg = { 0 };
    memcpy(ap_cfg.ap.ssid, s_ssid, strlen(s_ssid));
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ssid);
    strlcpy((char *)ap_cfg.ap.password, CONFIG_IPS_AP_PASSWORD,
            sizeof(ap_cfg.ap.password));
    ap_cfg.ap.channel = CONFIG_IPS_WIFI_CHANNEL;
    ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_cfg.ap.max_connection = 1;
    ap_cfg.ap.ftm_responder = true;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    const EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, AP_STARTED_BIT, pdFALSE, pdTRUE,
        pdMS_TO_TICKS(AP_START_TIMEOUT_MS));
    if (!(bits & AP_STARTED_BIT)) {
        ESP_LOGE(TAG, "SoftAP did not start within %d ms; restarting",
                 AP_START_TIMEOUT_MS);
        esp_restart();
    }

    /* Must be called in AP mode, before any FTM exchange (see esp_wifi.h). */
    const esp_err_t err = esp_wifi_ftm_resp_set_offset(CONFIG_IPS_FTM_OFFSET_CM);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_ftm_resp_set_offset(%d) failed: %s",
                 CONFIG_IPS_FTM_OFFSET_CM, esp_err_to_name(err));
    }

    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_AP, s_bssid));
}

/* ------------------------------------------------------------------------ */
/* Status output                                                             */
/* ------------------------------------------------------------------------ */

static void print_identity(void)
{
    printf("ANCHOR,%d,%s," MACSTR ",%d,%d,%d\n",
           CONFIG_IPS_ANCHOR_ID, s_ssid, MAC2STR(s_bssid),
           CONFIG_IPS_WIFI_CHANNEL, IPS_BW_MHZ, CONFIG_IPS_FTM_OFFSET_CM);
}

static int stations_joined(void)
{
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return -1;
    }
    return list.num;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();   /* WiFi stores PHY calibration in NVS */
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    esp_log_level_set("wifi", ESP_LOG_WARN);

    check_config();
    led_init();
    wifi_start_anchor_ap();

    ESP_LOGI(TAG, "Anchor %d ready: SSID %s, BSSID " MACSTR
                  ", channel %d, %d MHz, FTM responder on, offset %d cm",
             CONFIG_IPS_ANCHOR_ID, s_ssid, MAC2STR(s_bssid),
             CONFIG_IPS_WIFI_CHANNEL, IPS_BW_MHZ, CONFIG_IPS_FTM_OFFSET_CM);
    print_identity();

    /* Heartbeat: the anchor's real work happens inside the WiFi driver. */
    for (;;) {
        led_blink_id();
        const int64_t uptime_s = esp_timer_get_time() / 1000000;
        printf("HB,%d,%lld,%d\n", CONFIG_IPS_ANCHOR_ID,
               (long long)uptime_s, stations_joined());
        /* Repeat the identity line now and then, for monitors attached late. */
        if (uptime_s % 60 < CONFIG_IPS_HEARTBEAT_PERIOD_S) {
            print_identity();
        }
        vTaskDelay(pdMS_TO_TICKS(CONFIG_IPS_HEARTBEAT_PERIOD_S * 1000));
    }
}
