"""NumPy reference implementation of the mobile's positioning pipeline
(engineering prompt, section 6): per-anchor filtering, calibration, the
ftm3d / fixedz / rssi solvers with blocked-anchor rejection, the DOP
uncertainty, and the alpha-beta position tracker.

It mirrors mobile/main/ips_solver.c, ips_filter.c and ips_pipeline.c step
for step, so the same ranges give the same answer within 1 mm (checked by
tests/test_ips_ref.py, which compiles the C code for the PC). Uses:

  - re-running every method offline on logged RNG lines (replay_log),
  - generating synthetic data (sim_walk.py),
  - trying filter settings without reflashing.

If you change the math here, change the C files the same way.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from typing import Iterable, Iterator

import numpy as np

from .ips_config import RoomCfg
from .ips_serial import PosRecord, RangeRecord, Record

# Same values as ips_solver.h / ips_filter.h.
GN_STEP_TOL_M = 1e-4
EPS = 1e-9
MEDIAN_MAX = 7

FLAG_BAD_GEOMETRY = "BAD_GEOMETRY"
FLAG_Z_CLAMPED = "Z_CLAMPED"
FLAG_XY_CLAMPED = "XY_CLAMPED"
FLAG_FEW_ANCHORS = "FEW_ANCHORS"
FLAG_NLOS_DROPPED = "NLOS_DROPPED"
_FLAG_ORDER = (FLAG_BAD_GEOMETRY, FLAG_Z_CLAMPED, FLAG_XY_CLAMPED, FLAG_FEW_ANCHORS,
               FLAG_NLOS_DROPPED)


@dataclass(frozen=True)
class Params:
    """Mirror of the mobile's menuconfig "IPS mobile" settings (same defaults)."""

    solve_every_range: bool = True   # CONFIG_IPS_SOLVE_EVERY_RANGE
    solve_period_ms: int = 250       # CONFIG_IPS_SOLVE_PERIOD_MS (0 = after every range)
    median_len: int = 3              # CONFIG_IPS_MEDIAN_LEN
    ema_tau_ms: int = 300            # CONFIG_IPS_EMA_TAU_MS
    stale_ms: int = 1500             # CONFIG_IPS_STALE_MS
    nlos_max_drop: int = 1           # CONFIG_IPS_NLOS_MAX_DROP
    nlos_resid_m: float = 0.50       # CONFIG_IPS_NLOS_RESIDUAL_CM / 100
    track: bool = True               # CONFIG_IPS_TRACK_ENABLE
    track_tau_ms: int = 1000         # CONFIG_IPS_TRACK_TAU_MS
    track_max_speed: float = 2.50    # CONFIG_IPS_TRACK_MAX_SPEED_CMPS / 100
    track_reset_ms: int = 2000       # CONFIG_IPS_TRACK_RESET_MS
    sigma_r_m: float = 1.00          # CONFIG_IPS_SIGMA_R_CM / 100
    rssi_sigma_m: float = 3.00       # CONFIG_IPS_RSSI_SIGMA_CM / 100
    z_assumed_m: float = 0.75        # CONFIG_IPS_Z_ASSUMED_CM / 100
    max_iter: int = 10               # CONFIG_IPS_GN_MAX_ITER
    cond_max: float = 10000.0        # CONFIG_IPS_COND_MAX
    methods: tuple[str, ...] = ("ftm3d", "fixedz", "rssi")


# The settings before the 2026-12-04 latency changes (for comparisons).
# Its EMA weight of 0.40 per sample, at one sample per anchor every ~1.05 s
# (5 anchors x 210 ms), is a time constant of about 2 s.
PARAMS_BEFORE = Params(solve_every_range=False, median_len=5, ema_tau_ms=2000,
                       stale_ms=3000, nlos_max_drop=0, track=False)


@dataclass
class Fix:
    """One solution. NaN means unknown (printed as an empty field)."""

    p: np.ndarray = field(default_factory=lambda: np.full(3, np.nan))
    s: np.ndarray = field(default_factory=lambda: np.full(3, np.nan))
    residual_m: float = math.nan
    n: int = 0
    flags: set[str] = field(default_factory=set)

    def flags_str(self) -> str:
        return "|".join(f for f in _FLAG_ORDER if f in self.flags)


# ---------------------------------------------------------------------------
# Solver (mirrors ips_solver.c)
# ---------------------------------------------------------------------------

def _cond(m: np.ndarray) -> float:
    ev = np.abs(np.linalg.eigvalsh(m))
    hi, lo = ev.max(), ev.min()
    if hi <= 0.0 or lo <= EPS * hi:
        return math.inf
    return float(hi / lo)


