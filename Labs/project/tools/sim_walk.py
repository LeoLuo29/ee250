"""Synthetic "walking" session in the real log format (milestone M2 -> M2b).

Simulates the mobile carried around the room: FTM ranges with noise and
occasional non-line-of-sight (NLOS) reflections that read too long, RSSI from
a path-loss model, some failed sessions, and the on-device pipeline
(ips_ref.Pipeline, identical math to the firmware) producing the POS lines.

The output replays in the visualizer with no hardware:

    python3 -m tools.sim_walk                       # writes eval/sample/synthetic_walk.csv
    visual/build/ips_visual --replay eval/sample/synthetic_walk.csv

It also prints the error of each method against the true path, a first
estimate of what accuracy to expect.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import argparse
import math
import sys
from datetime import datetime
from pathlib import Path

import numpy as np

from .ips_config import RoomCfg, load_config
from .ips_ref import Params, Pipeline
from .ips_serial import RangeRecord, format_record

PROJECT = Path(__file__).resolve().parent.parent
SPEED_OF_LIGHT = 299_792_458.0


def true_path(t: float, room: np.ndarray) -> np.ndarray:
    """A figure-eight around the room center at about chest height, with a
    slow up-and-down so z actually changes."""
    cx, cy = room[0] / 2, room[1] / 2
    ax, ay = room[0] * 0.32, room[1] * 0.30
    w = 2 * math.pi / 30.0                  # one figure-eight every 30 s
    return np.array([cx + ax * math.sin(w * t),
                     cy + ay * math.sin(2 * w * t) / 1.2,
                     1.0 + 0.3 * math.sin(2 * math.pi * t / 20.0)])


def simulate(cfg: RoomCfg, params: Params, seconds: float, seed: int,
             sigma_m: float, nlos_prob: float, fail_prob: float,
             frames: int) -> tuple[list[str], dict[str, list[tuple[float, float]]]]:
    rng = np.random.default_rng(seed)
    room = np.array(cfg.size)
    pipe = Pipeline(cfg, params)
    lines: list[str] = []
    errors: dict[str, list[tuple[float, float]]] = {m: [] for m in params.methods}

    t_ms = 1500                              # the mobile's uptime when ranging starts
    while t_ms < seconds * 1000 + 1500:
        for a in cfg.anchors:
            t_ms += int(rng.normal(70, 10))  # one FTM session
            p = true_path((t_ms - 1500) / 1000.0, room)
            d_true = float(np.linalg.norm(a.pos - p))
            if rng.random() < fail_prob:
                rec = RangeRecord(t_ms, a.id, None, None, None, 0,
                                  str(rng.choice(["noresp", "timeout", "novalid"])))
            else:
                d = d_true + rng.normal(0, sigma_m)
                if rng.random() < nlos_prob:
                    d += rng.uniform(0.5, 2.0)          # reflection: path too long
                d = max(d, 0.0)
                rssi = a.rssi_p0_dbm - 10 * a.rssi_n * math.log10(max(d_true, 0.1))
                rec = RangeRecord(
                    t_ms, a.id, float(round(d * 100)),
                    int(round(2 * d / SPEED_OF_LIGHT * 1e12)),
                    int(round(rssi + rng.normal(0, 4))),
                    frames - int(rng.integers(0, 3)), "ok")
            lines.append(format_record(rec))
            pipe.add_range(rec)

        truth = true_path((t_ms - 1500) / 1000.0, room)
        for pos in pipe.solve(t_ms):
            lines.append(format_record(pos))
            if pos.method == "ftm3d" and pos.x is not None:
                lines.append(
                    f"POS  x={pos.x:5.2f} m  y={pos.y:5.2f} m  "
                    f"z={(pos.z if pos.z is not None else math.nan):5.2f} m  "
                    f"(+/- {pos.sx or math.nan:.2f}, {pos.sy or math.nan:.2f}, "
                    f"{pos.sz or math.nan:.2f})  n={pos.n_anchors}  "
                    f"{'|'.join(pos.flags) or 'ok'}")
            if pos.x is not None and pos.y is not None:
                h = math.hypot(pos.x - truth[0], pos.y - truth[1])
                v = abs(pos.z - truth[2]) if pos.z is not None else math.nan
                errors[pos.method].append((h, v))
    return lines, errors


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Write a synthetic walking session log.")
    ap.add_argument("--config", type=Path, default=PROJECT / "config" / "anchors.json")
    ap.add_argument("--out", type=Path, default=PROJECT / "eval" / "sample" / "synthetic_walk.csv")
    ap.add_argument("--seconds", type=float, default=60.0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--sigma", type=float, default=0.4, help="FTM range noise, meters")
    ap.add_argument("--nlos", type=float, default=0.15, help="chance a range is a long reflection")
    ap.add_argument("--fail", type=float, default=0.03, help="chance an FTM session fails")
    ap.add_argument("--frames", type=int, default=16)
    args = ap.parse_args(argv)

    cfg = load_config(args.config)
    lines, errors = simulate(cfg, Params(), args.seconds, args.seed,
                             args.sigma, args.nlos, args.fail, args.frames)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    header = [
        f"# IPS log started {datetime.now().isoformat(timespec='seconds')}",
        "# source: SYNTHETIC (tools/sim_walk.py), not real hardware",
        f"# sim: seconds={args.seconds} seed={args.seed} sigma={args.sigma} m "
        f"nlos={args.nlos} fail={args.fail} frames={args.frames}",
    ]
    args.out.write_text("\n".join(header + lines) + "\n")
    print(f"wrote {args.out} ({len(lines)} lines)", file=sys.stderr)

    print("error vs. true path (m)       horizontal: median  p90 | vertical: median  p90",
          file=sys.stderr)
    for method, errs in errors.items():
        if not errs:
            continue
        h = np.array([e[0] for e in errs])
        v = np.array([e[1] for e in errs])
        v = v[~np.isnan(v)]
        vtxt = (f"{np.median(v):6.2f} {np.percentile(v, 90):5.2f}"
                if method != "fixedz" and len(v) else "     -     -")
        print(f"  {method:7s} ({len(h):4d} fixes)       "
              f"{np.median(h):6.2f} {np.percentile(h, 90):5.2f} |          {vtxt}",
              file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
