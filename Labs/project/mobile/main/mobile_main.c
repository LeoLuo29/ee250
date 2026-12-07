/*
 * IPS mobile firmware (engineering prompt, section 5.2).
 *
 * The mobile ESP32-S3 is a WiFi station that never joins a network. It:
 *   1. scans the anchors' channel for SSIDs "IPS_ANCHOR_<id>" and matches
 *      each to its (x, y, z) in anchors_config.h (generated from
 *      config/anchors.json);
 *   2. ranging task: runs one FTM (802.11mc Fine Timing Measurement) session
 *      per anchor in turn. The radio hardware timestamps the round trip, so
 *      the two boards' clocks don't need to agree;
 *   3. position task: after every range, runs the pipeline (ips_pipeline.c):
 *      per-anchor median + EMA, calibration, solve with blocked-anchor
 *      rejection, alpha-beta tracker; prints the result at the output rate:
 *        measured  : solve and print on new ranges, at most <rate> times/s
 *                    (the radio's ~14.6 ranges/s is the real upper limit);
 *        predicted : print on a <rate> Hz timer; between ranges, the last
 *                    fix moved along the tracker's velocity (flag PREDICTED
 *                    when no range arrived since the last output);
 *   4. command task: reads lines from the USB port (the visualizer's
 *      controls): RATE,<4..40>  MODE,measured|predicted  DELTA,RESET  CFG?
 *      The position task applies them, keeps them in flash (NVS) and
 *      answers CFG,<rate_hz>,<mode>.
 *
 * Only the position task prints RNG/POS/CFG lines, so lines never interleave.
 *
 * API usage checked against the ESP-IDF v6.1 headers (esp_wifi.h,
 * esp_wifi_types_generic.h) and examples/wifi/ftm.
 *
 * Serial output (section 5.3):
 *   RNG,<t_ms>,<anchor_id>,<dist_cm>,<rtt_ps>,<rssi>,<frames>,<status>
 *   POS,<t_ms>,<method>,<x>,<y>,<z>,<sx>,<sy>,<sz>,<residual_m>,<n>,<flags>
 *   POS  x= 1.92 m  y= 2.41 m  z= 0.78 m  (+/- 0.40, 0.40, 1.10)  n=5  ok
 *   CFG,<rate_hz>,<measured|predicted>
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "anchors_config.h"   /* generated from config/anchors.json */
#include "ips_pipeline.h"

#if !CONFIG_ESP_WIFI_FTM_ENABLE || !CONFIG_ESP_WIFI_FTM_INITIATOR_SUPPORT
#error "FTM initiator is disabled: set CONFIG_ESP_WIFI_FTM_ENABLE=y and CONFIG_ESP_WIFI_FTM_INITIATOR_SUPPORT=y (see sdkconfig.defaults)"
#endif

#if IPS_NUM_ANCHORS > IPS_MAX_ANCHORS
#error "config/anchors.json lists more anchors than IPS_MAX_ANCHORS"
#endif

#define OUT_CSV   (CONFIG_IPS_OUTPUT_BOTH || CONFIG_IPS_OUTPUT_CSV)
#define OUT_HUMAN (CONFIG_IPS_OUTPUT_BOTH || CONFIG_IPS_OUTPUT_HUMAN)

/* A Kconfig bool that is off is left undefined, not 0: turn the ones used in
 * C expressions into 0/1. */
#if CONFIG_IPS_SOLVE_EVERY_RANGE
#define SOLVE_EVERY_RANGE 1
#else
#define SOLVE_EVERY_RANGE 0
#endif
#if CONFIG_IPS_WIFI_DRIVER_LOGS
#define WIFI_DRIVER_LOGS 1
#else
#define WIFI_DRIVER_LOGS 0
#endif
#if CONFIG_IPS_METHOD_FIXEDZ
#define METHOD_FIXEDZ true
#else
#define METHOD_FIXEDZ false
#endif
#if CONFIG_IPS_METHOD_RSSI
#define METHOD_RSSI true
#else
#define METHOD_RSSI false
#endif
#if CONFIG_IPS_METHOD_DELTA
#define METHOD_DELTA true
#define DELTA_START_X_CM CONFIG_IPS_DELTA_START_X_CM
#define DELTA_START_Y_CM CONFIG_IPS_DELTA_START_Y_CM
#define DELTA_START_Z_CM CONFIG_IPS_DELTA_START_Z_CM
#define DELTA_SMOOTH_MS CONFIG_IPS_DELTA_SMOOTH_MS
#else
#define METHOD_DELTA false
#define DELTA_START_X_CM (-1)
#define DELTA_START_Y_CM (-1)
#define DELTA_START_Z_CM (-1)
#define DELTA_SMOOTH_MS 0
#endif

