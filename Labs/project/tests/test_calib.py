"""Tests for tools/calib.py: fake logs with a known FTM error must give that
error back, and --write must leave a config the firmware build accepts.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import json
import shutil
import tempfile
import unittest
from pathlib import Path

import numpy as np

from tools import calib
from tools.ips_config import load_config
from tools.ips_serial import RangeRecord, format_record

PROJECT = Path(__file__).resolve().parent.parent

# Each anchor's simulated hardware error: d_meas = (d_true - b) / a, i.e. the
# calibration should come back as d_true = a * d_meas + b.
TRUE_CAL = {0: (1.00, -1.20), 1: (0.95, -0.60), 2: (1.05, -2.00), 3: (1.00, -0.90), 4: (1.0, -1.5)}


def fake_log(path: Path, true_by_anchor: dict[int, float], rng, n=40, noise=0.15):
    lines = ["# IPS log (fake, for tests)"]
    t = 1000
    for _ in range(n):
        for aid, d_true in true_by_anchor.items():
            a, b = TRUE_CAL[aid]
            meas = (d_true - b) / a + rng.normal(0, noise)
            rssi = int(round(-40 - 10 * 2.5 * np.log10(d_true) + rng.normal(0, 2)))
            lines.append(format_record(RangeRecord(t, aid, round(meas * 100), 0, rssi, 16, "ok")))
            t += 70
        lines.append(format_record(RangeRecord(t, 0, None, None, None, 0, "timeout")))  # ignored
    path.write_text("\n".join(lines) + "\n")


class CalibTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.cfg_path = self.tmp / "anchors.json"
        shutil.copy(PROJECT / "config" / "anchors.json", self.cfg_path)
        self.cfg = load_config(self.cfg_path)
        self.rng = np.random.default_rng(0)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def spot_log(self, name: str, xyz) -> str:
        p = np.array(xyz)
        truth = {a.id: float(np.linalg.norm(a.pos - p)) for a in self.cfg.anchors}
        fake_log(self.tmp / name, truth, self.rng)
        return f"@{xyz[0]},{xyz[1]},{xyz[2]}={self.tmp / name}"

    def test_known_positions_calibrate_every_anchor(self):
        specs = [self.spot_log("p1.csv", (1.0, 1.0, 0.75)),
                 self.spot_log("p2.csv", (4.0, 3.0, 1.5)),
                 self.spot_log("p3.csv", (2.5, 3.5, 0.3))]
        fits = calib.fit_all(calib.collect(specs, self.cfg))
        self.assertEqual([f.anchor for f in fits], [a.id for a in self.cfg.anchors])
        for f in fits:
            a, b = TRUE_CAL[f.anchor]
            self.assertAlmostEqual(f.a, a, delta=0.08)
            self.assertAlmostEqual(f.b_m, b, delta=0.25)
            self.assertLess(f.sigma_m, 0.25)                    # ~ the 0.15 m noise
            self.assertAlmostEqual(f.rssi_n, 2.5, delta=0.5)

    def test_one_distance_fits_offset_only(self):
        fake_log(self.tmp / "a0.csv", {0: 2.0}, self.rng)
        (f,) = calib.fit_all(calib.collect([f"0:2.0={self.tmp / 'a0.csv'}"], self.cfg))
        self.assertEqual(f.a, 1.0)
        self.assertAlmostEqual(f.b_m, -1.20, delta=0.1)
        self.assertTrue(any("one distance" in n for n in f.notes))

    def test_tape_measure_mode_uses_only_the_named_anchor(self):
        for d in (1.0, 2.0, 3.0):
            fake_log(self.tmp / f"a2_{d}.csv", {2: d, 1: 9.9}, self.rng)  # anchor 1 noise ignored
        specs = [f"2:{d}={self.tmp / f'a2_{d}.csv'}" for d in (1.0, 2.0, 3.0)]
        (f,) = calib.fit_all(calib.collect(specs, self.cfg))
        self.assertEqual(f.anchor, 2)
        self.assertAlmostEqual(f.a, 1.05, delta=0.08)

    def test_write_keeps_config_loadable(self):
        specs = [self.spot_log("p1.csv", (1.0, 1.0, 0.75)),
                 self.spot_log("p2.csv", (4.0, 3.0, 1.5))]
        self.assertEqual(calib.main(specs + ["--config", str(self.cfg_path), "--write"]), 0)
        cfg = load_config(self.cfg_path)                       # still valid for gen_config
        self.assertAlmostEqual(cfg.anchor(0).cal_b_m, -1.2, delta=0.3)
        self.assertIn("_comment", json.loads(self.cfg_path.read_text()))

    def test_bad_spec_is_reported(self):
        with self.assertRaises(ValueError):
            calib.parse_spec("nonsense.csv")


if __name__ == "__main__":
    unittest.main()
