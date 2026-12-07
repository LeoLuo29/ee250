"""Unit tests for the positioning math (tools/ips_ref.py), the config loader
and header generator, and a cross-check of the mobile's C solver against
the NumPy reference (engineering prompt, sections 6 and 11).

Run from the project folder:
    python3 -m unittest discover -s tests -v

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import dataclasses
import math
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import numpy as np

from tools import gen_config
from tools.ips_config import ConfigError, load_config, parse_config
from tools.ips_ref import (FLAG_BAD_GEOMETRY, FLAG_FEW_ANCHORS, FLAG_NLOS_DROPPED,
                           FLAG_XY_CLAMPED, FLAG_Z_CLAMPED, AlphaBeta, MedianEma, Params,
                           Pipeline, SolveClock, ema_weight, solve_3d, solve_fixedz, solve_robust)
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
            out = f.add(v, t * 100, tau_ms=0, reset_after_ms=3000)
        self.assertAlmostEqual(out, 2.0)

    def test_resets_after_gap(self):
        f = MedianEma()
        f.add(5.0, 0, 300, 3000)
        self.assertAlmostEqual(f.add(1.0, 10_000, 300, 3000), 1.0)
        self.assertTrue(f.fresh(12_000, 3000))
        self.assertFalse(f.fresh(14_000, 3000))

    def test_ema_smooths_by_time_not_by_sample_count(self):
        # One second of samples at 14 Hz or at 4 Hz must forget the old value
        # equally: the time constant is in ms, not per sample.
        for dt in (70, 250):
            f = MedianEma()
            f.add(0.0, 0, 300, 5000, length=1)
            for t in range(dt, 1000 + 1, dt):
                out = f.add(1.0, t, 300, 5000, length=1)
            with self.subTest(dt=dt):
                expected = 1.0 - math.exp(-(1000 // dt) * dt / 300)
                self.assertAlmostEqual(out, expected, places=9)
                self.assertAlmostEqual(out, 1.0 - math.exp(-1000 / 300), delta=0.02)
        self.assertEqual(ema_weight(100, 0), 1.0)
        self.assertEqual(ema_weight(0, 300), 0.0)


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
        self.assertEqual([r.method for r in recs], ["ftm3d", "fixedz", "rssi", "delta"])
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
            if k % 4 == 1:                                             # one blocked path
                d[int(rng.integers(0, n))] += rng.uniform(0.5, 2.5)
            method = ["3d", "fz", "3dr", "fzr"][k % 4]
            sigma, z, max_iter, cond = 1.0, 0.75, int(rng.integers(0, 12)), 10000.0
            max_drop, resid = int(rng.integers(0, 3)), float(rng.uniform(0.05, 0.6))
            cases.append((method, anchors, d, sigma, z, max_iter, cond, max_drop, resid))
            vals = [method, n, sigma, z, *ROOM, max_iter, cond, max_drop, resid]
            for a, di in zip(anchors, d):
                vals += [*a, di]
            # repr(float(v)) round-trips exactly (NumPy 2's own repr is "np.float64(..)").
            lines.append(" ".join(repr(float(v)) if isinstance(v, float) else str(v)
                                  for v in vals))

        out = subprocess.run([str(self.exe)], input="\n".join(lines) + "\n",
                             capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(len(out), len(cases))

        dropped = 0
        for (method, anchors, d, sigma, z, max_iter, cond, max_drop, resid), line in zip(cases, out):
            fields = line.split()
            c_vals = np.array([float(v) for v in fields[:7]])
            c_flags = set() if fields[7] == "-" else set(fields[7].split("|"))
            if method.endswith("r"):
                py = solve_robust(method.startswith("3"), ROOM, anchors, d, sigma, z,
                                  max_iter, cond, max_drop, resid)
                dropped += FLAG_NLOS_DROPPED in py.flags
            else:
                solve = solve_3d if method == "3d" else solve_fixedz
                py = solve(ROOM, anchors, d, sigma, z, max_iter, cond)
            py_vals = np.concatenate([py.p, py.s, [py.residual_m]])
            with self.subTest(case=line[:60]):
                self.assertEqual(c_flags, py.flags)
                np.testing.assert_array_equal(np.isnan(c_vals), np.isnan(py_vals))
                ok = ~np.isnan(py_vals)
                np.testing.assert_allclose(c_vals[ok], py_vals[ok], atol=1e-3, rtol=0)
        self.assertGreater(dropped, 20)   # the robust path really was exercised


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class CPipelineMatchesPythonTest(unittest.TestCase):
    """The firmware's whole position pipeline (ips_pipeline.c: filters, robust
    solve, tracker) must give the same POS values as ips_ref.Pipeline."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / "pipeline_host"
        main = PROJECT / "mobile" / "main"
        subprocess.run(["cc", "-O2", "-std=c99", "-Wall", "-Wextra", "-Werror", f"-I{main}",
                        str(PROJECT / "mobile" / "test" / "pipeline_host.c"),
                        *(str(main / f) for f in ("ips_pipeline.c", "ips_solver.c",
                                                  "ips_filter.c")),
                        "-lm", "-o", str(cls.exe)], check=True)
        cls.cfg = load_config(PROJECT / "config" / "anchors.json")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_both(self, params: Params, seed: int):
        from tools.sim_walk import simulate
        lines, _ = simulate(self.cfg, params, seconds=20, seed=seed, sigma_m=0.6,
                            nlos_prob=0.2, fail_prob=0.08, frames=8)
        recs = [r for r in map(parse_line, lines) if r is not None]
        py = [r for r in recs if not isinstance(r, RangeRecord)]

        p = params
        f = lambda v: repr(float(v))  # noqa: E731
        inp = [" ".join(["CFG", str(p.median_len), f(p.ema_tau_ms), str(p.stale_ms),
                         f(p.sigma_r_m), f(p.rssi_sigma_m), f(p.z_assumed_m), str(p.max_iter),
                         f(p.cond_max), str(p.nlos_max_drop), f(p.nlos_resid_m),
                         str(int(p.track)), f(p.track_tau_ms),
                         f(p.track_max_speed), str(p.track_reset_ms),
                         str(int("fixedz" in p.methods)), str(int("rssi" in p.methods)),
                         *(f(v) for v in self.cfg.size),
                         str(int("delta" in p.methods)),
                         *(f(v) for v in Pipeline(self.cfg, p).delta_start()),
                         f(p.delta_smooth_ms)]),
               f"A {len(self.cfg.anchors)}"]
        inp += [" ".join([str(a.id), *(f(v) for v in (a.x, a.y, a.z, a.cal_a, a.cal_b_m,
                                                      a.rssi_p0_dbm, a.rssi_n))])
                for a in self.cfg.anchors]
        index = {a.id: i for i, a in enumerate(self.cfg.anchors)}
        predicted = p.mode == "predicted"
        for r in recs:
            if isinstance(r, RangeRecord):
                if r.ok:   # the firmware only feeds ok ranges into the pipeline
                    inp.append(f"R {r.t_ms} {index[r.anchor]} {f(r.dist_cm / 100.0)} "
                               f"{int(r.rssi is not None)} {r.rssi if r.rssi is not None else 0}")
                if predicted:   # predicted mode solves (silently) on every range
                    inp.append(f"U {r.t_ms}")
            elif r.method == "ftm3d":
                inp.append(f"P {r.t_ms} 250" if predicted else f"S {r.t_ms}")
        out = subprocess.run([str(self.exe)], input="\n".join(inp) + "\n",
                             capture_output=True, text=True, check=True).stdout.splitlines()
        return py, out

    def check(self, params: Params, seed: int):
        py, out = self.run_both(params, seed)
        self.assertEqual(len(out), len(py))
        nan = float("nan")
        for rec, line in zip(py, out):
            fields = line.split()
            self.assertEqual(fields[0], rec.method)
            c_vals = np.array([float(v) for v in fields[1:8]])
            py_vals = np.array([nan if v is None else v for v in
                                (rec.x, rec.y, rec.z, rec.sx, rec.sy, rec.sz, rec.residual_m)])
            np.testing.assert_array_equal(np.isnan(c_vals), np.isnan(py_vals))
            ok = ~np.isnan(py_vals)
            # POS values are printed to 1 mm, so allow rounding plus 1 mm.
            np.testing.assert_allclose(c_vals[ok], py_vals[ok], atol=2e-3, rtol=0)
            self.assertEqual(int(fields[8]), rec.n_anchors)
            # PREDICTED is added by the caller (mobile_main.c / sim_walk), not
            # by the pipeline.
            self.assertEqual(set() if fields[9] == "-" else set(fields[9].split("|")),
                             set(rec.flags) - {"PREDICTED"})
        return py

    def test_default_settings(self):
        for seed in (1, 2):
            py = self.check(Params(), seed)
            self.assertTrue(any("NLOS_DROPPED" in r.flags for r in py))

    def test_old_settings(self):
        from tools.ips_ref import PARAMS_BEFORE
        self.check(PARAMS_BEFORE, 3)

    def test_measured_mode_paced(self):
        py = self.check(Params(rate_hz=5), 4)
        self.assertGreater(len(py), 0)

    def test_predicted_mode_40hz(self):
        py = self.check(Params(rate_hz=40, mode="predicted"), 5)
        self.assertTrue(any("PREDICTED" in r.flags for r in py))
        self.assertTrue(any("PREDICTED" not in r.flags for r in py))


