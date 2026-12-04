/*
 * Type of one anchor's entry in the generated anchors_config.h.
 * The values come from config/anchors.json via tools/gen_config.py, which
 * the build runs automatically (see main/CMakeLists.txt).
 */
#ifndef IPS_ANCHOR_CFG_H
#define IPS_ANCHOR_CFG_H

typedef struct {
    int id;              /* the N in the anchor's SSID "IPS_ANCHOR_N" */
    const char *bssid;   /* "aa:bb:cc:dd:ee:ff", or "" if not recorded yet */
    double x, y, z;      /* position in meters */
    double cal_a;        /* range calibration: d_true = cal_a * d_meas + cal_b_m */
    double cal_b_m;
    double rssi_p0_dbm;  /* RSSI path-loss model: RSSI at 1 m ... */
    double rssi_n;       /* ... and path-loss exponent */
} ips_anchor_cfg_t;

#endif /* IPS_ANCHOR_CFG_H */
