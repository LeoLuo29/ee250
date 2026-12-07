"""Synthetic "walking" session in the real log format (milestone M2 -> M2b).

Simulates the mobile carried around the room: FTM ranges with noise and
occasional non-line-of-sight (NLOS) reflections that read too long, RSSI from
a path-loss model, failed sessions that cost the full timeout, and the
on-device pipeline (ips_ref.Pipeline, identical math to the firmware)
producing the POS lines.

Session timing follows what the hardware showed on 2026-12-04: the responder
sends FTM frames in bursts of 8, 100 ms apart, so 8 frames take ~70 ms and
16 frames ~210 ms per anchor.

    python3 -m tools.sim_walk                        # writes eval/sample/synthetic_walk.csv
    python3 -m tools.sim_walk --compare              # old vs. new settings: error and lag
    visual/build/ips_visual --replay eval/sample/synthetic_walk.csv

It prints each method's error against the true path and its LAG: the time
shift that best lines the estimated path up with the true one.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import argparse
import math
import sys
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path

import numpy as np

from .ips_config import RoomCfg, load_config
from .ips_ref import MODE_PREDICTED, PARAMS_BEFORE, Params, Pipeline, SolveClock
from .ips_serial import RangeRecord, format_record

PROJECT = Path(__file__).resolve().parent.parent
SPEED_OF_LIGHT = 299_792_458.0
FRAMES_PER_BURST = 8
BURST_GAP_MS = 100


def session_ms(frames: int) -> float:
    """Typical time of one successful FTM session (fit to the 2026-12-04 logs)."""
    bursts = math.ceil(frames / FRAMES_PER_BURST)
    return 40 + 30 * bursts + BURST_GAP_MS * (bursts - 1)


def true_path(t: float, room: np.ndarray) -> np.ndarray:
    """A figure-eight around the room center at about chest height, with a
    slow up-and-down so z actually changes."""
    cx, cy = room[0] / 2, room[1] / 2
    ax, ay = room[0] * 0.32, room[1] * 0.30
    w = 2 * math.pi / 30.0                  # one figure-eight every 30 s
    return np.array([cx + ax * math.sin(w * t),
                     cy + ay * math.sin(2 * w * t) / 1.2,
                     1.0 + 0.3 * math.sin(2 * math.pi * t / 20.0)])


@dataclass
class Track:
    """Estimated positions of one method over time, for scoring."""
    t: list[float] = field(default_factory=list)
    est: list[np.ndarray] = field(default_factory=list)


def simulate(cfg: RoomCfg, params: Params, seconds: float, seed: int,
             sigma_m: float, nlos_prob: float, fail_prob: float, frames: int,
             timeout_ms: int = 500) -> tuple[list[str], dict[str, Track]]:
    rng = np.random.default_rng(seed)
    room = np.array(cfg.size)
    pipe = Pipeline(cfg, params)
    lines: list[str] = []
    tracks: dict[str, Track] = {m: Track() for m in ("ftm3d", "fixedz", "rssi", "delta")}
    t0 = 1500                                # the mobile's uptime when ranging starts

    def emit(t_ms: int, records=None) -> None:
        for pos in (pipe.solve(t_ms) if records is None else records):
            lines.append(format_record(pos))
            if pos.method == "ftm3d" and pos.x is not None:
                z = pos.z if pos.z is not None else math.nan
                lines.append(
                    f"POS  x={pos.x:5.2f} m  y={pos.y:5.2f} m  z={z:5.2f} m  "
                    f"(+/- {pos.sx or math.nan:.2f}, {pos.sy or math.nan:.2f}, "
                    f"{pos.sz or math.nan:.2f})  n={pos.n_anchors}  "
                    f"{'|'.join(pos.flags) or 'ok'}")
            if pos.x is not None and pos.y is not None:
                tr = tracks[pos.method]
                tr.t.append((t_ms - t0) / 1000.0)
                tr.est.append(np.array([pos.x, pos.y,
                                        pos.z if pos.z is not None else math.nan]))

    # Output pacing, as on the board: measured mode solves on ranges, at most
    # rate_hz; predicted mode solves on every range silently and prints on a
    # rate_hz timer, moving the last fix along the tracker's velocity.
    predicted = params.solve_every_range and params.mode == MODE_PREDICTED
    clock = SolveClock(params.rate_hz)
    period_us = 1_000_000 // params.rate_hz
    next_tick_us = t0 * 1000 + period_us
    fresh = False

    t_ms = t0
    while t_ms < seconds * 1000 + t0:
        for a in cfg.anchors:
            failed = rng.random() < fail_prob
            status = str(rng.choice(["noresp", "timeout", "novalid"])) if failed else "ok"
            dur = timeout_ms if status == "timeout" else session_ms(frames)
            t_ms += max(1, int(round(dur + rng.normal(0, 8))))
            p = true_path((t_ms - t0) / 1000.0, room)
            d_true = float(np.linalg.norm(a.pos - p))
            if failed:
                rec = RangeRecord(t_ms, a.id, None, None, None, 0, status)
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
            while predicted and next_tick_us < t_ms * 1000:   # ticks before this range
                tick_ms = next_tick_us // 1000
                emit(tick_ms, pipe.predict(tick_ms, stale=not fresh))
                fresh = False
                next_tick_us += period_us
            lines.append(format_record(rec))
            pipe.add_range(rec)
            if predicted:
                pipe.solve(t_ms)
                fresh = True
            elif params.solve_every_range and clock.due(t_ms):
                emit(t_ms)
        if not params.solve_every_range:
            emit(t_ms)
    return lines, tracks


def score(track: Track, room: np.ndarray, three_d: bool) -> dict[str, float]:
    """Error against the true path, and the lag that best explains it."""
    if not track.t:
        return {}
    t = np.array(track.t)
    est = np.array(track.est)
    truth = np.array([true_path(ti, room) for ti in t])
    h = np.hypot(est[:, 0] - truth[:, 0], est[:, 1] - truth[:, 1])
    v = np.abs(est[:, 2] - truth[:, 2]) if three_d else np.array([])
    v = v[~np.isnan(v)]

    # Lag: compare the estimate at t with the truth at t - tau; the tau with
    # the smallest mean horizontal error is how far behind the estimate runs.
    best_tau, best_err = 0.0, math.inf
    for tau in np.arange(0.0, 4.0, 0.05):
        shifted = np.array([true_path(ti - tau, room) for ti in t])
        err = float(np.mean(np.hypot(est[:, 0] - shifted[:, 0], est[:, 1] - shifted[:, 1])))
        if err < best_err:
            best_tau, best_err = float(tau), err
    rate = (len(t) - 1) / (t[-1] - t[0]) if len(t) > 1 and t[-1] > t[0] else math.nan
    return {"rate_hz": rate, "h_med": float(np.median(h)), "h_p90": float(np.percentile(h, 90)),
            "v_med": float(np.median(v)) if len(v) else math.nan, "lag_s": best_tau}


def print_scores(title: str, tracks: dict[str, Track], room: np.ndarray) -> None:
    print(f"{title}\n  method   updates   horiz. error median / p90   lag    vert. median",
          file=sys.stderr)
    for method, tr in tracks.items():
        s = score(tr, room, method != "fixedz")
        if not s:
            continue
        v = f"{s['v_med']:5.2f} m" if not math.isnan(s["v_med"]) else "    -"
        print(f"  {method:7s} {s['rate_hz']:5.1f} Hz     {s['h_med']:5.2f} m / {s['h_p90']:5.2f} m"
              f"     {s['lag_s']:4.2f} s   {v}", file=sys.stderr)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Write a synthetic walking session log.")
    ap.add_argument("--config", type=Path, default=PROJECT / "config" / "anchors.json")
    ap.add_argument("--out", type=Path, default=PROJECT / "eval" / "sample" / "synthetic_walk.csv")
    ap.add_argument("--seconds", type=float, default=60.0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--sigma", type=float, default=0.4, help="FTM range noise, meters")
    ap.add_argument("--nlos", type=float, default=0.15, help="chance a range is a long reflection")
    ap.add_argument("--fail", type=float, default=0.05, help="chance an FTM session fails")
    ap.add_argument("--frames", type=int, default=8)
    ap.add_argument("--timeout", type=int, default=500, help="FTM session timeout, ms")
    ap.add_argument("--compare", action="store_true",
                    help="also simulate the settings before the latency changes and compare")
    args = ap.parse_args(argv)

    cfg = load_config(args.config)
    room = np.array(cfg.size)
    lines, tracks = simulate(cfg, Params(), args.seconds, args.seed, args.sigma,
                             args.nlos, args.fail, args.frames, args.timeout)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    header = [
        f"# IPS log started {datetime.now().isoformat(timespec='seconds')}",
        "# source: SYNTHETIC (tools/sim_walk.py), not real hardware",
        f"# sim: seconds={args.seconds} seed={args.seed} sigma={args.sigma} m "
        f"nlos={args.nlos} fail={args.fail} frames={args.frames} timeout={args.timeout} ms",
    ]
    args.out.write_text("\n".join(header + lines) + "\n")
    print(f"wrote {args.out} ({len(lines)} lines)\n", file=sys.stderr)

    if args.compare:
        _, before = simulate(cfg, PARAMS_BEFORE, args.seconds, args.seed, args.sigma,
                             args.nlos, args.fail, frames=16, timeout_ms=2000)
        print_scores("BEFORE (16 frames, 2 s timeout, solve per round, median 5, "
                     "EMA 0.4, no tracker):", before, room)
        print(file=sys.stderr)
    print_scores("NOW (current settings):", tracks, room)
    return 0


if __name__ == "__main__":
    sys.exit(main())
