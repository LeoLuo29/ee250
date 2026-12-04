"""Unit tests for the positioning math (tools/ips_ref.py), the config loader
and header generator, and a cross-check of the mobile's C solver against
the NumPy reference (engineering prompt, sections 6 and 11).

Run from the project folder:
    python3 -m unittest discover -s tests -v

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import math
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import numpy as np

from tools import gen_config
from tools.ips_config import ConfigError, load_config, parse_config
from tools.ips_ref import (FLAG_BAD_GEOMETRY, FLAG_FEW_ANCHORS, FLAG_XY_CLAMPED,
                           FLAG_Z_CLAMPED, MedianEma, Params, Pipeline, solve_3d,
                           solve_fixedz)
from tools.ips_serial import RangeRecord, format_record, parse_line

PROJECT = Path(__file__).resolve().parent.parent
ROOM = np.array([5.0, 4.0, 2.7])
# The placeholder layout from config/anchors.json.
ANCHORS = np.array([[0.0, 0.0, 0.2], [5.0, 0.0, 2.5], [5.0, 4.0, 0.2],
                    [0.0, 4.0, 2.5], [2.5, 0.0, 1.3]])


def ranges(p, anchors=ANCHORS):
    return np.linalg.norm(np.asarray(anchors) - np.asarray(p), axis=1)


class Solve3DTest(unittest.TestCase):
    def test_exact_ranges_recover_position(self):
        for p in ([1.0, 1.0, 1.0], [4.2, 3.1, 0.4], [2.5, 2.0, 2.2]):
            fix = solve_3d(ROOM, ANCHORS, ranges(p), 1.0, 0.75)
            np.testing.assert_allclose(fix.p, p, atol=1e-6)
            self.assertLess(fix.residual_m, 1e-6)
            self.assertEqual(fix.flags, set())
            self.assertEqual(fix.n, 5)

    def test_noisy_ranges_stay_close(self):
        rng = np.random.default_rng(1)
        p = np.array([2.0, 1.5, 1.0])
        errs = []
        for _ in range(200):
            fix = solve_3d(ROOM, ANCHORS, ranges(p) + rng.normal(0, 0.05, 5), 0.05, 0.75)
            errs.append(np.linalg.norm(fix.p[:2] - p[:2]))
        self.assertLess(np.median(errs), 0.15)

    def test_coplanar_anchors_flag_bad_geometry(self):
        flat = ANCHORS.copy()
        flat[:, 2] = 1.0
        p = [2.0, 1.5, 1.0]
        fix = solve_3d(ROOM, flat, ranges(p, flat), 1.0, 1.0)
        self.assertIn(FLAG_BAD_GEOMETRY, fix.flags)
        self.assertTrue(math.isnan(fix.p[2]))         # no z printed
        np.testing.assert_allclose(fix.p[:2], p[:2], atol=1e-4)  # x, y still there

    def test_fewer_than_four_anchors(self):
        fix = solve_3d(ROOM, ANCHORS[:3], ranges([1, 1, 1], ANCHORS[:3]), 1.0, 0.75)
        self.assertIn(FLAG_FEW_ANCHORS, fix.flags)
        self.assertTrue(np.isnan(fix.p).all())

    def test_point_outside_room_is_clamped(self):
        fix = solve_3d(ROOM, ANCHORS, ranges([-1.0, 2.0, 1.0]), 1.0, 0.75)
        self.assertIn(FLAG_XY_CLAMPED, fix.flags)
        self.assertAlmostEqual(fix.p[0], 0.0)
        fix = solve_3d(ROOM, ANCHORS, ranges([2.0, 2.0, 3.5]), 1.0, 0.75)
        self.assertIn(FLAG_Z_CLAMPED, fix.flags)
        self.assertAlmostEqual(fix.p[2], ROOM[2])

    def test_dop_hand_computed(self):
        # Mobile at the center of a 2 m cube, one anchor on each face center:
        # the unit vectors are +-x, +-y, +-z, so J^T J = diag(2, 2, 2) and
        # sigma_k = sigma_r * sqrt(1/2).
        room = np.array([2.0, 2.0, 2.0])
        a = np.array([[0, 1, 1], [2, 1, 1], [1, 0, 1], [1, 2, 1], [1, 1, 0], [1, 1, 2]], float)
        fix = solve_3d(room, a, ranges([1, 1, 1], a), 0.5, 1.0)
        np.testing.assert_allclose(fix.s, 0.5 * math.sqrt(0.5) * np.ones(3), atol=1e-9)

    def test_z_is_worse_than_xy_for_this_layout(self):
        fix = solve_3d(ROOM, ANCHORS, ranges([2.5, 2.0, 1.0]), 1.0, 0.75)
        self.assertGreater(fix.s[2], max(fix.s[0], fix.s[1]))


class SolveFixedZTest(unittest.TestCase):
    def test_exact_at_assumed_height(self):
        p = [3.0, 1.0, 0.75]
        fix = solve_fixedz(ROOM, ANCHORS, ranges(p), 1.0, 0.75)
        np.testing.assert_allclose(fix.p, p, atol=1e-6)
        self.assertTrue(math.isnan(fix.s[2]))

    def test_range_shorter_than_height_difference(self):
        # d_i < |Z - z_i| makes the horizontal part negative: clamp to 0.
        d = ranges([0.1, 0.1, 0.75])
        d[0] = 0.1
        fix = solve_fixedz(ROOM, ANCHORS, d, 1.0, 0.75)
        self.assertTrue(np.isfinite(fix.p[:2]).all())

    def test_three_anchors_is_enough(self):
        p = [1.0, 2.0, 0.75]
        fix = solve_fixedz(ROOM, ANCHORS[:3], ranges(p, ANCHORS[:3]), 1.0, 0.75)
        np.testing.assert_allclose(fix.p, p, atol=1e-6)


class FilterTest(unittest.TestCase):
    def test_median_rejects_a_single_outlier(self):
        f = MedianEma()
        for t, v in enumerate([2.0, 2.0, 2.0, 9.0, 2.0]):
            out = f.add(v, t * 100, alpha=1.0, reset_after_ms=3000)
        self.assertAlmostEqual(out, 2.0)

    def test_resets_after_gap(self):
        f = MedianEma()
        f.add(5.0, 0, 0.4, 3000)
        self.assertAlmostEqual(f.add(1.0, 10_000, 0.4, 3000), 1.0)
        self.assertTrue(f.fresh(12_000, 3000))
        self.assertFalse(f.fresh(14_000, 3000))


class PipelineTest(unittest.TestCase):
    def test_pipeline_output_parses(self):
        cfg = load_config(PROJECT / "config" / "anchors.json")
        pipe = Pipeline(cfg, Params())
        p = np.array([2.0, 1.5, 1.0])
        for t in range(0, 1000, 100):
            for a in cfg.anchors:
                d = np.linalg.norm(a.pos - p)
                pipe.add_range(RangeRecord(t, a.id, round(d * 100), 0, -50, 16, "ok"))
        recs = pipe.solve(1000)
        self.assertEqual([r.method for r in recs], ["ftm3d", "fixedz", "rssi"])
        self.assertAlmostEqual(recs[0].x, 2.0, places=2)
        for r in recs:
            self.assertEqual(parse_line(format_record(r)), r)

    def test_replay_reproduces_logged_positions(self):
        # Re-solving a log from its RNG lines alone must give back its POS lines.
        from tools.ips_ref import replay_log
        from tools.sim_walk import simulate
        cfg = load_config(PROJECT / "config" / "anchors.json")
        lines, _ = simulate(cfg, Params(), seconds=10, seed=3, sigma_m=0.4,
                            nlos_prob=0.15, fail_prob=0.05, frames=16)
        recs = [r for r in map(parse_line, lines) if r is not None]
        logged = [r for r in recs if not isinstance(r, RangeRecord)]
        self.assertEqual(list(replay_log(recs, cfg)), logged)


class ConfigTest(unittest.TestCase):
    def test_project_config_loads_and_renders(self):
        cfg = load_config(PROJECT / "config" / "anchors.json")
        self.assertEqual(len(cfg.anchors), 5)
        header = gen_config.render_header(cfg, "config/anchors.json")
        self.assertIn("#define IPS_NUM_ANCHORS 5", header)
        self.assertIn("DO NOT EDIT", header)

    def test_rejects_bad_config(self):
        good = {"room": {"x": 5, "y": 4, "z": 3}, "anchors": [{"id": 0, "x": 0, "y": 0, "z": 0}]}
        parse_config(good)
        bad_cases = [
            {"anchors": good["anchors"]},                                  # no room
            {**good, "anchors": [{"id": 0, "x": 9, "y": 0, "z": 0}]},      # outside room
            {**good, "anchors": [{"id": 0, "x": 0, "y": 0, "z": 0}] * 2},  # duplicate id
            {**good, "anchors": [{"id": 0, "x": 0, "y": 0, "z": 0, "bssid": "nope"}]},
        ]
        for bad in bad_cases:
            with self.assertRaises(ConfigError):
                parse_config(bad)


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class CMatchesPythonTest(unittest.TestCase):
    """The on-device C solver must agree with ips_ref.py within 1 mm."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / "solver_host"
        main = PROJECT / "mobile" / "main"
        subprocess.run(["cc", "-O2", "-std=c99", "-Wall", "-Wextra", "-Werror", f"-I{main}",
                        str(PROJECT / "mobile" / "test" / "solver_host.c"),
                        str(main / "ips_solver.c"), "-lm", "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_random_cases(self):
        rng = np.random.default_rng(7)
        cases, lines = [], []
        for k in range(500):
            n = int(rng.integers(3, 9))
            anchors = rng.uniform([0, 0, 0], ROOM, size=(n, 3))
            if k % 10 == 0:
                anchors[:, 2] = 1.2                                       # coplanar
            p = rng.uniform([-0.5, -0.5, -0.5], ROOM + 0.5)              # some outside
            d = np.abs(ranges(p, anchors) + rng.normal(0, 0.4, n))
            method = "3d" if k % 3 else "fz"
            sigma, z, max_iter, cond = 1.0, 0.75, int(rng.integers(0, 12)), 10000.0
            cases.append((method, anchors, d, sigma, z, max_iter, cond))
            vals = [method, n, sigma, z, *ROOM, max_iter, cond]
            for a, di in zip(anchors, d):
                vals += [*a, di]
            # repr(float(v)) round-trips exactly (NumPy 2's own repr is "np.float64(..)").
            lines.append(" ".join(repr(float(v)) if isinstance(v, float) else str(v)
                                  for v in vals))

        out = subprocess.run([str(self.exe)], input="\n".join(lines) + "\n",
                             capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(len(out), len(cases))

        for (method, anchors, d, sigma, z, max_iter, cond), line in zip(cases, out):
            fields = line.split()
            c_vals = np.array([float(v) for v in fields[:7]])
            c_flags = set() if fields[7] == "-" else set(fields[7].split("|"))
            solve = solve_3d if method == "3d" else solve_fixedz
            py = solve(ROOM, anchors, d, sigma, z, max_iter, cond)
            py_vals = np.concatenate([py.p, py.s, [py.residual_m]])
            with self.subTest(case=line[:60]):
                self.assertEqual(c_flags, py.flags)
                np.testing.assert_array_equal(np.isnan(c_vals), np.isnan(py_vals))
                ok = ~np.isnan(py_vals)
                np.testing.assert_allclose(c_vals[ok], py_vals[ok], atol=1e-3, rtol=0)


if __name__ == "__main__":
    unittest.main()