def _solve(a: np.ndarray, b: np.ndarray) -> np.ndarray | None:
    """Like gauss_solve(): None if a is singular relative to its largest entry."""
    scale = np.abs(a).max()
    if scale <= 0.0:
        return None
    # Partial-pivot elimination (what gauss_solve does), as an explicit loop
    # so the singularity test matches the C code exactly.
    m = a.shape[0]
    M = np.hstack([a.astype(float), b.reshape(-1, 1).astype(float)])
    for col in range(m):
        piv = col + int(np.argmax(np.abs(M[col:, col])))
        if abs(M[piv, col]) <= EPS * scale:
            return None
        if piv != col:
            M[[col, piv]] = M[[piv, col]]
        for r in range(col + 1, m):
            M[r, col:] -= (M[r, col] / M[col, col]) * M[col, col:]
    x = np.zeros(m)
    for r in range(m - 1, -1, -1):
        x[r] = (M[r, m] - M[r, r + 1:m] @ x[r + 1:]) / M[r, r]
    return x


def _linear_guess(pts: np.ndarray, r: np.ndarray, cond_max: float) -> np.ndarray | None:
    """2 (a_i - a_0) . p = r_0^2 - r_i^2 + |a_i|^2 - |a_0|^2, least squares."""
    A = 2.0 * (pts[1:] - pts[0])
    b = r[0] ** 2 - r[1:] ** 2 + np.sum(pts[1:] ** 2, axis=1) - np.sum(pts[0] ** 2)
    AtA = A.T @ A
    if not _cond(AtA) <= cond_max:
        return None
    return _solve(AtA, A.T @ b)


def _clamp(p: np.ndarray, room: np.ndarray) -> np.ndarray:
    """Clamps p in place; returns a bool mask of the axes that moved."""
    low, high = p < 0.0, p > room
    p[low] = 0.0
    p[high] = room[high]
    return low | high


def _normal_equations(pts: np.ndarray, r: np.ndarray, p: np.ndarray):
    diff = p - pts
    dist = np.linalg.norm(diff, axis=1)
    keep = dist >= EPS
    u = diff[keep] / dist[keep, None]
    res = dist[keep] - r[keep]
    return u.T @ u, u.T @ res


def _gauss_newton(pts: np.ndarray, r: np.ndarray, room: np.ndarray,
                  max_iter: int, p: np.ndarray) -> np.ndarray:
    last_clamp = _clamp(p, room)
    for _ in range(max_iter):
        JtJ, Jtr = _normal_equations(pts, r, p)
        step = _solve(JtJ, -Jtr)
        if step is None:
            break
        prev = p.copy()
        p += step
        last_clamp = _clamp(p, room)
        if np.linalg.norm(p - prev) < GN_STEP_TOL_M:
            break
    return last_clamp


def _dop_sigma(pts: np.ndarray, r: np.ndarray, p: np.ndarray, sigma_r: float) -> np.ndarray:
    JtJ, _ = _normal_equations(pts, r, p)
    m = JtJ.shape[0]
    Q = np.zeros((m, m))
    for c in range(m):          # column by column, like mat_inverse()
        col = _solve(JtJ, np.eye(m)[c])
        if col is None:
            return np.full(m, np.nan)
        Q[:, c] = col
    q = np.diag(Q)
    return np.where(q >= 0.0, sigma_r * np.sqrt(np.abs(q)), np.nan)


def _rms(pts: np.ndarray, r: np.ndarray, p: np.ndarray) -> float:
    res = np.linalg.norm(p - pts, axis=1) - r
    return float(np.sqrt(np.mean(res ** 2))) if len(r) else math.nan


def solve_fixedz(room: np.ndarray, anchors: np.ndarray, d: np.ndarray,
                 sigma_r: float, z_assumed: float, max_iter: int = 10,
                 cond_max: float = 10000.0) -> Fix:
    """x, y with the mobile assumed at height z_assumed (n >= 3)."""
    anchors, d = np.asarray(anchors, float).reshape(-1, 3), np.asarray(d, float)
    fix = Fix(n=len(d))
    if len(d) < 3:
        fix.flags.add(FLAG_FEW_ANCHORS)
        return fix
    h2 = d ** 2 - (z_assumed - anchors[:, 2]) ** 2
    h = np.where(h2 > 0.0, np.sqrt(np.abs(h2)), 0.0)
    pts = anchors[:, :2]
    p = _linear_guess(pts, h, cond_max)
    if p is None:
        fix.flags.add(FLAG_BAD_GEOMETRY)
        return fix
    if _gauss_newton(pts, h, np.asarray(room[:2], float), max_iter, p).any():
        fix.flags.add(FLAG_XY_CLAMPED)
    fix.p = np.array([p[0], p[1], z_assumed])
    fix.s = np.append(_dop_sigma(pts, h, p, sigma_r), np.nan)
    fix.residual_m = _rms(pts, h, p)
    return fix