#ifdef CONFIG_IPS_RATE_HZ
#define DEFAULT_RATE_HZ CONFIG_IPS_RATE_HZ
#else
#define DEFAULT_RATE_HZ 14   /* per-round mode: the rate isn't used */
#endif
#if CONFIG_IPS_MODE_PREDICTED
#define DEFAULT_MODE MODE_PREDICTED
#else
#define DEFAULT_MODE MODE_MEASURED
#endif

#define FTM_DONE_BIT        BIT0
#define MAX_SCAN_RECORDS    32
#define MAX_FTM_ENTRIES     64      /* largest frame count the API allows */
#define QUEUE_LEN           32
#define RANGING_STACK       4096
#define POSITION_STACK      6144
#define COMMAND_STACK       3072
#define RATE_MIN_HZ         4
#define RATE_MAX_HZ         40
/* Predicted mode never moves a fix further ahead than this past the last
 * solve, so a mobile that lost every anchor doesn't drift away. */
#define PREDICT_MAX_AHEAD_MS 250
#define NVS_NAMESPACE       "ips"
/* After cancelling a timed-out session, give the driver this long to send
 * its "user terminated" report so it doesn't land in the next session. */
#define FTM_CANCEL_SETTLE_MS 100

static const char *TAG = "ips_mobile";

/* ------------------------------------------------------------------------ */
/* Shared state                                                              */
/* ------------------------------------------------------------------------ */

/* Index into IPS_ANCHORS[] of each anchor found by the last scan. */
typedef struct {
    bool found;
    uint8_t bssid[6];
    uint8_t channel;
    int fails_in_a_row;
} anchor_link_t;

typedef enum {
    MSG_RANGE,      /* one FTM session finished (successfully or not) */
    MSG_ROUND_END,  /* every found anchor has been tried once: solve now */
    MSG_TICK,       /* predicted mode: output timer fired */
    MSG_CONFIG,     /* a command from the USB port (rate, mode or query) */
} msg_kind_t;

typedef enum { MODE_MEASURED = 0, MODE_PREDICTED = 1 } out_mode_t;

typedef struct {
    msg_kind_t kind;
    int idx;            /* index into IPS_ANCHORS[] */
    int64_t t_ms;
    const char *status; /* "ok", "noresp", ... (string literal) */
    int32_t dist_cm;    /* -1 if unknown */
    int64_t rtt_ps;     /* -1 if unknown */
    int rssi;           /* valid if has_rssi */
    bool has_rssi;
    int frames;         /* valid FTM frames in the report */
    /* MSG_CONFIG only: */
    int cfg_rate_hz;    /* new rate, or 0 = unchanged */
    int cfg_mode;       /* new out_mode_t, or -1 = unchanged */
    bool cfg_reset_delta; /* put the delta method (yellow) back at its start */
    bool cfg_bad;       /* the command didn't parse */
} range_msg_t;

static anchor_link_t s_links[IPS_NUM_ANCHORS];
static QueueHandle_t s_queue;
static EventGroupHandle_t s_ftm_events;

/* Filled by the WiFi event handler, read by the ranging task after
 * FTM_DONE_BIT is set (the event group orders the two). */
static wifi_event_ftm_report_t s_report;

static wifi_ftm_report_entry_t s_entries[MAX_FTM_ENTRIES];
static wifi_ap_record_t s_scan_records[MAX_SCAN_RECORDS];

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static int anchor_index_by_id(int id)
{
    for (int i = 0; i < IPS_NUM_ANCHORS; i++) {
        if (IPS_ANCHORS[i].id == id) return i;
    }
    return -1;
}

