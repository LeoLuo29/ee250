# Visualizer (C++ / Qt 6)

A desktop app that shows the mobile ESP32's position live, as a moving trace.
It reads the mobile's serial output over USB, the machine-readable `RNG,...`
and `POS,...` lines (engineering prompt, section 5.3).

- **Top view (x-y)** and **side view (x-z)**, drawn to scale from
  `config/anchors.json`. Each shows:
  - the room with a 1 m grid;
  - the anchors, drawn on top of everything as numbered markers labeled with
    their full position `A0 (x, y, z)` from the config, colored by link status;
  - a fading trace per method (FTM 3D / FTM fixed-z / RSSI), and the current
    position with its 1-sigma uncertainty ellipse.
- **z over time** strip chart, because z is the noisiest axis.
- **Side panel:**
  - method toggles;
  - live x / y / z ± sigma, residual and flags;
  - the update rate;
  - a per-anchor table: configured position (x, y, z), distance, RSSI, status and age.
- **Connections panel**:
  - **Mobile** (the board on the serial port): *not connected* (red),
    *port open, but no data* or *receiving text, but no RNG/POS lines*
    (amber), *this board is a STATION, not the mobile* (red, when it sees
    `ANCHOR`/`HB` lines), or *connected, receiving data* (green), plus the
    port, the age of the last data and a hint.
  - **Each station (anchor)**, judged from the mobile's FTM ranges: *linked*
    (good range in the last 2 s), *failing* (the mobile tries but sessions
    fail), *lost* (no range for 5 s), *not found* (never ranged), or
    *unknown* (grey, while the mobile isn't sending data). The anchor
    markers in the views and the table's Status column use the same colors;
    hover the status for the last raw FTM status.
- **Yellow trace, "FTM, integrated changes"** (method `delta`): the mobile
  adds up position changes from the changes of the smoothed distances,
  starting at a start point. **Reset yellow** puts it back there (do it
  with the mobile at the start point); it also restarts at every boot.
- **Mobile output** (live serial only): a 4–40 Hz box with **Apply**,
  and **Switch mode** between *measured* (real solves only, at most the
  radio's ~14 ranges/s) and *predicted* (exactly the set rate, filling in
  between ranges). Shows what the mobile reports back (`CFG` line). Needs
  the mobile firmware with rate control (2026-12-06 or later).
- **Raw serial console**, which replaces `idf.py monitor` while the visualizer runs.
- **Fits the screen**: the window opens at most 1400 x 860, smaller if the
  screen is; the side panel scrolls when it doesn't fit. **Minimize window**
  button, or Cmd+M.
- **Anchor setup…**: where the anchors are, typed in (Manual) or measured with
  the mobile (Automatic, `tools/survey.py`), saved into `config/anchors.json`
  (see below).
- **Calibrate anchors…**: records the mobile at measured spots and fits each
  anchor's range correction with `tools/calib.py` (see below).
- **Logging** to `eval/logs/<timestamp>_<label>.csv` (one RNG/POS line per row,
  flushed every line), **screenshots** to `eval/screenshots/`, and **replay** of
  any log with pause, speed and a seek slider.

## Build

Needs Qt 6.5 or newer with the SerialPort module. On this Mac it comes from
Homebrew (`brew install qt`):

```bash
cd project/visual
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
./build/ips_visual_tests          # unit tests (parser, config, transform, model, calibration)
QT_QPA_PLATFORM=offscreen ./build/ips_visual_gui_tests   # calibration window end to end (runs tools/calib.py)
QT_QPA_PLATFORM=offscreen ./build/ips_visual_setup_tests # anchor setup window end to end (runs tools/survey.py)
```

If CMake can't find Qt, add `-DCMAKE_PREFIX_PATH=$(brew --prefix qt)`.

## Run (from the terminal)

```bash
./build/ips_visual --list-ports                 # find the board
./build/ips_visual                              # live, auto-detects an ESP32 USB port
./build/ips_visual --port /dev/cu.usbmodem1101  # live, explicit port
./build/ips_visual --replay ../eval/logs/20261201-101500_P3.csv --speed 4
```

Useful options:

| Option | Meaning |
|---|---|
| `--baud 115200` | Serial baud rate (default 115200) |
| `--config FILE` | Room + anchors (default `../config/anchors.json`) |
| `--trail 30` | Trace length in seconds (also adjustable in the window) |
| `--truth X,Y,Z` | Mark the ground-truth point (evaluation runs) |
| `--log --label P3_h075` | Start logging immediately, with a label in the file name |
| `--calibrate` | Open the calibration window at startup |
| `--anchor-setup` | Open the anchor setup window at startup |
| `--python PATH` | Python with NumPy for `tools/calib.py` and `tools/survey.py` (default `$IPS_PYTHON`, else `python3`) |

**Only one program can open the serial port at a time.** Close `idf.py monitor`
before starting the visualizer, and the other way round.

Auto-detect picks the first port whose USB vendor is Espressif (native USB),
CP210x, CH34x or FTDI. Opening the port may reset the board once, the same as
`idf.py monitor` does. If the board is unplugged, the app shows
"disconnected" and reconnects by itself.

## Anchor setup (where the anchors are)

The mobile computes its position from the anchor coordinates in
`config/anchors.json`, so they must match where the anchors really are.
**Anchor setup…** (or `--anchor-setup`) fills them in two ways:

- **Manual**: pick a floor corner as (0, 0), tape-measure each anchor's
  antenna, type x, y, z and the room size, **Save to anchors.json**.
- **Automatic**: type only the heights (z), then hold the mobile's antenna
  right next to each anchor's antenna in turn and press **Record here**
  (15 s each, keep still). **Compute positions** runs `tools/survey.py`,
  which works out the anchor-to-anchor distances and lays the anchors out
  (origin at the first "Axes" anchor, x axis toward the second, then shifted
  so every coordinate is ≥ 0). It also measures each anchor's range offset:
  the close-up reading should be ~0 m, and every pair is measured both ways,
  so even a board whose close-up reading clips at 0.15 m gets its offset.
  Check the table, then **Save** (with "Also save the measured offsets as
  calibration" on, it writes `cal.b_m` too).

Both modes keep every other field in the file (bssid, rssi, comments). After
saving, the map redraws with the new layout; rebuild and flash the **mobile**
(close the visualizer first). The anchors don't need reflashing.

## Calibrate the anchors

FTM distances read a roughly constant amount too long on each board. The
**Calibrate anchors…** button measures that and saves the correction
(`d_true = a * d_meas + b_m`) into `config/anchors.json`:

1. Measure every anchor's position into `config/anchors.json` first: the true
   distances are computed from them.
2. Start the visualizer from a terminal where the project's Python (with NumPy)
   is active, or pass `--python`. Open **Calibrate anchors…**.
3. Put the mobile still at a measured spot, enter its antenna x, y, z (a red
   cross marks it in the views, next to the live position), and press
   **Record spot**. It records 30 s of the mobile's clock and shows the good
   ranges per anchor (≥ 20 each wanted). Repeat at 4–6 spots at clearly
   different distances from the anchors.
4. **Preview fit** runs `tools/calib.py` and shows its table; check that each
   `a` is near 1 and `sigma after` is small, and read any notes.
5. **Save to anchors.json** runs it with `--write`. Then set the printed
   `sigma_r` in `idf.py menuconfig`, close the visualizer and rebuild + flash
   the **mobile** (the anchors don't need reflashing).

Spot files go to `eval/calib/<session>/spotN_x_y_z.csv` (raw RNG lines), so the
fit can be re-run by hand with `python3 -m tools.calib @x,y,z=FILE ...`.
Calibration also works on a replayed log.

## Code layout

| File | Purpose |
|---|---|
| `src/records.*` | Parser for RNG/POS lines (same format as `tools/ips_serial.py`) |
| `src/roomconfig.*` | Loads and validates `config/anchors.json` |
| `src/viewtransform.h` | Meters to pixels, y up |
| `src/tracemodel.*` | Trails, latest positions and ranges, update rate (no GUI) |
| `src/sources.*` | Serial port (with reconnect) and log replay |
| `src/planeview.*`, `src/zstripview.*` | Custom-painted views (QPainter) |
| `src/mainwindow.*` | Window, side panel, console, logging, screenshots |
| `src/main.cpp` | Command-line options |
| `src/calibration.*` | Records calibration spots, builds the `tools/calib.py` command (no GUI) |
| `src/calibrationdialog.*` | The calibration window; runs `tools/calib.py` as a separate process |
| `tests/test_core.cpp` | Qt Test unit tests for the non-GUI core |
| `tests/test_calibration_gui.cpp` | Calibration window end to end, offscreen, with the real `tools/calib.py` |
| `src/survey.*` | Automatic survey: records the mobile at each anchor, builds the `tools/survey.py` command, parses its result |
| `src/anchorsetupdialog.*` | Anchor setup window (Manual / Automatic), saves `config/anchors.json` |
| `tests/test_anchor_setup_gui.cpp` | Anchor setup window end to end, offscreen, with the real `tools/survey.py` |

`records`, `roomconfig`, `viewtransform` and `tracemodel` form the
`ips_core` library, which uses only Qt Core and is shared by the app and the
tests.
