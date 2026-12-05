"""Fits per-anchor range calibration from logs taken at known distances
(engineering prompt, section 8) and optionally writes it into
config/anchors.json.

Why: ESP32 FTM distances carry a roughly constant error per board (radio and
antenna delays add time to the round trip), often 0.5 to 3 m. The solver
assumes true distances, so this is fitted once and removed from every range:

    d_true = a * d_meas + b_m          (per anchor)

It also fits the RSSI path-loss model (rssi = p0 - 10 n log10(d)) for the
rssi method, and reports sigma_r, the range error left after correction,
which goes in menuconfig (IPS_SIGMA_R_CM) for the DOP uncertainty.

Two ways to say where the truth is (mix them freely):

  @X,Y,Z=FILE   the mobile sat at (X, Y, Z) meters for the whole log. True
                distances to EVERY anchor come from config/anchors.json, so
                one log calibrates all anchors at once. Measure the anchor
                positions in anchors.json first.
  A:D=FILE      only anchor A, at D meters (tape, antenna to antenna).

Logs are anything with the mobile's serial lines: the visualizer's logs, or
`idf.py monitor | tee file`. Other lines are ignored. Log ~30 s per spot.

    python3 -m tools.calib @1,1,0.75=eval/logs/p1.csv @3.5,2,1.2=eval/logs/p2.csv
    python3 -m tools.calib 0:1=a0_1m.csv 0:2=a0_2m.csv 0:3=a0_3m.csv
    python3 -m tools.calib ... --write      # also update config/anchors.json

Use spots at clearly different distances from each anchor (e.g. near one
corner, the middle, the far corner): with only one distance per anchor, just
the offset b_m is fitted (a stays 1).

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from dataclasses import dataclass
from pathlib import Path

import numpy as np

from .ips_config import ConfigError, RoomCfg, load_config
from .ips_serial import RangeRecord, parse_line

PROJECT = Path(__file__).resolve().parent.parent

MIN_SAMPLES = 20             # per (anchor, spot): fewer gives a shaky mean
A_RANGE = (0.7, 1.3)         # a scale outside this means bad data, not hardware
RSSI_N_RANGE = (1.0, 6.0)    # physically plausible path-loss exponents
MIN_SPREAD_M = 0.5           # true distances must span this to fit a (and n)


@dataclass
class Sample:
    anchor: int
    true_m: float
    meas_m: float
    rssi: int | None


@dataclass
class AnchorFit:
    anchor: int
    n: int
    a: float
    b_m: float
    raw_mean_err_m: float     # mean(meas - true) before correction
    sigma_m: float            # std of the error after correction
    rssi_p0: float | None
    rssi_n: float | None
    notes: list[str]


def parse_spec(spec: str) -> tuple[str, object, Path]:
    """'@x,y,z=FILE' -> ('at', (x,y,z), path); 'A:D=FILE' -> ('anchor', (A, D), path)."""
    if "=" not in spec:
        raise ValueError(f"'{spec}': expected @X,Y,Z=FILE or ANCHOR:DIST=FILE")
    left, path = spec.split("=", 1)
    if left.startswith("@"):
        xyz = tuple(float(v) for v in left[1:].split(","))
        if len(xyz) != 3:
            raise ValueError(f"'{spec}': position needs X,Y,Z")
        return "at", xyz, Path(path)
    if ":" in left:
        a, d = left.split(":", 1)
        return "anchor", (int(a), float(d)), Path(path)
    raise ValueError(f"'{spec}': expected @X,Y,Z=FILE or ANCHOR:DIST=FILE")


def read_ranges(path: Path) -> list[RangeRecord]:
    recs = (parse_line(line) for line in path.read_text(errors="replace").splitlines())
    return [r for r in recs if isinstance(r, RangeRecord) and r.ok]


def collect(specs: list[str], cfg: RoomCfg) -> list[Sample]:
    samples: list[Sample] = []
    for spec in specs:
        kind, where, path = parse_spec(spec)
        for r in read_ranges(path):
            anchor = cfg.anchor(r.anchor)
            if anchor is None:
                continue
            if kind == "at":
                true_m = float(np.linalg.norm(anchor.pos - np.array(where)))
            elif r.anchor == where[0]:
                true_m = where[1]
            else:
                continue
            samples.append(Sample(r.anchor, true_m, r.dist_cm / 100.0, r.rssi))
    return samples


def fit_anchor(anchor: int, samples: list[Sample]) -> AnchorFit:
    notes: list[str] = []
    true = np.array([s.true_m for s in samples])
    meas = np.array([s.meas_m for s in samples])

    for d in sorted(set(np.round(true, 2))):
        k = int(np.sum(np.round(true, 2) == d))
        if k < MIN_SAMPLES:
            notes.append(f"only {k} samples at {d:.2f} m (want >= {MIN_SAMPLES})")

    # Range: the noise is in the measurement, not the tape-measured truth, so
    # fit d_meas = k * d_true + c (unbiased) and invert it to
    # d_true = a * d_meas + b. Fitting d_true from d_meas directly would bias
    # the slope toward 0 ("regression dilution"). With too little spread in
    # the true distances, fit only the offset.
    a, b = 1.0, float(np.mean(true - meas))
    if np.ptp(true) >= MIN_SPREAD_M:
        k, c = np.polyfit(true, meas, 1)
        a_fit, b_fit = (1.0 / k, -c / k) if k > 0 else (math.inf, 0.0)
        if A_RANGE[0] <= a_fit <= A_RANGE[1]:
            a, b = float(a_fit), float(b_fit)
        else:
            notes.append(f"fitted scale a={a_fit:.2f} is implausible; using offset only "
                         "(check the log labels and anchor positions)")
    else:
        notes.append("one distance only: fitted the offset b_m, kept a = 1")
    err_after = a * meas + b - true

    # RSSI: rssi = p0 - 10 n log10(d)  ->  linear in log10(d).
    p0 = n_exp = None
    with_rssi = [(s.true_m, s.rssi) for s in samples if s.rssi is not None and s.true_m > 0.1]
    if len(with_rssi) >= MIN_SAMPLES and np.ptp([t for t, _ in with_rssi]) >= MIN_SPREAD_M:
        x = np.log10([t for t, _ in with_rssi])
        y = np.array([r for _, r in with_rssi], dtype=float)
        slope, intercept = np.polyfit(x, y, 1)
        if RSSI_N_RANGE[0] <= -slope / 10.0 <= RSSI_N_RANGE[1]:
            p0, n_exp = float(intercept), float(-slope / 10.0)
        else:
            notes.append(f"RSSI exponent n={-slope / 10:.2f} implausible; RSSI model not updated")

    return AnchorFit(anchor, len(samples), a, b, float(np.mean(meas - true)),
                     float(np.std(err_after)), p0, n_exp, notes)


def fit_all(samples: list[Sample]) -> list[AnchorFit]:
    by_anchor: dict[int, list[Sample]] = {}
    for s in samples:
        by_anchor.setdefault(s.anchor, []).append(s)
    return [fit_anchor(a, ss) for a, ss in sorted(by_anchor.items())]


def pooled_sigma(fits: list[AnchorFit]) -> float:
    """Typical range error after correction, over all anchors (for IPS_SIGMA_R_CM)."""
    total = sum(f.n for f in fits)
    return math.sqrt(sum(f.n * f.sigma_m ** 2 for f in fits) / total) if total else math.nan


def write_config(path: Path, fits: list[AnchorFit]) -> None:
    """Updates cal (and rssi, when fitted) in anchors.json, keeping everything else."""
    data = json.loads(path.read_text())
    fitted = {f.anchor: f for f in fits}
    for entry in data["anchors"]:
        f = fitted.get(int(entry["id"]))
        if f is None:
            continue
        entry["cal"] = {"a": round(f.a, 4), "b_m": round(f.b_m, 3)}
        if f.rssi_p0 is not None:
            entry["rssi"] = {"p0_dbm": round(f.rssi_p0, 1), "n": round(f.rssi_n, 2)}
    path.write_text(json.dumps(data, indent=2) + "\n")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Fit per-anchor FTM calibration from logs at known positions.",
        epilog="Spec forms: @X,Y,Z=FILE (mobile position) or ANCHOR:DIST=FILE.")
    ap.add_argument("specs", nargs="+", help="@X,Y,Z=FILE or ANCHOR:DIST=FILE")
    ap.add_argument("--config", type=Path, default=PROJECT / "config" / "anchors.json")
    ap.add_argument("--write", action="store_true", help="write the fit into the config")
    args = ap.parse_args(argv)

    try:
        cfg = load_config(args.config)
        samples = collect(args.specs, cfg)
    except (OSError, ValueError, ConfigError) as e:
        print(f"calib: {e}", file=sys.stderr)
        return 1
    if not samples:
        print("calib: no usable RNG,...,ok lines in those logs", file=sys.stderr)
        return 1

    fits = fit_all(samples)
    print("anchor  samples  raw error   ->   a       b_m    sigma after   RSSI p0 / n")
    for f in fits:
        rssi = (f"{f.rssi_p0:6.1f} / {f.rssi_n:.2f}" if f.rssi_p0 is not None else "  (not fitted)")
        print(f"  {f.anchor:3d}  {f.n:7d}  {f.raw_mean_err_m:+7.2f} m      "
              f"{f.a:6.3f}  {f.b_m:+6.2f}    {f.sigma_m:6.2f} m     {rssi}")
        for note in f.notes:
            print(f"        note: {note}")
    missing = [a.id for a in cfg.anchors if a.id not in {f.anchor for f in fits}]
    if missing:
        print(f"no data for anchors {missing}: their calibration is unchanged")

    sigma = pooled_sigma(fits)
    print(f"\nsigma_r after correction: {sigma:.2f} m  ->  menuconfig "
          f"\"IPS mobile\" > IPS_SIGMA_R_CM = {max(1, round(sigma * 100))}")

    if args.write:
        write_config(args.config, fits)
        print(f"wrote calibration to {args.config}. Rebuild and reflash the mobile "
              "(the anchors don't need reflashing).")
    else:
        print("(dry run: add --write to save this into the config)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