/* ------------------------------------------------------------------------ */
/* WiFi                                                                      */
/* ------------------------------------------------------------------------ */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_FTM_REPORT) {
        memcpy(&s_report, data, sizeof(s_report));
        xEventGroupSetBits(s_ftm_events, FTM_DONE_BIT);
    }
}

static void wifi_init_station(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_FTM_REPORT, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_country_code(CONFIG_IPS_COUNTRY_CODE, false));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* Power save would make the radio sleep between sessions. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

/* SSID "IPS_ANCHOR_<id>" -> id, or -1 if it isn't an anchor. */
static int parse_anchor_id(const char *ssid)
{
    const size_t plen = strlen(CONFIG_IPS_SSID_PREFIX);
    if (strncmp(ssid, CONFIG_IPS_SSID_PREFIX, plen) != 0) return -1;
    const char *num = ssid + plen;
    if (*num == '\0') return -1;
    char *end = NULL;
    const long id = strtol(num, &end, 10);
    if (*end != '\0' || id < 0 || id > 255) return -1;
    return (int)id;
}

/* Scans the anchors' channel and updates s_links. Returns how many
 * configured anchors are now known. */
static int scan_for_anchors(void)
{
    wifi_scan_config_t sc = {
        .channel = CONFIG_IPS_WIFI_CHANNEL,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = { .active = { .min = 60, .max = 120 } },
    };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        ESP_LOGW(TAG, "scan failed to start");
        return -1;
    }
    uint16_t n = MAX_SCAN_RECORDS;
    if (esp_wifi_scan_get_ap_records(&n, s_scan_records) != ESP_OK) {
        esp_wifi_clear_ap_list();
        return -1;
    }

    int known = 0;
    for (uint16_t r = 0; r < n; r++) {
        const wifi_ap_record_t *rec = &s_scan_records[r];
        const int id = parse_anchor_id((const char *)rec->ssid);
        if (id < 0) continue;
        const int idx = anchor_index_by_id(id);
        if (idx < 0) {
            ESP_LOGW(TAG, "found %s, but anchor %d is not in config/anchors.json",
                     (const char *)rec->ssid, id);
            continue;
        }
        if (!rec->ftm_responder) {
            ESP_LOGW(TAG, "%s does not advertise FTM responder; is it running the "
                          "station firmware?", (const char *)rec->ssid);
            continue;
        }
        char mac[18];
        snprintf(mac, sizeof(mac), MACSTR, MAC2STR(rec->bssid));
        if (IPS_ANCHORS[idx].bssid[0] != '\0' &&
            strcasecmp(IPS_ANCHORS[idx].bssid, mac) != 0) {
            ESP_LOGW(TAG, "anchor %d: BSSID %s differs from anchors.json (%s); using it anyway",
                     id, mac, IPS_ANCHORS[idx].bssid);
        }
        anchor_link_t *l = &s_links[idx];
        if (!l->found) {
            ESP_LOGI(TAG, "anchor %d found: %s, rssi %d dBm, channel %u",
                     id, mac, rec->rssi, rec->primary);
        }
        l->found = true;
        memcpy(l->bssid, rec->bssid, sizeof(l->bssid));
        l->channel = rec->primary;
        l->fails_in_a_row = 0;
    }

    for (int i = 0; i < IPS_NUM_ANCHORS; i++) {
        if (s_links[i].found) known++;
    }
    return known;
}

static void warn_missing_anchors(void)
{
    char list[64] = "";
    size_t used = 0;
    for (int i = 0; i < IPS_NUM_ANCHORS; i++) {
        if (s_links[i].found) continue;
        const int w = snprintf(list + used, sizeof(list) - used, "%s%d",
                               used ? "," : "", IPS_ANCHORS[i].id);
        if (w < 0 || (size_t)w >= sizeof(list) - used) break;
        used += (size_t)w;
    }
    if (used) ESP_LOGW(TAG, "configured anchors not found yet: %s", list);
}

/* ------------------------------------------------------------------------ */
/* Ranging task                                                              */
/* ------------------------------------------------------------------------ */

