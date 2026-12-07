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
position task (FreeRTOS)      prints RNG line, then after EVERY range (ips_pipeline.c):
                              -> median of last 3 -> EMA (300 ms), per anchor (ips_filter.c)
                              -> calibration d = a * d_meas + b_m
                              -> solve + DOP, dropping a blocked anchor   (ips_solver.c)
                              -> alpha-beta tracker (1 s) on the position (ips_filter.c)
                              -> prints POS lines (ftm3d, fixedz, rssi)
```

- **ftm3d**: linear least-squares first guess, then Gauss-Newton on the true
  (nonlinear) range equations, clamped to the room. Needs at least 4 anchors.
- **fixedz**: assumes the mobile is at a fixed height (menuconfig, default
  0.75 m) and solves only x and y from at least 3 anchors. Shows how much x
  and y improve when z doesn't have to be estimated.
- **rssi**: the same 3D solver, but on distances from the RSSI path-loss
  model. This is the baseline that FTM should beat.
- **delta** (the yellow trace): never solves for the position directly. It
  takes the CHANGE of each anchor's smoothed distance since a reference
  point, solves that for a change of position (Gauss-Newton, lightly
  damped), and adds the changes up from a start point (menuconfig
  `IPS_DELTA_START_*`, default room center at the assumed height). A
  constant offset per anchor cancels in the differences, so it needs no
  calibration; but it only knows where it started, so errors stay in.
  It starts over at every boot and on `DELTA,RESET` (visualizer "Reset
  yellow"): press it with the mobile AT the start point. Its output is
  smoothed by its own alpha-beta tracker (`IPS_DELTA_SMOOTH_MS`, default
  1000 ms, 0 = off); the sum underneath is not, so smoothing never feeds
  back into it. No uncertainty (`sx, sy, sz` empty). In simulation (0.4 m noise): 0.83 m
  median error vs 0.41 m for ftm3d, but with uncalibrated per-anchor
  offsets of 0.5-1.5 m it was the best of the three (0.85 m vs 1.17 m),
  and it lags less (0.3 s vs 0.9 s).
- **DOP** (dilution of precision): from the anchor geometry at the solution,
  predicts the 1-sigma error on each axis (`sx, sy, sz`).

- **Blocked-anchor (NLOS, non-line-of-sight) rejection**: a blocked path reads
  too long and pulls the fit off. When the RMS residual is above 0.5 m and
  there's a spare anchor, the solver re-solves without each anchor in turn and
  keeps the best fit (flag `NLOS_DROPPED`). Needs 4+ anchors for fixedz, 5+
  for ftm3d, which is why 6 anchors help.
- **Alpha-beta tracker**: smooths the solved position per axis while
  estimating velocity, so it doesn't trail behind a walking mobile the way a
  plain average does. `sx, sy, sz`, the residual and `n` come from the raw
  solve; x, y, z are the tracked position.
- **Smoothing is set in time, not per sample**: the EMA and the tracker each
  take a time constant in ms, and each update's weight comes from the time
  since the last one. So the same setting smooths over the same number of
  seconds at 4 Hz or 14 Hz, and changing the frame count or the anchor count
  doesn't silently change how smooth the position is.

Only the position task prints, so RNG/POS lines never get mixed together.

## Latency (changed 2026-12-04)

The first hardware test ran at 1.0 Hz with several seconds of lag. The
screenshot's driver log showed why: with 16 frames the responder splits each
session into 2 bursts of 8, 100 ms apart (~210 ms per anchor), the position
was solved once per round of all anchors, and a failing anchor could hold a
round for the 2 s timeout. Changes: 8 frames (one burst), 500 ms timeout,
drop a failing anchor after 3 tries, solve after every range, median 3,
EMA 70 %, stale after 1.5 s, blocked-anchor rejection, alpha-beta tracker.

`python3 -m tools.sim_walk --compare` simulates both (5 anchors, 0.4 m noise,
15 % reflections, 5 % failures):

| | updates | horizontal error (median / p90) | lag |
|---|---|---|---|
| before | 0.8 Hz | 1.00 m / 1.61 m | 3.3 s |
| 2026-12-04 | 12.6 Hz | 0.42 m / 0.74 m | 0.85 s |
| now (2026-12-06) | 12.6 Hz | 0.46 m / 0.88 m | 1.05 s |

**2026-12-06: smoothing in time.** At 14 Hz the position looked random
while 4 Hz looked smooth. The cause was the filter gains, not the radio:
the tracker's alpha of 35 % applied *per update*, so 3.5x more updates per
second meant 3.5x less smoothing (~0.3 s at 14 Hz, ~1 s at 4 Hz). Session
timing in the logs was steady (68 ms median, no timeouts). The EMA and
tracker now take time constants (300 ms, 1000 ms). On the stationary
hardware log `eval/calib/20261204-172407/spot1_*.csv`, the position shown
every 0.25 s jumps 0.36 m (RMS) instead of 0.66 m. That's about what solving
once per round gave (0.31 m), but at ~14 updates/s. The cost in the
simulated walk is ~0.2 s more lag and ~5 cm more median error. Lower
`IPS_TRACK_TAU_MS` if it feels slow; raise it if it still jumps.
Most of the remaining jitter is uncalibrated ranges (see Calibration).

## Files

| Path | Purpose |
|---|---|
| `main/mobile_main.c` | WiFi, scan, ranging task, position task, output |
| `main/ips_solver.c/.h` | Solver + DOP. Pure C, also builds on a PC |
| `main/ips_filter.c/.h` | Median + EMA per anchor, alpha-beta tracker. Pure C |
| `main/ips_pipeline.c/.h` | Filters → calibration → robust solve → tracker. Pure C |
| `main/ips_anchor_cfg.h` | Type of one entry in the generated anchor table |
| `main/CMakeLists.txt` | Also runs `tools/gen_config.py` (see below) |
| `main/Kconfig.projbuild` | Settings under menuconfig → "IPS mobile" |
| `test/solver_host.c` | Runs the C solver on a PC for the cross-check test |
| `test/pipeline_host.c` | Runs the whole C pipeline on a PC for the cross-check test |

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
I (...) ips_mobile: mobile up: 5 anchors configured, room 5.00 x 4.00 x 2.70 m, channel 6, 8 FTM frames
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
`XY_CLAMPED`, `FEW_ANCHORS`, `NLOS_DROPPED`, `PREDICTED`. An empty field
means unknown. How often POS lines come depends on the output rate and mode
(next section).

## Output rate and mode (set from the visualizer)

The visualizer's **Mobile output rate** box sets the rate (4 to 40 Hz) and
**Switch mode** toggles the mode. Over the USB port these are text commands
(you can also type them in `idf.py monitor`):

| Command | Effect |
|---|---|
| `RATE,<4..40>` | position updates per second |
| `MODE,measured` | solve and print on new ranges, at most `<rate>`/s. The radio's ~14.6 ranges/s is the real limit, so above ~14 Hz every range is used |
| `MODE,predicted` | print exactly `<rate>`/s on a timer. Every range still updates the tracker; between ranges the last fix is moved along the tracker's velocity (at most 250 ms ahead). Flag `PREDICTED` = no new range since the last line |
| `DELTA,RESET` | put the delta method (yellow) back at its start point |
| `CFG?` | just report |

Every command is answered with `CFG,<rate_hz>,<measured|predicted>` (also
printed at boot). The setting is kept in flash, so it survives a reboot;
menuconfig's `IPS_RATE_HZ` / `IPS_MODE` are only the first-boot defaults.
Predicted mode doesn't add information: it makes motion look smoother
between real measurements, and its error is a few cm higher in simulation.

The console runs on the board's native USB port only (not UART0): at
115200 baud the UART couldn't keep up with 40 Hz output.

## Settings (menuconfig → "IPS mobile")

| Setting | Default | Notes |
|---|---|---|
| Anchor SSID prefix / channel / country | `IPS_ANCHOR_` / 6 / US | Must match the station firmware |
| FTM frames per session | 8 | One burst (~70 ms). 16 = 2 bursts, ~210 ms |
| FTM burst period | 0 (no preference) | |
| FTM session timeout | 500 ms | |
| Reject distances above | 3000 cm | Logged as `range_bad` |
| Drop anchor after N failures in a row | 3 | Re-found at the next scan |
| Re-scan period while anchors are missing | 10 s | |
| WiFi driver FTM log lines | off | Turn on to debug FTM timing |
| Update as ranges come in | on | Off = once per round (rate and mode then unused) |
| Output rate / mode at first boot | 14 Hz / measured | Then set from the visualizer; kept in flash |
| Median window | 3 | |
| EMA time constant | 300 ms | Lower = follows faster, noisier. 0 = off |
| Stale after | 1500 ms | Older anchors are left out of the solve |
| Blocked anchors to drop / residual threshold | 1 / 50 cm | 0 = off |
| Tracker on / time constant | on / 1000 ms | Lower = more responsive, jumpier |
| Tracker speed limit / restart gap | 250 cm/s / 2000 ms | |
| sigma_r (FTM) / RSSI sigma | 100 cm / 300 cm | **Replace with calibration results** |
| Assumed height (fixedz) | 75 cm | **Set to the height you hold the mobile at** |
| Gauss-Newton iterations | 10 | |
| Max condition number | 10000 | Trips only when the anchors are within ~7 cm of the same height |
| Methods | fixedz, rssi on | |
| Output | CSV + human-readable | |

## Calibration (`tools/calib.py`)

ESP32 FTM distances are off by a roughly constant amount per board (often
0.5 to 3 m). Calibration measures it once and removes it from every range.

1. Measure the anchor positions into `config/anchors.json` and flash.
2. Put the mobile at 3 spots at clearly different distances from the anchors
   (near a corner, the middle, the far side). Measure each spot's (x, y, z).
   At each, log ~30 s (visualizer "Start logging", or `idf.py monitor | tee`).
3. Run, then rebuild and reflash the mobile:

```bash
python3 -m tools.calib @1,1,0.75=eval/logs/p1.csv @4,3,1.5=eval/logs/p2.csv \
                       @2.5,3.5,0.3=eval/logs/p3.csv --write
