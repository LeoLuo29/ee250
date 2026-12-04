# Mobile firmware

The ESP32-S3 that moves around. It finds the anchors, measures its distance
to each one with **WiFi FTM** (Fine Timing Measurement, IEEE 802.11mc),
computes its own 3D position on the board, and prints everything over USB
serial for the visualizer.

Written and API-checked against **ESP-IDF v6.1** (`esp_wifi.h`,
`esp_wifi_types_generic.h`, `examples/wifi/ftm`). Builds with no warnings
under `-Wall -Wextra`.

## How it works

```
scan channel 6 for "IPS_ANCHOR_<id>"  ->  look up (x, y, z) by id in config/anchors.json
        |
ranging task (FreeRTOS)       one FTM session per anchor, round robin, never two at once
        |  queue (range_msg_t)
position task (FreeRTOS)      prints RNG line
                              -> median of last 5 -> EMA            (ips_filter.c)
                              -> calibration d = a * d_meas + b_m
                              -> after each round: solve + DOP     (ips_solver.c)
                              -> prints POS lines (ftm3d, fixedz, rssi)
```

- **ftm3d**: linear least-squares first guess, then Gauss-Newton on the true
  (nonlinear) range equations, clamped to the room. Needs at least 4 anchors.
- **fixedz**: assumes the mobile is at a fixed height (menuconfig, default
  0.75 m) and solves only x and y from at least 3 anchors. Shows how much x
  and y improve when z doesn't have to be estimated.
- **rssi**: the same 3D solver, but on distances from the RSSI path-loss
  model. This is the baseline that FTM should beat.
- **DOP** (dilution of precision): from the anchor geometry at the solution,
  predicts the 1-sigma error on each axis (`sx, sy, sz`).

Only the position task prints, so RNG/POS lines never get mixed together.

## Files

| Path | Purpose |
|---|---|
| `main/mobile_main.c` | WiFi, scan, ranging task, position task, output |
| `main/ips_solver.c/.h` | Solver + DOP. Pure C, also builds on a PC |
| `main/ips_filter.c/.h` | Median + EMA per anchor. Pure C |
| `main/ips_anchor_cfg.h` | Type of one entry in the generated anchor table |
| `main/CMakeLists.txt` | Also runs `tools/gen_config.py` (see below) |
| `main/Kconfig.projbuild` | Settings under menuconfig → "IPS mobile" |
| `test/solver_host.c` | Runs the C solver on a PC for the cross-check test |

## Anchor coordinates: `config/anchors.json` only

The build turns `config/anchors.json` into `anchors_config.h` inside the
build folder every time the JSON changes (`tools/gen_config.py`). There is no
header to edit by hand. To move an anchor: edit the JSON, rebuild, reflash
the mobile. The anchors themselves don't need reflashing.

To see what gets generated: `python3 tools/gen_config.py`.

## Build and flash

In a terminal with ESP-IDF activated:

```bash
cd project/mobile
idf.py set-target esp32s3        # first time only
idf.py build
idf.py -p <port> flash monitor   # or close monitor and use the visualizer
```

## Expected output

```
I (...) ips_mobile: mobile up: 5 anchors configured, room 5.00 x 4.00 x 2.70 m, channel 6, 16 FTM frames
I (...) ips_mobile: anchor 0 found: 7c:df:a1:.., rssi -48 dBm, channel 6
...
RNG,1573,0,347,23000,-49,14,ok
RNG,1637,1,531,35000,-52,15,ok
...
POS,1841,ftm3d,2.139,2.252,0.193,0.708,0.719,1.101,0.710,5,
POS  x= 2.14 m  y= 2.25 m  z= 0.19 m  (+/- 0.71, 0.72, 1.10)  n=5  ok
POS,1841,fixedz,2.096,2.299,0.750,0.642,0.628,,0.798,5,
POS,1841,rssi,...
```

RNG status values: `ok`, `noresp`, `timeout`, `novalid`, `rejected`,
`unsupported`, `fail`, `range_bad` (distance above the limit),
`start_fail`, `stale_report`. POS flags: `BAD_GEOMETRY`, `Z_CLAMPED`,
`XY_CLAMPED`, `FEW_ANCHORS`. An empty field means unknown.

## Settings (menuconfig → "IPS mobile")

| Setting | Default | Notes |
|---|---|---|
| Anchor SSID prefix / channel / country | `IPS_ANCHOR_` / 6 / US | Must match the station firmware |
| FTM frames per session | 16 | Try 16 / 32 / 64 in M1 (accuracy vs. update rate) |
| FTM burst period | 0 (no preference) | |
| FTM session timeout | 2000 ms | |
| Reject distances above | 3000 cm | Logged as `range_bad` |
| Drop anchor after N failures in a row | 8 | Re-found at the next scan |
| Re-scan period while anchors are missing | 10 s | |
| EMA weight | 40 % | Higher = follows faster, noisier |
| Stale after | 3000 ms | Older anchors are left out of the solve |
| sigma_r (FTM) / RSSI sigma | 100 cm / 300 cm | **Replace with calibration results** |
| Assumed height (fixedz) | 75 cm | |
| Gauss-Newton iterations | 10 | |
| Max condition number | 10000 | Trips only when the anchors are within ~7 cm of the same height |
| Methods | fixedz, rssi on | |
| Output | CSV + human-readable | |

## Testing without hardware

From `project/`:

```bash
python3 -m unittest discover -s tests -t . -v   # 17 tests, incl. C-vs-Python solver check
python3 -m tools.sim_walk                       # writes eval/sample/synthetic_walk.csv
visual/build/ips_visual --replay eval/sample/synthetic_walk.csv
```

The cross-check compiles `ips_solver.c` for the PC and compares it with
`tools/ips_ref.py` on 500 random cases (coplanar anchors, points outside the
room, 3 to 8 anchors). They agree to about 1e-10 m with identical flags.

`tools/ips_ref.py` also re-solves any logged session from its RNG lines
(`replay_log`), so filter settings can be tried offline without reflashing.

## Not verified on hardware yet (milestone M1)

- **Session timing.** How long one FTM session takes with an unassociated
  initiator and burst period 0. That sets the update rate (the simulation
  assumes ~70 ms per anchor, about 3 Hz with 5 anchors).
- **Raw FTM offset.** ESP32 FTM distances often carry a constant offset of a
  meter or more. Calibration (`cal.a`, `cal.b_m` in anchors.json) removes it,
  but it has to be measured first.
- **The ~1 m sigma_r default.** Measure it and update menuconfig.
