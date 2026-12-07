"""Tests for tools/survey.py: simulated "mobile held at each anchor" logs
with known positions and per-anchor offsets must give them back, including
boards whose close-up readings clip at the 0.15 m floor (like A0/A3 on
2026-12-04).

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import json
import math
import shutil
import tempfile
import unittest
from pathlib import Path

import numpy as np

from tools import survey
from tools.ips_config import load_config
from tools.ips_serial import RangeRecord, format_record

PROJECT = Path(__file__).resolve().parent.parent

# True layout (6 x 5 m room) and each mobile<->anchor offset (reading - true).
TRUE = {0: (0.0, 0.0, 0.2), 1: (6.0, 0.0, 2.4), 2: (6.0, 5.0, 0.3),
        3: (0.0, 5.0, 2.3), 4: (3.0, 0.0, 1.2), 5: (3.0, 5.0, 1.4)}
OFFSET = {0: -2.8, 1: -0.8, 2: 0.6, 3: -2.6, 4: -0.7, 5: 0.3}
CONTACT = 0.05


def simulate(tmp: Path, rng, n=40, noise=0.25, nlos=0.1, skip=()):
    """One log per anchor: the mobile held at that anchor ranging all of them."""
    files = {}
    for spot, ps in TRUE.items():
        lines, t = ["# simulated survey spot"], 1000
        for _ in range(n):
            for a, pa in TRUE.items():
                if (spot, a) in skip:
                    continue
                d_true = CONTACT if a == spot else math.dist(ps, pa)
                v = d_true + OFFSET[a] + rng.normal(0, noise)
                if a != spot and rng.random() < nlos:
                    v += rng.uniform(0.5, 2.0)
                if v < 0:            # negative round trip: the driver drops it
                    rec = RangeRecord(t, a, None, None, None, 0, "novalid")
                else:
                    rec = RangeRecord(t, a, float(max(round(v * 100), 15)), 0, -40, 5, "ok")
                lines.append(format_record(rec))
                t += 70
        f = tmp / f"spot{spot}.csv"
        f.write_text("\n".join(lines) + "\n")
        files[spot] = f
    return files


def to_survey_frame(points: dict[int, tuple], origin=0, xaxis=1, side=2):
    """The true layout expressed the way survey.py reports it."""
    o = np.array(points[origin][:2])
    ux = np.array(points[xaxis][:2]) - o
    ux /= np.linalg.norm(ux)
    uy = np.array([-ux[1], ux[0]])
    p = {a: np.array([(np.array(v[:2]) - o) @ ux, (np.array(v[:2]) - o) @ uy]) for a, v in points.items()}
    if p[side][1] < 0:
        p = {a: np.array([v[0], -v[1]]) for a, v in p.items()}
    shift = np.array([min(v[0] for v in p.values()), min(v[1] for v in p.values())])
    return {a: v - shift for a, v in p.items()}


class SurveyTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.rng = np.random.default_rng(1)
        self.heights = {a: v[2] for a, v in TRUE.items()}

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_survey(self, files, **kw):
        links = {a: survey.read_links(f) for a, f in files.items()}
        return survey.survey(links, self.heights, CONTACT, **kw)

    def test_recovers_layout_and_offsets(self):
        res = self.run_survey(simulate(self.tmp, self.rng))
        expected = to_survey_frame(TRUE)
        for a in TRUE:
            with self.subTest(anchor=a):
                self.assertLess(np.linalg.norm(np.array(res.pos[a][:2]) - expected[a]), 0.35)
                self.assertAlmostEqual(res.pos[a][2], TRUE[a][2])
                self.assertAlmostEqual(res.offset_m[a], OFFSET[a], delta=0.2)
        self.assertLess(res.rms_m, 0.4)

    def test_clipped_close_up_is_recovered_from_other_anchors(self):
        files = simulate(self.tmp, self.rng)
        links = {a: survey.read_links(f) for a, f in files.items()}
        self.assertTrue(links[0][0].is_clipped)           # -2.8 m offset at 5 cm: clipped
        self.assertFalse(links[2][2].is_clipped)
        res = survey.survey(links, self.heights, CONTACT)
        self.assertAlmostEqual(res.offset_m[0], OFFSET[0], delta=0.2)
        self.assertTrue(any("anchor 0" in w and "clipped" in w for w in res.warnings))

    def test_other_axis_choice(self):
        res = self.run_survey(simulate(self.tmp, self.rng), origin=3, xaxis=2)
        expected = to_survey_frame(TRUE, origin=3, xaxis=2, side=0)
        for a in TRUE:
            self.assertLess(np.linalg.norm(np.array(res.pos[a][:2]) - expected[a]), 0.35)

    def test_missing_pair_still_solves(self):
        res = self.run_survey(simulate(self.tmp, self.rng, skip={(2, 5), (5, 2)}))
        self.assertNotIn((2, 5), res.pair_resid_m)
        expected = to_survey_frame(TRUE)
        self.assertLess(np.linalg.norm(np.array(res.pos[5][:2]) - expected[5]), 0.4)

    def test_needs_a_close_up_reference(self):
        files = simulate(self.tmp, self.rng)
        links = {a: survey.read_links(f) for a, f in files.items()}
        for a in links:
            links[a][a] = survey.Link(None, 0, 30, 10)          # every close-up clipped
        with self.assertRaises(survey.SurveyError):
            survey.survey(links, self.heights, CONTACT)

    def test_too_few_anchors(self):
        files = simulate(self.tmp, self.rng)
        links = {a: survey.read_links(files[a]) for a in (0, 1)}
        with self.assertRaises(survey.SurveyError):
            survey.survey(links, self.heights, CONTACT)

    def test_cli_writes_a_valid_config(self):
        files = simulate(self.tmp, self.rng)
        cfg = self.tmp / "anchors.json"
        shutil.copy(PROJECT / "config" / "anchors.json", cfg)
        args = [f"--at={a}={f}" for a, f in files.items()]
        args += [f"--z={a}={z}" for a, z in self.heights.items()]
        args += ["--contact", str(CONTACT), "--config", str(cfg), "--write"]
        self.assertEqual(survey.main(args), 0)

        room = load_config(cfg)                          # what gen_config will read
        self.assertEqual([a.id for a in room.anchors], [0, 1, 2, 3, 4, 5])
        expected = to_survey_frame(TRUE)
        for a in room.anchors:
            self.assertLess(np.linalg.norm(np.array([a.x, a.y]) - expected[a.id]), 0.35)
            self.assertAlmostEqual(a.cal_b_m, -OFFSET[a.id], delta=0.2)
        data = json.loads(cfg.read_text())
        self.assertIn("rssi", data["anchors"][0])        # untouched fields kept
        self.assertIn("_comment", data)


if __name__ == "__main__":
    unittest.main()