class LatencyFeatureTest(unittest.TestCase):
    def test_tracker_catches_up_with_steady_motion(self):
        # Fixes moving at 1 m/s along x: the alpha-beta tracker learns the
        # speed and ends up with (almost) no lag, unlike a plain EMA.
        tr = AlphaBeta(tau_ms=300, max_speed=2.5, reset_after_ms=2000)
        room = [5.0, 4.0, 2.7]
        ema = None
        for t in range(0, 4000, 100):
            x = 0.5 + t / 1000.0
            out = tr.update([x, 2.0], 2, t, room)
            ema = x if ema is None else 0.35 * x + 0.65 * ema
        self.assertLess(abs(out[0] - x), 0.03)
        self.assertGreater(abs(ema - x), 0.15)
        self.assertAlmostEqual(tr.v[0], 1.0, delta=0.05)

    def test_tracker_restarts_after_gap(self):
        tr = AlphaBeta(300, 2.5, 2000)
        tr.update([1.0, 1.0], 2, 0, [5, 4, 3])
        self.assertEqual(tr.update([4.0, 3.0], 2, 5000, [5, 4, 3]), [4.0, 3.0])

    def test_tracker_smooths_by_time_not_by_update_count(self):
        # A 1 m step seen at 14 Hz and at 4 Hz: after the same time, both
        # trackers have followed it by about the same amount.
        def after(dt_ms: int, seconds: float) -> float:
            tr = AlphaBeta(1000, 2.5, 2000)
            tr.update([1.0, 2.0], 2, 0, [5, 4, 3])
            t = 0
            while t + dt_ms <= seconds * 1000:
                t += dt_ms
                out = tr.update([2.0, 2.0], 2, t, [5, 4, 3])
            return out[0]
        for s in (0.5, 1.0, 2.0):
            with self.subTest(seconds=s):
                self.assertAlmostEqual(after(70, s), after(250, s), delta=0.12)
        self.assertGreater(after(70, 2.0), 1.6)   # but it does get there

    def test_solve_clock(self):
        rng = np.random.default_rng(0)
        for rate, expect in ((4, 4.0), (8, 8.0), (40, None)):
            clock, t, ranges, solves = SolveClock(rate), 0, 0, []
            for _ in range(4000):
                t += int(round(68 + rng.normal(0, 8)))
                ranges += 1
                if clock.due(t):
                    solves.append(t)
            hz = len(solves) / ((solves[-1] - solves[0]) / 1000)
            with self.subTest(rate=rate):
                if expect is None:   # faster than the radio: every range is used
                    self.assertEqual(len(solves), ranges)
                else:
                    self.assertAlmostEqual(hz, expect, delta=0.05)
        # After a stall it doesn't burst to catch up: the next one waits.
        clock = SolveClock(4)
        self.assertTrue(clock.due(0))
        self.assertTrue(clock.due(5000))
        self.assertFalse(clock.due(5070))

    def test_tracker_predict(self):
        tr = AlphaBeta(1000, 2.5, 2000)
        room = [5, 4, 3]
        self.assertIsNone(tr.predict(2, 0, 250, room))
        for t in range(0, 3000, 70):                   # steady 1 m/s along x
            tr.update([1.0 + t / 1000, 2.0], 2, t, room)
        last = tr.x[0]
        self.assertAlmostEqual(tr.predict(2, tr.last_ms + 100, 250, room)[0],
                               last + tr.v[0] * 0.1, places=9)
        # Never further than max_ahead past the last fix, never outside the room.
        self.assertEqual(tr.predict(2, tr.last_ms + 5000, 250, room),
                         tr.predict(2, tr.last_ms + 250, 250, room))
        self.assertEqual(tr.x[0], last)                # predict changes nothing

    def test_predicted_mode_outputs_at_the_set_rate(self):
        from tools.sim_walk import score, simulate
        cfg = load_config(PROJECT / "config" / "anchors.json")
        room = np.array(cfg.size)
        for rate in (4, 20, 40):
            p = dataclasses.replace(Params(rate_hz=rate, mode="predicted"), methods=("fixedz",))
            _, tracks = simulate(cfg, p, 20, 6, 0.4, 0.15, 0.05, frames=8)
            s = score(tracks["fixedz"], room, False)
            with self.subTest(rate=rate):
                self.assertAlmostEqual(s["rate_hz"], rate, delta=0.1)
                self.assertLess(s["h_med"], 0.7)

    def test_same_timestamp_changes_nothing(self):
        tr = AlphaBeta(1000, 2.5, 2000)
        tr.update([1.0, 1.0], 2, 0, [5, 4, 3])
        tr.update([1.5, 1.0], 2, 100, [5, 4, 3])
        before = list(tr.x)
        tr.update([4.0, 3.0], 2, 100, [5, 4, 3])
        self.assertEqual(tr.x, before)

    def test_new_defaults_steady_the_real_stationary_log(self):
        # eval/calib/...spot1: the mobile sat still for 30 s at ~14 Hz. Sampled
        # at 4 Hz (what the eye follows), the new 1 s tracker must jump far
        # less than the old gains did (alpha 0.35 per update ~= tau 300 ms).
        cfg = load_config(PROJECT / "config" / "anchors.json")
        log = PROJECT / "eval" / "calib" / "20261204-172407" / "spot1_2.50_2.00_0.75.csv"
        recs = [r for r in map(parse_line, log.read_text().splitlines())
                if isinstance(r, RangeRecord)]

        def jumps(params: Params) -> float:
            pipe = Pipeline(cfg, dataclasses.replace(params, methods=("ftm3d",)))
            t, xy = [], []
            for r in recs:
                pipe.add_range(r)
                fix = pipe.solve(r.t_ms)[0]
                if fix.x is not None:
                    t.append(r.t_ms)
                    xy.append((fix.x, fix.y))
            t, xy = np.array(t), np.array(xy)
            ticks = np.arange(t[0] + 1000, t[-1], 250)
            shown = xy[np.searchsorted(t, ticks, side="right") - 1]
            return float(np.sqrt(np.mean(np.sum(np.diff(shown, axis=0) ** 2, axis=1))))

        old_like = dataclasses.replace(Params(), track_tau_ms=300, ema_tau_ms=280)
        self.assertLess(jumps(Params()), 0.65 * jumps(old_like))

    def _feed(self, pipe, cfg, path, offsets, t0=0, dt=70):
        """Exact ranges (plus a constant offset per anchor) along path, one
        anchor per range like the board; solves after every range."""
        t, out = t0, None
        for p in path:
            for a in cfg.anchors:
                t += dt
                d = float(np.linalg.norm(a.pos - np.asarray(p))) + offsets.get(a.id, 0.0)
                pipe.add_range(RangeRecord(t, a.id, d * 100, 0, -50, 8, "ok"))
                out = {r.method: r for r in pipe.solve(t)}
        return t, out

    def test_delta_follows_motion_despite_range_offsets(self):
        cfg = load_config(PROJECT / "config" / "anchors.json")
        start = (2.5, 2.0, 0.75)
        params = Params(delta_start=start, median_len=1, ema_tau_ms=0, delta_smooth_ms=0)
        pipe = Pipeline(cfg, params)
        offsets = {0: 0.8, 1: -0.6, 2: 1.2, 3: -1.0, 4: 0.5}   # uncalibrated boards
        _, out = self._feed(pipe, cfg, [start] * 3, offsets)
        self.assertAlmostEqual(out["delta"].x, 2.5, places=3)      # stays put
        # Walk 1.5 m along x and 1 m along y in small steps.
        path = [(2.5 + 1.5 * k / 40, 2.0 + 1.0 * k / 40, 0.75) for k in range(41)]
        _, out = self._feed(pipe, cfg, path, offsets)
        d = out["delta"]
        self.assertLess(math.hypot(d.x - 4.0, d.y - 3.0), 0.05)
        # The direct solve is thrown off by the same offsets.
        f = out["ftm3d"]
        self.assertGreater(math.hypot(f.x - 4.0, f.y - 3.0), 0.2)

    def test_delta_reset_returns_to_start(self):
        cfg = load_config(PROJECT / "config" / "anchors.json")
        start = (1.0, 1.0, 0.75)
        pipe = Pipeline(cfg, Params(delta_start=start, median_len=1, ema_tau_ms=0))   # smoothed
        path = [(1.0 + k / 20, 1.0, 0.75) for k in range(21)]
        t, out = self._feed(pipe, cfg, path + [(2.0, 1.0, 0.75)] * 30, {})   # then stand still
        self.assertAlmostEqual(out["delta"].x, 2.0, delta=0.05)
        pipe.reset_delta()
        t, out = self._feed(pipe, cfg, [(2.0, 1.0, 0.75)], {}, t0=t)
        self.assertEqual((out["delta"].x, out["delta"].y), (1.0, 1.0))
        # The default start is the room center at the assumed height.
        self.assertEqual(list(Pipeline(cfg, Params()).delta_start()), [2.5, 2.0, 0.75])

    def test_delta_smoothing_is_on_the_output_only(self):
        # Noisy ranges around a fixed spot: the smoothed output wobbles less,
        # but the sum underneath is the same with or without smoothing.
        cfg = load_config(PROJECT / "config" / "anchors.json")
        rng = np.random.default_rng(3)
        start = (2.5, 2.0, 0.75)
        recs, t = [], 0
        for _ in range(400):
            for a in cfg.anchors:
                t += 70
                d = float(np.linalg.norm(a.pos - np.array(start))) + rng.normal(0, 0.3)
                recs.append(RangeRecord(t, a.id, d * 100, 0, -50, 8, "ok"))
        runs = {}
        for smooth in (0, 1000):
            pipe = Pipeline(cfg, Params(delta_start=start, delta_smooth_ms=smooth,
                                        methods=("ftm3d", "delta")))
            xs = []
            for r in recs:
                pipe.add_range(r)
                xs.append(pipe.solve(r.t_ms)[1].x)
            runs[smooth] = (np.array(xs[50:]), pipe._d_p.copy())
        self.assertLess(np.std(np.diff(runs[1000][0])), 0.5 * np.std(np.diff(runs[0][0])))
        np.testing.assert_array_equal(runs[0][1], runs[1000][1])

    def test_delta_moves_on_in_predicted_mode(self):
        cfg = load_config(PROJECT / "config" / "anchors.json")
        pipe = Pipeline(cfg, Params(delta_start=(1.0, 1.0, 0.75), median_len=1, ema_tau_ms=0))
        path = [(1.0 + k / 20, 1.0, 0.75) for k in range(21)]
        t, out = self._feed(pipe, cfg, path, {})
        later = {r.method: r for r in pipe.predict(t + 200, stale=True)}
        self.assertGreater(later["delta"].x, out["delta"].x)   # along its velocity
        self.assertIn("PREDICTED", later["delta"].flags)
        # Without smoothing there is no velocity: it holds.
        pipe = Pipeline(cfg, Params(delta_start=(1.0, 1.0, 0.75), median_len=1, ema_tau_ms=0,
                                    delta_smooth_ms=0))
        t, out = self._feed(pipe, cfg, path, {})
        later = {r.method: r for r in pipe.predict(t + 200, stale=True)}
        self.assertEqual(later["delta"].x, out["delta"].x)

    def test_blocked_anchor_is_dropped(self):
        a = np.vstack([ANCHORS, [[2.5, 4.0, 1.3]]])            # 6 anchors
        p = np.array([2.0, 1.5, 0.75])
        d = ranges(p, a)
        d[2] += 1.5                                             # anchor 2 blocked
        plain = solve_fixedz(ROOM, a, d, 1.0, 0.75)
        robust = solve_robust(False, ROOM, a, d, 1.0, 0.75, max_drop=1, resid_max_m=0.3)
        self.assertIn(FLAG_NLOS_DROPPED, robust.flags)
        self.assertEqual(robust.n, 5)
        self.assertLess(np.linalg.norm(robust.p[:2] - p[:2]), 0.01)
        self.assertGreater(np.linalg.norm(plain.p[:2] - p[:2]), 0.1)

    def test_good_fit_keeps_every_anchor(self):
        d = ranges([2.0, 1.5, 0.75])
        fix = solve_robust(False, ROOM, ANCHORS, d, 1.0, 0.75, max_drop=1, resid_max_m=0.3)
        self.assertNotIn(FLAG_NLOS_DROPPED, fix.flags)
        self.assertEqual(fix.n, 5)

    def test_new_settings_cut_lag_in_simulation(self):
        from tools.ips_ref import PARAMS_BEFORE
        from tools.sim_walk import score, simulate
        cfg = load_config(PROJECT / "config" / "anchors.json")
        room = np.array(cfg.size)
        fixedz = dataclasses.replace(Params(), methods=("fixedz",))
        before = dataclasses.replace(PARAMS_BEFORE, methods=("fixedz",))
        _, new = simulate(cfg, fixedz, 30, 4, 0.5, 0.15, 0.05, frames=8, timeout_ms=500)
        _, old = simulate(cfg, before, 30, 4, 0.5, 0.15, 0.05, frames=16, timeout_ms=2000)
        s_new, s_old = score(new["fixedz"], room, False), score(old["fixedz"], room, False)
        self.assertLess(s_new["lag_s"], s_old["lag_s"] / 2)
        self.assertGreater(s_new["rate_hz"], 5 * s_old["rate_hz"])
        self.assertLess(s_new["h_med"], s_old["h_med"])


if __name__ == "__main__":
    unittest.main()