def solve_3d(room: np.ndarray, anchors: np.ndarray, d: np.ndarray,
             sigma_r: float, z_fallback: float, max_iter: int = 10,
             cond_max: float = 10000.0) -> Fix:
    """Full 3D position (n >= 4). Coplanar anchors: x, y from fixedz, z = NaN."""
    anchors, d = np.asarray(anchors, float).reshape(-1, 3), np.asarray(d, float)
    room = np.asarray(room, float)
    fix = Fix(n=len(d))
    if len(d) < 4:
        fix.flags.add(FLAG_FEW_ANCHORS)
        return fix
    p = _linear_guess(anchors, d, cond_max)
    if p is None:
        fix = solve_fixedz(room, anchors, d, sigma_r, z_fallback, max_iter, cond_max)
        fix.p[2] = np.nan
        fix.flags.add(FLAG_BAD_GEOMETRY)
        return fix
    clamp = _gauss_newton(anchors, d, room, max_iter, p)
    if clamp[:2].any():
        fix.flags.add(FLAG_XY_CLAMPED)
    if clamp[2]:
        fix.flags.add(FLAG_Z_CLAMPED)
    fix.p = p
    fix.s = _dop_sigma(anchors, d, p, sigma_r)
    fix.residual_m = _rms(anchors, d, p)
    return fix


def _solved(fix: Fix) -> bool:
    """True where the C solver would have returned IPS_OK."""
    if FLAG_FEW_ANCHORS in fix.flags:
        return False
    return not (FLAG_BAD_GEOMETRY in fix.flags and np.isnan(fix.p[0]))


def solve_robust(three_d: bool, room: np.ndarray, anchors: np.ndarray, d: np.ndarray,
                 sigma_r: float, z: float, max_iter: int = 10, cond_max: float = 10000.0,
                 max_drop: int = 1, resid_max_m: float = 0.5) -> Fix:
    """Like solve_3d / solve_fixedz, but drops blocked (NLOS) anchors: while the
    RMS residual is above resid_max_m and there are spare anchors, re-solve
    without each anchor in turn and keep the best fit (mirrors ips_solve_robust)."""
    solve = solve_3d if three_d else solve_fixedz
    wa = np.asarray(anchors, float).reshape(-1, 3)
    wd = np.asarray(d, float)
    fix = solve(room, wa, wd, sigma_r, z, max_iter, cond_max)
    ok = _solved(fix)
    min_n = 4 if three_d else 3
    for _ in range(max_drop):
        if not ok or not fix.residual_m > resid_max_m or len(wd) - 1 < min_n:
            break
        best, best_i = None, -1
        for skip in range(len(wd)):
            keep = np.arange(len(wd)) != skip
            trial = solve(room, wa[keep], wd[keep], sigma_r, z, max_iter, cond_max)
            if not _solved(trial) or math.isnan(trial.residual_m):
                continue
            if best is None or trial.residual_m < best.residual_m:
                best, best_i = trial, skip
        if best is None or not best.residual_m < fix.residual_m:
            break
        fix = best
        fix.flags.add(FLAG_NLOS_DROPPED)
        keep = np.arange(len(wd)) != best_i
        wa, wd = wa[keep], wd[keep]
    return fix


def rssi_to_dist(rssi_dbm: float, p0_dbm: float, n_exp: float) -> float:
    return 10.0 ** ((p0_dbm - rssi_dbm) / (10.0 * n_exp)) if n_exp > 0 else math.nan


# ---------------------------------------------------------------------------
# Filters (mirror ips_filter.c)
# ---------------------------------------------------------------------------

def ema_weight(dt_ms: float, tau_ms: float) -> float:
    """Weight of a new sample in an EMA with time constant tau_ms, dt_ms after
    the previous one (mirrors ips_ema_weight). Defined in time, not per
    sample, so the smoothing lasts the same number of seconds at any update
    rate. tau_ms <= 0: no smoothing (weight 1)."""
    if tau_ms <= 0:
        return 1.0
    return 1.0 - math.exp(-max(dt_ms, 0.0) / tau_ms)


