# Station (anchor) firmware

Each anchor is an ESP32-S3 running a WiFi SoftAP with the **FTM responder**
enabled. The mobile ESP32-S3 measures the round-trip time to each anchor in
hardware (802.11mc Fine Timing Measurement). The mobile never joins the
anchor's network, because FTM works without connecting.

The anchor doesn't know its own coordinates. They live in
`config/anchors.json`, and the mobile looks them up by the anchor ID in the
SSID (`IPS_ANCHOR_2` is anchor 2).

Written and API-checked against **ESP-IDF v6.1** (`examples/wifi/ftm`).

## Files

| Path | Purpose |
|---|---|
| `main/station_main.c` | SoftAP + FTM responder, heartbeat output |
| `main/Kconfig.projbuild` | Settings under menuconfig → "IPS station (anchor)" |
| `sdkconfig.defaults` | Shared settings: target esp32s3, FTM enabled |
| `anchors/anchorN.defaults` | Per-anchor settings: ID and FTM offset |
| `flash_anchor.sh` | Builds and flashes one anchor with its own ID |

## Flash an anchor

In a terminal with ESP-IDF activated:

```bash
cd project/station
./flash_anchor.sh 0 <port> monitor     # anchor 0
./flash_anchor.sh 1 <port>             # anchor 1, and so on
```

`<port>` is the board's serial port, e.g. `/dev/cu.usbserial-*` or
`/dev/cu.usbmodem*` on macOS, or `/dev/ttyUSB0` or `/dev/ttyACM0` on Linux.
Each anchor builds into its own folder, `build/anchorN/`, so flashing a
different ID never mixes up settings. For a 6th anchor, copy
`anchors/anchor0.defaults` to `anchor5.defaults` and change the ID.

Settings shared by all anchors (channel, bandwidth, password) go in
`sdkconfig.defaults` or menuconfig defaults. Settings for one anchor go in its
`anchors/anchorN.defaults`. The script rebuilds an anchor's sdkconfig when
either file changes.

## Expected output

```
I (...) ips_station: Anchor 2 ready: SSID IPS_ANCHOR_2, BSSID 7c:df:a1:..., channel 6, 20 MHz, FTM responder on, offset 0 cm
ANCHOR,2,IPS_ANCHOR_2,7c:df:a1:xx:xx:xx,6,20,0
HB,2,5,0
HB,2,10,0
```

- `ANCHOR,<id>,<ssid>,<bssid>,<channel>,<bw_mhz>,<offset_cm>` is printed at
  boot and again once a minute. Record each anchor's BSSID in
  `config/anchors.json`.
- `HB,<id>,<uptime_s>,<stations_joined>` is the heartbeat. `stations_joined`
  should stay 0; FTM doesn't need anyone to join.

After flashing, an anchor only needs USB power (a wall adapter or power bank),
not a laptop.

## Test an anchor before the mobile firmware exists

Flash ESP-IDF's own FTM example onto a second ESP32-S3 and use it as the
initiator:

```bash
cp -r $IDF_PATH/examples/wifi/ftm ~/ftm_test && cd ~/ftm_test
idf.py set-target esp32s3 && idf.py -p <port> flash monitor
```

At the `ftm>` prompt:

```
scan                          # IPS_ANCHOR_0 should show [FTM Responder]
ftm -I -s IPS_ANCHOR_0        # one FTM session, prints the distance in cm
ftm -I -s IPS_ANCHOR_0 -c 64  # try 8/16/32/64 frames (milestone M1)
```

Repeat at 1, 2 and 3 m with a tape measure. That gives the first accuracy
numbers for milestone M1.

## Settings (menuconfig → "IPS station (anchor)")

| Setting | Default | Notes |
|---|---|---|
| `IPS_ANCHOR_ID` | 0 | Set per anchor in `anchors/anchorN.defaults` |
| `IPS_SSID_PREFIX` | `IPS_ANCHOR_` | Must match the mobile |
| `IPS_AP_PASSWORD` | `ips-anchor-0000` | WPA2, 8 to 63 characters; only keeps others from joining |
| `IPS_WIFI_CHANNEL` | 6 | Same on every anchor; 1 to 11 for country US |
| `IPS_COUNTRY_CODE` | US | |
| Bandwidth | 20 MHz | 40 MHz may time more finely; compare in M1 |
| `IPS_FTM_OFFSET_CM` | 0 | Keep 0; calibration is done on the mobile |
| `IPS_HEARTBEAT_PERIOD_S` | 5 | |
| `IPS_STATUS_LED_*` | off | Blinks (ID + 1) times per heartbeat; plain LEDs only, not the DevKitC's RGB LED |