static const char *ftm_status_name(wifi_ftm_status_t st)
{
    switch (st) {
    case FTM_STATUS_SUCCESS:       return "ok";
    case FTM_STATUS_UNSUPPORTED:   return "unsupported";
    case FTM_STATUS_CONF_REJECTED: return "rejected";
    case FTM_STATUS_NO_RESPONSE:   return "noresp";
    case FTM_STATUS_FAIL:          return "fail";
    case FTM_STATUS_NO_VALID_MSMT: return "novalid";
    case FTM_STATUS_USER_TERM:     return "cancelled";
    default:                       return "unknown";
    }
}

/* One FTM session with anchor idx. Fills msg; returns true on a usable range. */
static bool range_one(int idx, range_msg_t *msg)
{
    const anchor_link_t *l = &s_links[idx];
    wifi_ftm_initiator_cfg_t cfg = {
        .channel = l->channel,
        .frm_count = CONFIG_IPS_FTM_FRAMES,
        .burst_period = CONFIG_IPS_FTM_BURST_PERIOD,
    };
    memcpy(cfg.resp_mac, l->bssid, sizeof(cfg.resp_mac));

    *msg = (range_msg_t){
        .kind = MSG_RANGE, .idx = idx, .status = "error",
        .dist_cm = -1, .rtt_ps = -1, .has_rssi = false, .frames = 0,
    };

    xEventGroupClearBits(s_ftm_events, FTM_DONE_BIT);
    if (esp_wifi_ftm_initiate_session(&cfg) != ESP_OK) {
        msg->t_ms = now_ms();
        msg->status = "start_fail";
        return false;
    }

    const EventBits_t bits = xEventGroupWaitBits(
        s_ftm_events, FTM_DONE_BIT, pdTRUE, pdFALSE,
        pdMS_TO_TICKS(CONFIG_IPS_FTM_TIMEOUT_MS));
    msg->t_ms = now_ms();

    if (!(bits & FTM_DONE_BIT)) {
        esp_wifi_ftm_end_session();
        vTaskDelay(pdMS_TO_TICKS(FTM_CANCEL_SETTLE_MS));
        xEventGroupClearBits(s_ftm_events, FTM_DONE_BIT);
        esp_wifi_ftm_get_report(NULL, 0);   /* free any report the driver kept */
        msg->status = "timeout";
        return false;
    }

    const wifi_event_ftm_report_t rep = s_report;
    if (memcmp(rep.peer_mac, l->bssid, sizeof(rep.peer_mac)) != 0) {
        /* A late report from an earlier session: count it as a failure. */
        esp_wifi_ftm_get_report(NULL, 0);
        msg->status = "stale_report";
        return false;
    }

    /* Per-frame entries: count valid frames and average their RSSI. Fetching
     * the report also frees the driver's copy (esp_wifi.h). */
    const uint8_t n_entries = rep.ftm_report_num_entries < MAX_FTM_ENTRIES
                                  ? rep.ftm_report_num_entries : MAX_FTM_ENTRIES;
    if (n_entries > 0 && esp_wifi_ftm_get_report(s_entries, n_entries) == ESP_OK) {
        int rssi_sum = 0, rssi_n = 0;
        for (int i = 0; i < n_entries; i++) {
            if (s_entries[i].rtt != UINT32_MAX) msg->frames++;
            rssi_sum += s_entries[i].rssi;
            rssi_n++;
        }
        if (rssi_n > 0) {
            msg->rssi = (int)lroundf((float)rssi_sum / (float)rssi_n);
            msg->has_rssi = true;
        }
    } else {
        esp_wifi_ftm_get_report(NULL, 0);
    }

    msg->status = ftm_status_name(rep.status);
    if (rep.status != FTM_STATUS_SUCCESS) return false;

    msg->dist_cm = (int32_t)rep.dist_est;
    msg->rtt_ps = (int64_t)rep.rtt_est * 1000;   /* rtt_est is in ns */
    if (rep.dist_est > CONFIG_IPS_FTM_MAX_RANGE_CM) {
        msg->status = "range_bad";
        return false;
    }
    return true;
}