class MedianEma:
    """Median of the last `length` samples, then an EMA with time constant
    tau_ms; restarts after a long gap."""

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self.win: list[float] = []
        self.ema = math.nan
        self.last_ms: int | None = None

    @property
    def has_value(self) -> bool:
        return self.last_ms is not None

    def add(self, sample: float, t_ms: int, tau_ms: float, reset_after_ms: int,
            length: int = 3) -> float:
        length = min(max(length, 1), MEDIAN_MAX)
        if self.last_ms is not None and t_ms - self.last_ms > reset_after_ms:
            self.reset()
        self.win.append(sample)
        if len(self.win) > length:
            self.win.pop(0)
        med = float(np.median(self.win))
        if self.last_ms is None:
            self.ema = med
        else:
            w = ema_weight(t_ms - self.last_ms, tau_ms)
            self.ema = w * med + (1.0 - w) * self.ema
        self.last_ms = t_ms
        return self.ema

    def fresh(self, now_ms: int, max_age_ms: int) -> bool:
        return self.last_ms is not None and now_ms - self.last_ms <= max_age_ms


def _clampf(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)


def tracker_gains(dt_ms: float, tau_ms: float) -> tuple[float, float]:
    """Alpha and beta of a critically damped alpha-beta filter with time
    constant tau_ms, for an update dt_ms after the last (mirrors
    ips_tracker_gains): theta = exp(-dt/tau), alpha = 1 - theta^2,
    beta = (1 - theta)^2. tau_ms <= 0: no smoothing (alpha = beta = 1)."""
    theta = math.exp(-dt_ms / tau_ms) if tau_ms > 0 else 0.0
    return 1.0 - theta * theta, (1.0 - theta) ** 2


class AlphaBeta:
    """Alpha-beta position tracker (mirrors ips_tracker_update). Per axis:
    predict x + v*dt, then correct by the error r = meas - prediction:
    x = pred + alpha*r, v = v + (beta/dt)*r, with alpha and beta from the
    time constant tau_ms and dt (tracker_gains). Restarts after a long gap."""

    def __init__(self, tau_ms: float, max_speed: float, reset_after_ms: int):
        self.tau_ms = tau_ms
        self.max_speed, self.reset_after_ms = max_speed, reset_after_ms
        self.has_value = False
        self.last_ms = 0
        self.x = [0.0, 0.0, 0.0]
        self.v = [0.0, 0.0, 0.0]

    def update(self, meas, m: int, t_ms: int, room) -> list[float]:
        dt_ms = t_ms - self.last_ms
        if not self.has_value or dt_ms > self.reset_after_ms or dt_ms < 0:
            self.v = [0.0, 0.0, 0.0]
            for k in range(m):
                self.x[k] = _clampf(float(meas[k]), 0.0, float(room[k]))
            self.has_value = True
            self.last_ms = t_ms
            return self.x[:m]
        if dt_ms > 0:   # same timestamp twice: no time has passed, keep the estimate
            dt = dt_ms / 1000.0
            alpha, beta = tracker_gains(dt_ms, self.tau_ms)
            for k in range(m):
                pred = self.x[k] + self.v[k] * dt
                r = float(meas[k]) - pred
                self.x[k] = _clampf(pred + alpha * r, 0.0, float(room[k]))
                self.v[k] = _clampf(self.v[k] + (beta / dt) * r,
                                    -self.max_speed, self.max_speed)
        self.last_ms = t_ms
        return self.x[:m]


class SolveClock:
    """When to solve in per-range mode (mirrors solve_due() in mobile_main.c):
    at most once per period_ms, on the first range at or after each due time.
    Due times advance by exactly period_ms, so the average rate is 1/period
    even though ranges arrive every ~70 ms. period_ms <= 0: every range."""

    def __init__(self, period_ms: int):
        self.period_ms = period_ms
        self.next_ms: int | None = None

    def due(self, t_ms: int) -> bool:
        if self.period_ms <= 0:
            return True
        if self.next_ms is not None and t_ms < self.next_ms:
            return False
        self.next_ms = (t_ms if self.next_ms is None else self.next_ms) + self.period_ms
        if self.next_ms <= t_ms:          # fell behind (e.g. a scan): start again from now
            self.next_ms = t_ms + self.period_ms
        return True


# ---------------------------------------------------------------------------
# Whole pipeline (mirrors ips_pipeline.c)
# ---------------------------------------------------------------------------

