"""Tests for tools/log_stats.py (log health check for comparing update rates).

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import math
import unittest

import numpy as np

from tools.log_stats import analyze, report


class LogStatsTest(unittest.TestCase):
    def test_timing_failures_and_spread(self):
        lines = ["# header", "garbage",
                 "RNG,1000,0,300,20000,-40,5,ok",
                 "RNG,1070,1,,,,0,novalid",
                 "RNG,1140,0,320,21000,-40,5,ok",
                 "RNG,1740,1,,,,0,timeout"]
        s = analyze(lines)
        self.assertEqual(s.sessions, 4)
        self.assertAlmostEqual(s.seconds, 0.74)
        self.assertEqual(s.gap_ms["median"], 70)
        self.assertEqual(s.gap_ms["max"], 600)
        self.assertAlmostEqual(s.fail_pct, 50.0)
        self.assertEqual((s.anchors[0].ok, s.anchors[0].sessions), (2, 2))
        self.assertAlmostEqual(s.anchors[0].median_m, 3.1)
        self.assertAlmostEqual(s.anchors[0].sd_m, 0.1)
        self.assertEqual(s.anchors[1].ok, 0)
        self.assertTrue(math.isnan(s.jump_m))        # no POS lines
        self.assertIn("timeout 1", report("x", s, None, None))

    def test_shown_jump(self):
        # A position alternating 0.2 m every 125 ms, seen every 250 ms: the
        # shown dot lands on the same phase each time, so it doesn't move.
        lines = ["RNG,0,0,300,0,-40,5,ok"]
        for k, t in enumerate(range(0, 5000, 125)):
            x = 1.0 + 0.2 * (k % 2)
            lines.append(f"POS,{t},ftm3d,{x:.3f},2.000,0.750,0.5,0.5,0.9,0.1,5,")
        self.assertAlmostEqual(analyze(lines).jump_m, 0.0)

        # Steady 1 m/s along x: 0.25 m per 0.25 s.
        lines = ["RNG,0,0,300,0,-40,5,ok"] + [
            f"POS,{t},ftm3d,{t / 1000:.3f},2.000,0.750,0.5,0.5,0.9,0.1,5," for t in range(0, 4000, 70)]
        self.assertAlmostEqual(analyze(lines).jump_m, 0.25, delta=0.04)

    def test_empty(self):
        s = analyze([])
        self.assertEqual(s.sessions, 0)
        self.assertIn("no RNG lines", report("x", s, None, None))
        self.assertTrue(np.isnan(s.rate_hz))


if __name__ == "__main__":
    unittest.main()