static void ranging_task(void *arg)
{
    int64_t last_scan_ms = now_ms();
    for (;;) {
        bool any = false;
        bool all_found = true;
        for (int i = 0; i < IPS_NUM_ANCHORS; i++) {
            anchor_link_t *l = &s_links[i];
            if (!l->found) { all_found = false; continue; }
            any = true;

            range_msg_t msg;
            if (range_one(i, &msg)) {
                l->fails_in_a_row = 0;
            } else if (++l->fails_in_a_row >= CONFIG_IPS_DROP_AFTER_FAILS) {
                ESP_LOGW(TAG, "anchor %d: %d failed sessions in a row (last: %s); "
                              "dropping it until the next scan",
                         IPS_ANCHORS[i].id, l->fails_in_a_row, msg.status);
                l->found = false;
            }
            xQueueSend(s_queue, &msg, portMAX_DELAY);
        }

        if (any) {
            const range_msg_t end = { .kind = MSG_ROUND_END, .t_ms = now_ms() };
            xQueueSend(s_queue, &end, portMAX_DELAY);
        } else {
            vTaskDelay(pdMS_TO_TICKS(500));   /* nothing to range: don't spin */
        }

        if ((!all_found || !any) &&
            now_ms() - last_scan_ms >= (int64_t)CONFIG_IPS_RESCAN_PERIOD_S * 1000) {
            scan_for_anchors();
            warn_missing_anchors();
            last_scan_ms = now_ms();
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Position task                                                             */
/* ------------------------------------------------------------------------ */

static ips_pipeline_t s_pipe;   /* filters, solver, tracker (ips_pipeline.c) */

/* Output rate and mode: owned by the position task (set through MSG_CONFIG). */
static int s_rate_hz = DEFAULT_RATE_HZ;
static out_mode_t s_mode = DEFAULT_MODE;
static esp_timer_handle_t s_tick_timer;

static const char *mode_name(out_mode_t m)
{
    return m == MODE_PREDICTED ? "predicted" : "measured";
}

static void print_cfg(void)
{
    printf("CFG,%d,%s\n", s_rate_hz, mode_name(s_mode));
}

/* Rate and mode survive a reboot (NVS). Missing or invalid: Kconfig defaults. */
static void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t rate, mode;
    if (nvs_get_u8(h, "rate", &rate) == ESP_OK && rate >= RATE_MIN_HZ && rate <= RATE_MAX_HZ) {
        s_rate_hz = rate;
    }
    if (nvs_get_u8(h, "mode", &mode) == ESP_OK && mode <= MODE_PREDICTED) {
        s_mode = (out_mode_t)mode;
    }
    nvs_close(h);
}

static void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "rate", (uint8_t)s_rate_hz);
    nvs_set_u8(h, "mode", (uint8_t)s_mode);
    nvs_commit(h);
    nvs_close(h);
}

/* Measured mode: true at most s_rate_hz times per second, on the first range
 * at or after each due time. Due times advance by one period, so the average
 * is s_rate_hz when ranges come faster; when they come slower (the radio is
 * the limit), the next due time is only half a period away, so every range
 * is used. Mirrored by tools/ips_ref.SolveClock. */
static int64_t s_next_due_us;
static bool s_clock_started;

static void solve_clock_reset(void) { s_clock_started = false; }

static bool solve_due(int64_t t_ms)
{
    const int64_t t_us = t_ms * 1000;
    const int64_t period_us = 1000000 / s_rate_hz;
    if (s_clock_started && t_us < s_next_due_us) return false;
    const int64_t base = s_clock_started ? s_next_due_us : t_us;
    s_next_due_us = base + period_us;
    if (s_next_due_us < t_us + period_us / 2) s_next_due_us = t_us + period_us / 2;
    s_clock_started = true;
    return true;
}

/* Predicted mode: an esp_timer posts MSG_TICK at s_rate_hz (a FreeRTOS delay
 * only has 10 ms steps). If the queue is full the tick is skipped. */
static void tick_cb(void *arg)
{
    const range_msg_t tick = { .kind = MSG_TICK };
    xQueueSend(s_queue, &tick, 0);
}