```

It prints each anchor's raw error and fit, and the `sigma_r` to put in
menuconfig (`IPS_SIGMA_R_CM`). Without `--write` it only prints. For a
single anchor with a tape measure instead: `0:1=a0_1m.csv 0:2=a0_2m.csv ...`.

## Comparing runs (`tools/log_stats.py`)

To tell a radio problem from a filtering problem, e.g. when one update rate
looks worse than another, log ~30 s of each with the mobile held still and
compare:

```bash
python3 -m tools.log_stats eval/logs/rate4hz.csv eval/logs/rate14hz.csv --at 2.5,2.0,0.75
```

Radio or timing trouble shows as long gaps between sessions, `timeout`s and
a higher failure share. Filtering trouble shows as normal timing but a
larger "shown position jump per 0.25 s".

## Testing without hardware

From `project/`:

```bash
python3 -m unittest discover -s tests -t . -v   # 36 tests, incl. C-vs-Python checks
python3 -m tools.sim_walk                       # writes eval/sample/synthetic_walk.csv
python3 -m tools.sim_walk --compare             # old vs. new settings: error, rate, lag
visual/build/ips_visual --replay eval/sample/synthetic_walk.csv
```

Two cross-checks compile the firmware's C code for the PC and compare it
with `tools/ips_ref.py`: the solver on 500 random cases (coplanar anchors,
points outside the room, blocked anchors, 3 to 8 anchors), and the whole
pipeline (filters, robust solve, tracker) on simulated walks, value by value
with identical flags.

`tools/ips_ref.py` also re-solves any logged session from its RNG lines
(`replay_log`), so filter settings can be tried offline without reflashing.

## Not verified on hardware yet

- **8-frame session time.** The ~70 ms comes from the 16-frame driver log
  (32 ms per burst + overhead); confirm with "WiFi driver FTM log lines" on.
- **Raw FTM offset.** ESP32 FTM distances often carry a constant offset of a
  meter or more. Calibration (`cal.a`, `cal.b_m` in anchors.json) removes it,
  but it has to be measured first.
- **The ~1 m sigma_r default.** Measure it and update menuconfig.
