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
 *   3. position task: filters each anchor's ranges (median + EMA), applies
 *      calibration, solves the position (ips_solver.c) and prints it.
 *
 * Only the position task prints RNG/POS lines, so lines never interleave.
 *
 * API usage checked against the ESP-IDF v6.1 headers (esp_wifi.h,
 * esp_wifi_types_generic.h) and examples/wifi/ftm.
 *
 * Serial output (section 5.3):
 *   RNG,<t_ms>,<anchor_id>,<dist_cm>,<rtt_ps>,<rssi>,<frames>,<status>
 *   POS,<t_ms>,<method>,<x>,<y>,<z>,<sx>,<sy>,<sz>,<residual_m>,<n>,<flags>
 *   POS  x= 1.92 m  y= 2.41 m  z= 0.78 m  (+/- 0.40, 0.40, 1.10)  n=5  ok
 *
 * Written with AI assistance (Claude); reviewed and tested by the team.
 */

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
#include "nvs_flash.h"

#include "anchors_config.h"   /* generated from config/anchors.json */
#include "ips_filter.h"
#include "ips_solver.h"

#if !CONFIG_ESP_WIFI_FTM_ENABLE || !CONFIG_ESP_WIFI_FTM_INITIATOR_SUPPORT
#error "FTM initiator is disabled: set CONFIG_ESP_WIFI_FTM_ENABLE=y and CONFIG_ESP_WIFI_FTM_INITIATOR_SUPPORT=y (see sdkconfig.defaults)"
#endif

#if IPS_NUM_ANCHORS > IPS_MAX_ANCHORS
#error "config/anchors.json lists more anchors than IPS_MAX_ANCHORS"
#endif

#define OUT_CSV   (CONFIG_IPS_OUTPUT_BOTH || CONFIG_IPS_OUTPUT_CSV)
#define OUT_HUMAN (CONFIG_IPS_OUTPUT_BOTH || CONFIG_IPS_OUTPUT_HUMAN)

#define FTM_DONE_BIT        BIT0
#define MAX_SCAN_RECORDS    32
#define MAX_FTM_ENTRIES     64      /* largest frame count the API allows */
#define QUEUE_LEN           32
#define RANGING_STACK       4096
#define POSITION_STACK      6144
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
} msg_kind_t;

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

static ips_filter_t s_dist_filter[IPS_NUM_ANCHORS];  /* meters */
static ips_filter_t s_rssi_filter[IPS_NUM_ANCHORS];  /* dBm */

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

/* Collects the anchors with a fresh filtered value from `filt` into pos/d,
 * with d converted by `to_dist`. Returns the count. */
typedef double (*to_dist_fn)(int idx, double filtered);

static double dist_from_ftm(int idx, double filtered_m)
{
    return IPS_ANCHORS[idx].cal_a * filtered_m + IPS_ANCHORS[idx].cal_b_m;
}

static double dist_from_rssi(int idx, double filtered_dbm)
{
    return ips_rssi_to_dist(filtered_dbm, IPS_ANCHORS[idx].rssi_p0_dbm,
                            IPS_ANCHORS[idx].rssi_n);
}

static int collect(const ips_filter_t filt[], int64_t t_ms, to_dist_fn to_dist,
                   double pos[][3], double d[])
{
    int n = 0;
    for (int i = 0; i < IPS_NUM_ANCHORS; i++) {
        if (!ips_filter_fresh(&filt[i], t_ms, CONFIG_IPS_STALE_MS)) continue;
        const double di = to_dist(i, filt[i].ema);
        if (!(di >= 0.0)) continue;   /* also rejects NaN */
        pos[n][0] = IPS_ANCHORS[i].x;
        pos[n][1] = IPS_ANCHORS[i].y;
        pos[n][2] = IPS_ANCHORS[i].z;
        d[n] = di;
        n++;
    }
    return n;
}

static void solve_and_print(int64_t t_ms)
{
    const ips_solver_cfg_t cfg = {
        .room = {IPS_ROOM_X, IPS_ROOM_Y, IPS_ROOM_Z},
        .max_iter = CONFIG_IPS_GN_MAX_ITER,
        .cond_max = CONFIG_IPS_COND_MAX,
    };
    const double sigma_r = CONFIG_IPS_SIGMA_R_CM / 100.0;
    const double z_assumed = CONFIG_IPS_Z_ASSUMED_CM / 100.0;
    double pos[IPS_MAX_ANCHORS][3], d[IPS_MAX_ANCHORS];
    ips_fix_t fix;

    int n = collect(s_dist_filter, t_ms, dist_from_ftm, pos, d);
    ips_solve_3d(&cfg, n, (const double (*)[3])pos, d, sigma_r, z_assumed, &fix);
    print_pos(t_ms, "ftm3d", &fix);

#if CONFIG_IPS_METHOD_FIXEDZ
    ips_solve_fixedz(&cfg, n, (const double (*)[3])pos, d, sigma_r, z_assumed, &fix);
    print_pos(t_ms, "fixedz", &fix);
#endif

#if CONFIG_IPS_METHOD_RSSI
    n = collect(s_rssi_filter, t_ms, dist_from_rssi, pos, d);
    ips_solve_3d(&cfg, n, (const double (*)[3])pos, d,
                 CONFIG_IPS_RSSI_SIGMA_CM / 100.0, z_assumed, &fix);
    print_pos(t_ms, "rssi", &fix);
#endif
}

static void position_task(void *arg)
{
    const double alpha = CONFIG_IPS_EMA_ALPHA_PCT / 100.0;
    for (int i = 0; i < IPS_NUM_ANCHORS; i++) {
        ips_filter_reset(&s_dist_filter[i]);
        ips_filter_reset(&s_rssi_filter[i]);
    }
    for (;;) {
        range_msg_t m;
        if (xQueueReceive(s_queue, &m, portMAX_DELAY) != pdTRUE) continue;

        if (m.kind == MSG_ROUND_END) {
            solve_and_print(m.t_ms);
            continue;
        }
        print_rng(&m);
        if (strcmp(m.status, "ok") == 0) {
            ips_filter_add(&s_dist_filter[m.idx], m.dist_cm / 100.0, m.t_ms,
                           alpha, CONFIG_IPS_STALE_MS);
            if (m.has_rssi) {
                ips_filter_add(&s_rssi_filter[m.idx], (double)m.rssi, m.t_ms,
                               alpha, CONFIG_IPS_STALE_MS);
            }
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
    esp_log_level_set("wifi", ESP_LOG_WARN);

    s_ftm_events = xEventGroupCreate();
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(range_msg_t));
    if (!s_ftm_events || !s_queue) {
        ESP_LOGE(TAG, "out of memory at startup");
        abort();
    }

    wifi_init_station();
    ESP_LOGI(TAG, "mobile up: %d anchors configured, room %.2f x %.2f x %.2f m, "
                  "channel %d, %d FTM frames",
             IPS_NUM_ANCHORS, IPS_ROOM_X, IPS_ROOM_Y, IPS_ROOM_Z,
             CONFIG_IPS_WIFI_CHANNEL, CONFIG_IPS_FTM_FRAMES);

    const int known = scan_for_anchors();
    ESP_LOGI(TAG, "first scan: %d of %d anchors found", known < 0 ? 0 : known,
             IPS_NUM_ANCHORS);
    warn_missing_anchors();

    /* Position task first and at a higher priority, so the queue drains. */
    xTaskCreate(position_task, "ips_position", POSITION_STACK, NULL, 6, NULL);
    xTaskCreate(ranging_task, "ips_ranging", RANGING_STACK, NULL, 5, NULL);
}