static void apply_output_settings(void)
{
    esp_timer_stop(s_tick_timer);   /* ESP_ERR_INVALID_STATE if not running: fine */
    solve_clock_reset();
    if (SOLVE_EVERY_RANGE && s_mode == MODE_PREDICTED) {
        ESP_ERROR_CHECK(esp_timer_start_periodic(s_tick_timer, 1000000 / s_rate_hz));
    }
}

static void print_rng(const range_msg_t *m)
{
#if OUT_CSV
    char dist[16] = "", rtt[24] = "", rssi[8] = "";
    if (m->dist_cm >= 0) snprintf(dist, sizeof(dist), "%" PRId32, m->dist_cm);
    if (m->rtt_ps >= 0)  snprintf(rtt, sizeof(rtt), "%" PRId64, m->rtt_ps);
    if (m->has_rssi)     snprintf(rssi, sizeof(rssi), "%d", m->rssi);
    printf("RNG,%" PRId64 ",%d,%s,%s,%s,%d,%s\n", m->t_ms, IPS_ANCHORS[m->idx].id,
           dist, rtt, rssi, m->frames, m->status);
#endif
}

/* Formats v with 3 decimals, or "" if it is NaN (unknown). */
static const char *num3(char *buf, size_t len, double v)
{
    if (isnan(v)) { buf[0] = '\0'; return buf; }
    snprintf(buf, len, "%.3f", v);
    return buf;
}

static void print_pos(int64_t t_ms, const char *method, const ips_fix_t *f)
{
    char flags[64];
    ips_flags_str(f->flags, flags, sizeof(flags));
#if OUT_CSV
    char b[8][16];
    printf("POS,%" PRId64 ",%s,%s,%s,%s,%s,%s,%s,%s,%d,%s\n", t_ms, method,
           num3(b[0], 16, f->p[0]), num3(b[1], 16, f->p[1]), num3(b[2], 16, f->p[2]),
           num3(b[3], 16, f->s[0]), num3(b[4], 16, f->s[1]), num3(b[5], 16, f->s[2]),
           num3(b[6], 16, f->residual_m), f->n, flags);
#endif
#if OUT_HUMAN
    if (strcmp(method, "ftm3d") == 0) {
        printf("POS  x=%5.2f m  y=%5.2f m  z=%5.2f m  (+/- %.2f, %.2f, %.2f)  n=%d  %s\n",
               f->p[0], f->p[1], f->p[2], f->s[0], f->s[1], f->s[2], f->n,
               flags[0] ? flags : "ok");
    }
#endif
}

static void pipeline_init(void)
{
    const ips_pipeline_cfg_t cfg = {
        .solver = {
            .room = {IPS_ROOM_X, IPS_ROOM_Y, IPS_ROOM_Z},
            .max_iter = CONFIG_IPS_GN_MAX_ITER,
            .cond_max = CONFIG_IPS_COND_MAX,
        },
        .median_len = CONFIG_IPS_MEDIAN_LEN,
        .ema_tau_ms = CONFIG_IPS_EMA_TAU_MS,
        .stale_ms = CONFIG_IPS_STALE_MS,
        .sigma_r_m = CONFIG_IPS_SIGMA_R_CM / 100.0,
        .rssi_sigma_m = CONFIG_IPS_RSSI_SIGMA_CM / 100.0,
        .z_assumed_m = CONFIG_IPS_Z_ASSUMED_CM / 100.0,
        .nlos_max_drop = CONFIG_IPS_NLOS_MAX_DROP,
        .nlos_resid_m = CONFIG_IPS_NLOS_RESIDUAL_CM / 100.0,
#if CONFIG_IPS_TRACK_ENABLE
        .track = true,
        .tracker = {
            .tau_ms = CONFIG_IPS_TRACK_TAU_MS,
            .max_speed_mps = CONFIG_IPS_TRACK_MAX_SPEED_CMPS / 100.0,
            .reset_after_ms = CONFIG_IPS_TRACK_RESET_MS,
        },
#else
        .track = false,
        /* Still used by the delta method's own smoothing. */
        .tracker = { .max_speed_mps = 2.5, .reset_after_ms = 2000 },
#endif
        .method_fixedz = METHOD_FIXEDZ,
        .method_rssi = METHOD_RSSI,
        .method_delta = METHOD_DELTA,
        .delta_start = {
            DELTA_START_X_CM >= 0 ? DELTA_START_X_CM / 100.0 : IPS_ROOM_X / 2.0,
            DELTA_START_Y_CM >= 0 ? DELTA_START_Y_CM / 100.0 : IPS_ROOM_Y / 2.0,
            DELTA_START_Z_CM >= 0 ? DELTA_START_Z_CM / 100.0 : CONFIG_IPS_Z_ASSUMED_CM / 100.0,
        },
        .delta_smooth_ms = DELTA_SMOOTH_MS,
    };
    ips_pipeline_init(&s_pipe, &cfg, IPS_ANCHORS, IPS_NUM_ANCHORS);
}