class Pipeline:
    """Feed RNG records in with add_range(); call solve(t_ms) whenever the
    mobile would (after every range, or at the end of each round)."""

    def __init__(self, cfg: RoomCfg, params: Params = Params()) -> None:
        self.cfg = cfg
        self.params = params
        self.room = np.array(cfg.size, float)
        self.dist = {a.id: MedianEma() for a in cfg.anchors}
        self.rssi = {a.id: MedianEma() for a in cfg.anchors}
        p = params
        self.trackers = {m: AlphaBeta(p.track_tau_ms, p.track_max_speed, p.track_reset_ms)
                         for m in ("ftm3d", "fixedz", "rssi")}

    def add_range(self, rec: RangeRecord) -> None:
        if rec.anchor not in self.dist or not rec.ok:
            return
        p = self.params
        self.dist[rec.anchor].add(rec.dist_cm / 100.0, rec.t_ms, p.ema_tau_ms, p.stale_ms,
                                  p.median_len)
        if rec.rssi is not None:
            self.rssi[rec.anchor].add(float(rec.rssi), rec.t_ms, p.ema_tau_ms, p.stale_ms,
                                      p.median_len)

    def _collect(self, filters: dict[int, MedianEma], t_ms: int, to_dist):
        pos, d = [], []
        for a in self.cfg.anchors:            # same order as IPS_ANCHORS[]
            f = filters[a.id]
            if not f.fresh(t_ms, self.params.stale_ms):
                continue
            di = to_dist(a, f.ema)
            if not di >= 0.0:
                continue
            pos.append(a.pos)
            d.append(di)
        return np.array(pos).reshape(-1, 3), np.array(d)

    def _track(self, method: str, three_d: bool, t_ms: int, fix: Fix) -> None:
        if not self.params.track or np.isnan(fix.p[0]) or np.isnan(fix.p[1]):
            return
        m = 3 if three_d and not np.isnan(fix.p[2]) else 2
        out = self.trackers[method].update(fix.p, m, t_ms, self.room)
        fix.p = fix.p.copy()
        fix.p[:m] = out

    def solve(self, t_ms: int) -> list[PosRecord]:
        p = self.params
        out: list[PosRecord] = []
        pos, d = self._collect(self.dist, t_ms, lambda a, v: a.cal_a * v + a.cal_b_m)
        # ftm3d is always computed (the firmware always prints it).
        fix = solve_robust(True, self.room, pos, d, p.sigma_r_m, p.z_assumed_m,
                           p.max_iter, p.cond_max, p.nlos_max_drop, p.nlos_resid_m)
        self._track("ftm3d", True, t_ms, fix)
        out.append(to_record(t_ms, "ftm3d", fix))
        if "fixedz" in p.methods:
            fix = solve_robust(False, self.room, pos, d, p.sigma_r_m, p.z_assumed_m,
                               p.max_iter, p.cond_max, p.nlos_max_drop, p.nlos_resid_m)
            self._track("fixedz", False, t_ms, fix)
            out.append(to_record(t_ms, "fixedz", fix))
        if "rssi" in p.methods:
            pos, d = self._collect(self.rssi, t_ms,
                                   lambda a, v: rssi_to_dist(v, a.rssi_p0_dbm, a.rssi_n))
            fix = solve_3d(self.room, pos, d, p.rssi_sigma_m, p.z_assumed_m,
                           p.max_iter, p.cond_max)
            self._track("rssi", True, t_ms, fix)
            out.append(to_record(t_ms, "rssi", fix))
        return out


def to_record(t_ms: int, method: str, fix: Fix) -> PosRecord:
    def opt(v: float) -> float | None:
        return None if math.isnan(v) else round(float(v), 3)

    return PosRecord(
        t_ms=t_ms, method=method,
        x=opt(fix.p[0]), y=opt(fix.p[1]), z=opt(fix.p[2]),
        sx=opt(fix.s[0]), sy=opt(fix.s[1]), sz=opt(fix.s[2]),
        residual_m=opt(fix.residual_m), n_anchors=fix.n,
        flags=tuple(f for f in _FLAG_ORDER if f in fix.flags),
    )


def replay_log(records: Iterable[Record], cfg: RoomCfg,
               params: Params = Params()) -> Iterator[PosRecord]:
    """Re-solves a logged session from its RNG lines.

    The mobile prints an ftm3d POS line every time it solves (after every
    range, or once per round), so a solve happens here at each logged ftm3d
    POS line and the re-solved positions line up one-to-one with the
    on-device ones."""
    pipe = Pipeline(cfg, params)
    for rec in records:
        if isinstance(rec, RangeRecord):
            pipe.add_range(rec)
        elif rec.method == "ftm3d":
            yield from pipe.solve(rec.t_ms)
