"""NumPy reference implementation of the mobile's positioning pipeline
(engineering prompt, section 6): per-anchor filtering, calibration, the
ftm3d / fixedz / rssi solvers and the DOP uncertainty.

It mirrors mobile/main/ips_solver.c and ips_filter.c step for step, so the
same ranges give the same answer within 1 mm (checked by
tests/test_ips_ref.py, which compiles the C solver for the PC). Uses:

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

from .ips_config import AnchorCfg, RoomCfg
from .ips_serial import PosRecord, RangeRecord, Record

# Same values as ips_solver.h / ips_filter.h.
GN_STEP_TOL_M = 1e-4
EPS = 1e-9
MEDIAN_LEN = 5

FLAG_BAD_GEOMETRY = "BAD_GEOMETRY"
FLAG_Z_CLAMPED = "Z_CLAMPED"
FLAG_XY_CLAMPED = "XY_CLAMPED"
FLAG_FEW_ANCHORS = "FEW_ANCHORS"
_FLAG_ORDER = (FLAG_BAD_GEOMETRY, FLAG_Z_CLAMPED, FLAG_XY_CLAMPED, FLAG_FEW_ANCHORS)


@dataclass(frozen=True)
class Params:
    """Mirror of the mobile's menuconfig "IPS mobile" settings (same defaults)."""

    ema_alpha: float = 0.40          # CONFIG_IPS_EMA_ALPHA_PCT / 100
    stale_ms: int = 3000             # CONFIG_IPS_STALE_MS
    sigma_r_m: float = 1.00          # CONFIG_IPS_SIGMA_R_CM / 100
    rssi_sigma_m: float = 3.00       # CONFIG_IPS_RSSI_SIGMA_CM / 100
    z_assumed_m: float = 0.75        # CONFIG_IPS_Z_ASSUMED_CM / 100
    max_iter: int = 10               # CONFIG_IPS_GN_MAX_ITER
    cond_max: float = 10000.0        # CONFIG_IPS_COND_MAX
    methods: tuple[str, ...] = ("ftm3d", "fixedz", "rssi")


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
    # Partial-pivot LU (what gauss_solve does), via an explicit loop so the
    # singularity test matches the C code exactly.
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
    anchors, d = np.asarray(anchors, float), np.asarray(d, float)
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
    anchors, d = np.asarray(anchors, float), np.asarray(d, float)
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


def rssi_to_dist(rssi_dbm: float, p0_dbm: float, n_exp: float) -> float:
    return 10.0 ** ((p0_dbm - rssi_dbm) / (10.0 * n_exp)) if n_exp > 0 else math.nan


# ---------------------------------------------------------------------------
# Filter (mirrors ips_filter.c)
# ---------------------------------------------------------------------------

class MedianEma:
    """Median of the last 5 samples, then an EMA; restarts after a long gap."""

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self.win: list[float] = []
        self.ema = math.nan
        self.last_ms: int | None = None

    @property
    def has_value(self) -> bool:
        return self.last_ms is not None

    def add(self, sample: float, t_ms: int, alpha: float, reset_after_ms: int) -> float:
        if self.last_ms is not None and t_ms - self.last_ms > reset_after_ms:
            self.reset()
        self.win.append(sample)
        if len(self.win) > MEDIAN_LEN:
            self.win.pop(0)
        med = float(np.median(self.win))
        self.ema = med if not self.has_value else alpha * med + (1.0 - alpha) * self.ema
        self.last_ms = t_ms
        return self.ema

    def fresh(self, now_ms: int, max_age_ms: int) -> bool:
        return self.last_ms is not None and now_ms - self.last_ms <= max_age_ms


# ---------------------------------------------------------------------------
# Whole pipeline (mirrors the mobile's position task)
# ---------------------------------------------------------------------------

class Pipeline:
    """Feed RNG records in; call solve(t_ms) at the end of each round."""

    def __init__(self, cfg: RoomCfg, params: Params = Params()) -> None:
        self.cfg = cfg
        self.params = params
        self.room = np.array(cfg.size, float)
        self.dist = {a.id: MedianEma() for a in cfg.anchors}
        self.rssi = {a.id: MedianEma() for a in cfg.anchors}

    def add_range(self, rec: RangeRecord) -> None:
        if rec.anchor not in self.dist or not rec.ok:
            return
        p = self.params
        self.dist[rec.anchor].add(rec.dist_cm / 100.0, rec.t_ms, p.ema_alpha, p.stale_ms)
        if rec.rssi is not None:
            self.rssi[rec.anchor].add(float(rec.rssi), rec.t_ms, p.ema_alpha, p.stale_ms)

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

    def solve(self, t_ms: int) -> list[PosRecord]:
        p = self.params
        out: list[PosRecord] = []
        pos, d = self._collect(self.dist, t_ms,
                               lambda a, v: a.cal_a * v + a.cal_b_m)
        if "ftm3d" in p.methods:
            out.append(to_record(t_ms, "ftm3d", solve_3d(
                self.room, pos, d, p.sigma_r_m, p.z_assumed_m, p.max_iter, p.cond_max)))
        if "fixedz" in p.methods:
            out.append(to_record(t_ms, "fixedz", solve_fixedz(
                self.room, pos, d, p.sigma_r_m, p.z_assumed_m, p.max_iter, p.cond_max)))
        if "rssi" in p.methods:
            pos, d = self._collect(self.rssi, t_ms,
                                   lambda a, v: rssi_to_dist(v, a.rssi_p0_dbm, a.rssi_n))
            out.append(to_record(t_ms, "rssi", solve_3d(
                self.room, pos, d, p.rssi_sigma_m, p.z_assumed_m, p.max_iter, p.cond_max)))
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

    The mobile solves once per round (after every found anchor was tried),
    which the log shows as its POS lines. Here a round ends at each logged
    ftm3d POS line, so the re-solved positions line up one-to-one with the
    on-device ones."""
    pipe = Pipeline(cfg, params)
    for rec in records:
        if isinstance(rec, RangeRecord):
            pipe.add_range(rec)
        elif rec.method == "ftm3d":
            yield from pipe.solve(rec.t_ms)