static void solve_and_print(int64_t t_ms)
{
    ips_pos_t out[IPS_NUM_METHODS];
    const int n = ips_pipeline_solve(&s_pipe, t_ms, out);
    for (int i = 0; i < n; i++) print_pos(t_ms, out[i].method, &out[i].fix);
}

static void handle_config(const range_msg_t *m)
{
    if (m->cfg_bad) {
        ESP_LOGW(TAG, "unknown command; use RATE,<%d..%d>  MODE,measured|predicted  "
                      "DELTA,RESET  CFG?", RATE_MIN_HZ, RATE_MAX_HZ);
    } else if (m->cfg_reset_delta) {
        ips_pipeline_delta_reset(&s_pipe);
        ESP_LOGI(TAG, "delta method (yellow) reset to its start point");
    } else if (m->cfg_rate_hz || m->cfg_mode >= 0) {
        if (m->cfg_rate_hz) s_rate_hz = m->cfg_rate_hz;
        if (m->cfg_mode >= 0) s_mode = (out_mode_t)m->cfg_mode;
        apply_output_settings();
        settings_save();
    }
    print_cfg();   /* every command is answered with the current settings */
}

static void position_task(void *arg)
{
    print_cfg();
    bool fresh = false;   /* predicted mode: a range arrived since the last output */
    for (;;) {
        range_msg_t m;
        if (xQueueReceive(s_queue, &m, portMAX_DELAY) != pdTRUE) continue;

        switch (m.kind) {
        case MSG_CONFIG:
            handle_config(&m);
            continue;
        case MSG_TICK: {
            if (s_mode != MODE_PREDICTED) continue;   /* a tick left over from a switch */
            const int64_t t = now_ms();
            ips_pos_t out[IPS_NUM_METHODS];
            const int n = ips_pipeline_predict(&s_pipe, t, PREDICT_MAX_AHEAD_MS, out);
            for (int i = 0; i < n; i++) {
                if (!fresh) out[i].fix.flags |= IPS_FLAG_PREDICTED;
                print_pos(t, out[i].method, &out[i].fix);
            }
            fresh = false;
            continue;
        }
        case MSG_ROUND_END:
            /* Every found anchor was tried once. In per-range mode the
             * position is updated as the ranges come in instead. */
            if (!SOLVE_EVERY_RANGE) solve_and_print(m.t_ms);
            continue;
        case MSG_RANGE:
            break;
        }

        print_rng(&m);
        if (strcmp(m.status, "ok") == 0) {
            ips_pipeline_add_range(&s_pipe, m.idx, m.t_ms, m.dist_cm / 100.0,
                                   m.has_rssi, (double)m.rssi);
        }
        if (!SOLVE_EVERY_RANGE) continue;
        if (s_mode == MODE_PREDICTED) {
            /* Feed the tracker now; the timer prints. */
            ips_pos_t out[IPS_NUM_METHODS];
            ips_pipeline_solve(&s_pipe, m.t_ms, out);
            fresh = true;
        } else if (solve_due(m.t_ms)) {
            solve_and_print(m.t_ms);
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Command task (USB port)                                                   */
/* ------------------------------------------------------------------------ */

/* "RATE,20", "MODE,predicted", "CFG?" (case-insensitive) -> msg. */
static void parse_command(char *line, range_msg_t *msg)
{
    *msg = (range_msg_t){ .kind = MSG_CONFIG, .cfg_rate_hz = 0, .cfg_mode = -1 };
    for (char *c = line; *c; c++) *c = (char)toupper((unsigned char)*c);
    if (strcmp(line, "CFG?") == 0) return;
    if (strncmp(line, "RATE,", 5) == 0) {
        char *end = NULL;
        const long hz = strtol(line + 5, &end, 10);
        if (end != line + 5 && *end == '\0' && hz >= RATE_MIN_HZ && hz <= RATE_MAX_HZ) {
            msg->cfg_rate_hz = (int)hz;
            return;
        }
    } else if (strcmp(line, "MODE,MEASURED") == 0) {
        msg->cfg_mode = MODE_MEASURED;
        return;
    } else if (strcmp(line, "MODE,PREDICTED") == 0) {
        msg->cfg_mode = MODE_PREDICTED;
        return;
    } else if (strcmp(line, "DELTA,RESET") == 0) {
        msg->cfg_reset_delta = true;
        return;
    }
    msg->cfg_bad = true;
}

static void command_task(void *arg)
{
    char line[48];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        uint8_t buf[32];
        const int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), portMAX_DELAY);
        for (int i = 0; i < n; i++) {
            const char c = (char)buf[i];
            if (c != '\n' && c != '\r') {
                if (len < sizeof(line) - 1) line[len++] = c; else overflow = true;
                continue;
            }
            if (len == 0 && !overflow) continue;   /* blank line, or the \n of \r\n */
            line[len] = '\0';
            range_msg_t msg;
            parse_command(line, &msg);
            if (overflow) msg.cfg_bad = true;
            xQueueSend(s_queue, &msg, portMAX_DELAY);
            len = 0;
            overflow = false;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Startup                                                                   */
/* ------------------------------------------------------------------------ */

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();   /* WiFi stores PHY calibration in NVS */
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    /* The WiFi driver logs 3 lines per FTM session at warning level. At ~10
     * sessions/s that crowds the serial link, so hide them unless asked. */
    esp_log_level_set("wifi", WIFI_DRIVER_LOGS ? ESP_LOG_WARN : ESP_LOG_ERROR);
    pipeline_init();
    settings_load();

    /* Let the console read as well as write on the USB port: output goes
     * through the driver's buffer, input reaches command_task. */
    usb_serial_jtag_driver_config_t usj = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usj.tx_buffer_size = 4096;   /* a 40 Hz burst of POS lines fits */
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usj));
    usb_serial_jtag_vfs_use_driver();

    s_ftm_events = xEventGroupCreate();
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(range_msg_t));
    if (!s_ftm_events || !s_queue) {
        ESP_LOGE(TAG, "out of memory at startup");
        abort();
    }
    const esp_timer_create_args_t tick_args = { .callback = tick_cb, .name = "ips_tick" };
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &s_tick_timer));

    wifi_init_station();
    ESP_LOGI(TAG, "mobile up: %d anchors configured, room %.2f x %.2f x %.2f m, "
                  "channel %d, %d FTM frames",
             IPS_NUM_ANCHORS, IPS_ROOM_X, IPS_ROOM_Y, IPS_ROOM_Z,
             CONFIG_IPS_WIFI_CHANNEL, CONFIG_IPS_FTM_FRAMES);

    const int known = scan_for_anchors();
    ESP_LOGI(TAG, "first scan: %d of %d anchors found", known < 0 ? 0 : known,
             IPS_NUM_ANCHORS);
    warn_missing_anchors();
    ESP_LOGI(TAG, "output: %d Hz, %s (change with RATE,<%d..%d> / MODE,measured|predicted)",
             s_rate_hz, mode_name(s_mode), RATE_MIN_HZ, RATE_MAX_HZ);
    apply_output_settings();

    /* Position task first and at a higher priority, so the queue drains. */
    xTaskCreate(position_task, "ips_position", POSITION_STACK, NULL, 6, NULL);
    xTaskCreate(ranging_task, "ips_ranging", RANGING_STACK, NULL, 5, NULL);
    xTaskCreate(command_task, "ips_command", COMMAND_STACK, NULL, 4, NULL);
}
