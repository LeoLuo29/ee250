"""Side-by-side health check of mobile logs: session timing, failures and
range spread per anchor, and how much the shown position jumps.

Made to compare runs at different update rates (e.g. 4 Hz vs 14 Hz) and
tell a RADIO problem from a FILTERING problem:

  - radio/scheduling trouble shows up as long gaps between sessions,
    "timeout" results and a higher failure share at the faster setting;
  - filtering trouble shows up as normal timing and failure share, but a
    larger "jump/0.25 s" (best measured with the mobile sitting still).

    python3 -m tools.log_stats eval/logs/rate4hz.csv eval/logs/rate14hz.csv
    python3 -m tools.log_stats eval/logs/still.csv --at 2.5,2.0,0.75

--at X,Y,Z (the mobile sat still there) adds each anchor's true distance
from config/anchors.json next to its median reading.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import argparse
import math
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

from .ips_config import RoomCfg, load_config
from .ips_serial import PosRecord, RangeRecord, parse_line

PROJECT = Path(__file__).resolve().parent.parent
SCREEN_DT_MS = 250   # sample the shown position at 4 Hz to measure jumps


@dataclass
class AnchorStats:
    sessions: int = 0
    ok: int = 0
    median_m: float = math.nan
    sd_m: float = math.nan


@dataclass
class LogStats:
    seconds: float = 0.0
    sessions: int = 0
    statuses: Counter = field(default_factory=Counter)
    gap_ms: dict[str, float] = field(default_factory=dict)   # median, p90, max
    pos_hz: float = math.nan
    jump_m: float = math.nan       # RMS move of the shown ftm3d position per 0.25 s
    anchors: dict[int, AnchorStats] = field(default_factory=dict)

    @property
    def fail_pct(self) -> float:
        return 100.0 * (self.sessions - self.statuses["ok"]) / self.sessions if self.sessions else math.nan

    @property
    def rate_hz(self) -> float:
        return self.sessions / self.seconds if self.seconds > 0 else math.nan


def shown_jump(pos: list[PosRecord]) -> float:
    """RMS distance the position on screen moves per SCREEN_DT_MS (from 1 s
    in, so the filters have started). NaN if there is too little data."""
    pts = [(p.t_ms, p.x, p.y) for p in pos if p.has_xy]
    if len(pts) < 3:
        return math.nan
    a = np.array(pts, float)
    ticks = np.arange(a[0, 0] + 1000, a[-1, 0], SCREEN_DT_MS)
    if len(ticks) < 2:
        return math.nan
    shown = a[np.searchsorted(a[:, 0], ticks, side="right") - 1, 1:]
    return float(np.sqrt(np.mean(np.sum(np.diff(shown, axis=0) ** 2, axis=1))))


def analyze(lines) -> LogStats:
    rng: list[RangeRecord] = []
    pos: list[PosRecord] = []
    for line in lines:
        rec = parse_line(line)
        if isinstance(rec, RangeRecord):
            rng.append(rec)
        elif isinstance(rec, PosRecord) and rec.method == "ftm3d":
            pos.append(rec)

    s = LogStats()
    if not rng:
        return s
    t = np.array([r.t_ms for r in rng], float)
    s.sessions = len(rng)
    s.seconds = (t[-1] - t[0]) / 1000.0
    s.statuses = Counter(r.status for r in rng)
    if len(t) > 1:
        gaps = np.diff(t)
        s.gap_ms = {"median": float(np.median(gaps)), "p90": float(np.percentile(gaps, 90)),
                    "max": float(gaps.max())}
    if len(pos) > 1 and pos[-1].t_ms > pos[0].t_ms:
        s.pos_hz = len({p.t_ms for p in pos}) / ((pos[-1].t_ms - pos[0].t_ms) / 1000.0)
    s.jump_m = shown_jump(pos)
    for aid in sorted({r.anchor for r in rng}):
        mine = [r for r in rng if r.anchor == aid]
        d = np.array([r.dist_cm / 100.0 for r in mine if r.ok])
        s.anchors[aid] = AnchorStats(len(mine), len(d),
                                     float(np.median(d)) if len(d) else math.nan,
                                     float(np.std(d)) if len(d) else math.nan)
    return s


def report(name: str, s: LogStats, cfg: RoomCfg | None, at: np.ndarray | None) -> str:
    f = lambda v, fmt: "-" if v is None or (isinstance(v, float) and math.isnan(v)) else format(v, fmt)  # noqa: E731
    if not s.sessions:
        return f"{name}: no RNG lines\n"
    g = s.gap_ms
    out = [f"{name}",
           f"  {s.sessions} sessions in {s.seconds:.1f} s = {s.rate_hz:.1f} ranges/s; "
           f"positions {f(s.pos_hz, '.1f')} Hz",
           f"  gap between sessions: median {f(g.get('median'), '.0f')} ms, "
           f"p90 {f(g.get('p90'), '.0f')} ms, max {f(g.get('max'), '.0f')} ms",
           f"  failed: {s.fail_pct:.0f} %  ("
           + ", ".join(f"{k} {v}" for k, v in s.statuses.most_common() if k != "ok") + ")",
           f"  shown position jump per 0.25 s (RMS): {f(s.jump_m, '.2f')} m"
           + ("" if math.isnan(s.jump_m) else "   <- compare with the mobile held still"),
           "  anchor   ok/sessions   median     spread (SD)" + ("   true" if at is not None else "")]
    pos = {a.id: a.pos for a in cfg.anchors} if cfg else {}
    for aid, a in s.anchors.items():
        true = ""
        if at is not None and aid in pos:
            true = f"   {np.linalg.norm(pos[aid] - at):5.2f} m"
        out.append(f"  {aid:4d}     {a.ok:4d}/{a.sessions:<4d}    {f(a.median_m, '5.2f')} m    "
                   f"{f(a.sd_m, '4.2f')} m{true}")
    return "\n".join(out) + "\n"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Compare mobile logs: timing, failures, spread, jumps.")
    ap.add_argument("logs", nargs="+", type=Path)
    ap.add_argument("--at", help="X,Y,Z in meters where the mobile sat still")
    ap.add_argument("--config", type=Path, default=PROJECT / "config" / "anchors.json")
    args = ap.parse_args(argv)

    at = None
    cfg = None
    if args.at:
        at = np.array([float(v) for v in args.at.split(",")])
        if at.shape != (3,):
            ap.error("--at needs X,Y,Z")
        cfg = load_config(args.config)
    for path in args.logs:
        print(report(str(path), analyze(path.read_text(errors="replace").splitlines()), cfg, at))
    return 0


if __name__ == "__main__":
    sys.exit(main())
