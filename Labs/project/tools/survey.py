"""Automatic anchor survey: finds where the anchors are AND each anchor's FTM
range offset, using only the mobile. No tape measure except for heights.

Procedure (the visualizer's "Anchor setup -> Automatic" does this for you):
hold the mobile right next to each anchor's antenna in turn, ~15 s each.
While it sits at anchor i it ranges every anchor j, which gives:

  r_ii  ~ contact + b_i       its own anchor: almost 0 m, so this IS the offset
  r_ij  = d_ij + b_j          the other anchors: distance anchor i -> j, plus j's offset

b_j is the fixed range error of the mobile<->anchor-j pair (radio delays),
the same error tools/calib.py fits. Because every pair is measured in both
directions, r_ji - r_ij = b_i - b_j: the offsets are recovered even when an
anchor's close-up reading is clipped (ESP32 FTM can't report below 0.15 m,
so a board with a large negative offset reads ~0.15 m or fails up close).

Then d_ij = r_ij - b_j, the anchor heights (entered by hand: FTM can't resolve
a ~2 m vertical spread) turn them into floor distances, and a least-squares
fit places the anchors: --origin anchor at (0, 0), --xaxis anchor on the +x
axis, the next anchor on the +y side, then everything shifted so the
smallest x and y are 0 (origin at a floor corner, as anchors.json wants).

    python3 -m tools.survey --at 0=s0.csv --at 1=s1.csv ... --z 0=0.2 --z 1=2.5 ...
    python3 -m tools.survey ... --write      # save positions, room size and offsets

Same approach as UWB "anchor auto-positioning" (inter-anchor ranging plus a
least-squares fit) and UWB antenna-delay calibration (pairwise ranges =
distance + delay_i + delay_j), adapted to ESP32 FTM.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

from .ips_config import ConfigError, load_config
from .ips_serial import RangeRecord, parse_line

PROJECT = Path(__file__).resolve().parent.parent

FLOOR_M = 0.15            # smallest distance ESP32 FTM reports (1 ns round trip)
MIN_SAMPLES = 8           # good readings needed for one direction of a pair
CLIP_SHARE = 0.5          # more than this share at the floor/failed = clipped
SUSPECT_RESID_M = 0.5     # pair fits worse than this: blocked or bad reading
ROOM_MARGIN_M = 0.0       # added around the anchors for the room size


@dataclass
class Link:
    """What the mobile saw of anchor `target` while held at anchor `spot`."""
    median_m: float | None   # median of the good (unclipped) readings
    good: int                # readings used
    clipped: int             # readings at the 0.15 m floor
    failed: int              # failed sessions (novalid, timeout, ...)

    @property
    def is_clipped(self) -> bool:
        total = self.good + self.clipped + self.failed
        return total > 0 and (self.clipped + self.failed) / total > CLIP_SHARE


@dataclass
class SurveyResult:
    ids: list[int]
    pos: dict[int, tuple[float, float, float]]
    offset_m: dict[int, float]               # b_i: reading - true distance
    room: tuple[float, float, float]
    pair_resid_m: dict[tuple[int, int], float]
    rms_m: float
    warnings: list[str] = field(default_factory=list)

    def to_json(self) -> dict:
        return {
            "anchors": [{"id": i, "x": round(self.pos[i][0], 3), "y": round(self.pos[i][1], 3),
                         "z": round(self.pos[i][2], 3), "offset_m": round(self.offset_m[i], 3)}
                        for i in self.ids],
            "room": [round(v, 3) for v in self.room],
            "rms_m": round(self.rms_m, 3),
            "pairs": [{"a": a, "b": b, "resid_m": round(r, 3)}
                      for (a, b), r in sorted(self.pair_resid_m.items())],
            "warnings": self.warnings,
        }


class SurveyError(ValueError):
    """Not enough or inconsistent data to place the anchors."""


def read_links(path: Path) -> dict[int, Link]:
    """Per-target summary of one spot's log."""
    good: dict[int, list[float]] = {}
    clipped: dict[int, int] = {}
    failed: dict[int, int] = {}
    for line in path.read_text(errors="replace").splitlines():
        rec = parse_line(line)
        if not isinstance(rec, RangeRecord):
            continue
        if not rec.ok:
            failed[rec.anchor] = failed.get(rec.anchor, 0) + 1
        elif rec.dist_cm / 100.0 <= FLOOR_M + 1e-9:
            clipped[rec.anchor] = clipped.get(rec.anchor, 0) + 1
        else:
            good.setdefault(rec.anchor, []).append(rec.dist_cm / 100.0)
    out = {}
    for t in set(good) | set(clipped) | set(failed):
        g = good.get(t, [])
        out[t] = Link(float(np.median(g)) if g else None, len(g),
                      clipped.get(t, 0), failed.get(t, 0))
    return out


def _usable(link: Link | None) -> bool:
    return link is not None and link.median_m is not None and \
        link.good >= MIN_SAMPLES and not link.is_clipped


def solve_offsets(ids: list[int], links: dict[int, dict[int, Link]], contact_m: float,
                  warnings: list[str]) -> dict[int, float]:
    """Least squares for b with:  b_i - b_j = r_ji - r_ij  (every pair seen both
    ways)  and  b_i = r_ii - contact  (every unclipped close-up reading)."""
    col = {a: k for k, a in enumerate(ids)}
    rows, rhs = [], []
    for i in ids:
        own = links[i].get(i)
        if _usable(own):
            row = np.zeros(len(ids)); row[col[i]] = 1.0
            rows.append(row); rhs.append(own.median_m - contact_m)
        else:
            warnings.append(
                f"anchor {i}: its own close-up reading is clipped or failing "
                f"({own.clipped if own else 0} at the 0.15 m floor, {own.failed if own else 0} failed): "
                f"offset taken from the other anchors instead. If this anchor's offset comes out "
                f"strongly negative, set IPS_FTM_OFFSET_CM to about that many cm (negative) in "
                f"its station menuconfig so close readings stop clipping.")
    n_contacts = len(rows)
    for a_i, i in enumerate(ids):
        for j in ids[a_i + 1:]:
            r_ij, r_ji = links[i].get(j), links[j].get(i)
            if _usable(r_ij) and _usable(r_ji):
                row = np.zeros(len(ids)); row[col[i]] = 1.0; row[col[j]] = -1.0
                rows.append(row); rhs.append(r_ji.median_m - r_ij.median_m)
    if n_contacts == 0:
        raise SurveyError("no anchor gave a usable close-up reading, so the offsets have no "
                          "reference: hold the mobile right against at least one anchor")
    A, b = np.array(rows), np.array(rhs)
    # Every anchor must be tied in, or its offset is undetermined.
    if np.linalg.matrix_rank(A) < len(ids):
        raise SurveyError("some anchors aren't linked by usable two-way readings to an anchor "
                          "with a close-up reading: record longer, or check those links")
    sol, *_ = np.linalg.lstsq(A, b, rcond=None)
    return {a: float(sol[col[a]]) for a in ids}


def pair_distances(ids: list[int], links: dict[int, dict[int, Link]],
                   offset: dict[int, float]) -> dict[tuple[int, int], float]:
    """d_ij from both directions where available (r_ij - b_j, r_ji - b_i)."""
    d = {}
    for a_i, i in enumerate(ids):
        for j in ids[a_i + 1:]:
            est = []
            if _usable(links[i].get(j)):
                est.append(links[i][j].median_m - offset[j])
            if _usable(links[j].get(i)):
                est.append(links[j][i].median_m - offset[i])
            if est:
                d[(i, j)] = max(float(np.mean(est)), 0.0)
    return d


def layout_2d(ids: list[int], h: dict[tuple[int, int], float], origin: int,
              xaxis: int) -> dict[int, np.ndarray]:
    """Floor positions from floor distances: origin at (0,0), xaxis on +x,
    the first other anchor on +y, then least-squares refinement."""
    def dist(a: int, b: int) -> float | None:
        return h.get((a, b), h.get((b, a)))

    d_ox = dist(origin, xaxis)
    if not d_ox or d_ox < 0.3:
        raise SurveyError(f"no usable distance between anchors {origin} and {xaxis} "
                          "(they define the x axis)")
    p = {origin: np.array([0.0, 0.0]), xaxis: np.array([d_ox, 0.0])}
    order = [a for a in ids if a not in p]
    first_side_set = False
    for k in order:
        d_ok, d_xk = dist(origin, k), dist(xaxis, k)
        if d_ok is None or d_xk is None:
            raise SurveyError(f"anchor {k} needs usable distances to anchors {origin} and {xaxis}")
        x = (d_ok ** 2 - d_xk ** 2 + d_ox ** 2) / (2 * d_ox)
        y = math.sqrt(max(d_ok ** 2 - x ** 2, 0.0))
        if not first_side_set:
            p[k] = np.array([x, y])           # defines the +y side
            first_side_set = True
            continue
        # Pick the mirror side that agrees with the anchors already placed.
        best, best_err = None, math.inf
        for cand in (np.array([x, y]), np.array([x, -y])):
            err = sum((np.linalg.norm(cand - p[m]) - dist(k, m)) ** 2
                      for m in p if m not in (origin, xaxis) and dist(k, m) is not None)
            if err < best_err:
                best, best_err = cand, err
        p[k] = best

    # Gauss-Newton on all free coordinates (origin fixed, xaxis y fixed).
    free = [(a, c) for a in ids for c in (0, 1) if a != origin and not (a == xaxis and c == 1)]
    pairs = list(h.items())
    for _ in range(50):
        J = np.zeros((len(pairs), len(free)))
        r = np.zeros(len(pairs))
        idx = {fc: n for n, fc in enumerate(free)}
        for row, ((a, b), dab) in enumerate(pairs):
            diff = p[a] - p[b]
            nrm = max(float(np.linalg.norm(diff)), 1e-9)
            r[row] = nrm - dab
            u = diff / nrm
            for c in (0, 1):
                if (a, c) in idx: J[row, idx[(a, c)]] += u[c]
                if (b, c) in idx: J[row, idx[(b, c)]] -= u[c]
        step, *_ = np.linalg.lstsq(J, -r, rcond=None)
        for (a, c), s in zip(free, step):
            p[a][c] += s
        if np.linalg.norm(step) < 1e-6:
            break
    return p


def survey(links: dict[int, dict[int, Link]], heights: dict[int, float], contact_m: float,
           origin: int | None = None, xaxis: int | None = None,
           room_z: float | None = None) -> SurveyResult:
    ids = sorted(links)
    if len(ids) < 3:
        raise SurveyError("record at least 3 anchors")
    missing_z = [a for a in ids if a not in heights]
    if missing_z:
        raise SurveyError(f"no height given for anchors {missing_z}")
    origin = ids[0] if origin is None else origin
    xaxis = ids[1] if xaxis is None else xaxis
    if origin not in ids or xaxis not in ids or origin == xaxis:
        raise SurveyError("origin and x-axis anchors must be two different recorded anchors")
    for spot in ids:
        if spot not in links[spot]:
            links[spot][spot] = Link(None, 0, 0, 0)

    warnings: list[str] = []
    offset = solve_offsets(ids, links, contact_m, warnings)
    d3 = pair_distances(ids, links, offset)
    h = {}
    for (a, b), dab in d3.items():
        dz = heights[a] - heights[b]
        if dab ** 2 < dz ** 2:
            warnings.append(f"anchors {a}-{b}: measured {dab:.2f} m is shorter than their height "
                            f"difference {abs(dz):.2f} m; treated as directly above each other")
        h[(a, b)] = math.sqrt(max(dab ** 2 - dz ** 2, 0.0))

    p2 = layout_2d(ids, h, origin, xaxis)
    shift = np.array([min(v[0] for v in p2.values()), min(v[1] for v in p2.values())])
    pos = {a: (float(p2[a][0] - shift[0]), float(p2[a][1] - shift[1]), heights[a]) for a in ids}

    resid = {}
    for (a, b), hab in h.items():
        fit = math.hypot(pos[a][0] - pos[b][0], pos[a][1] - pos[b][1])
        resid[(a, b)] = fit - hab
        if abs(fit - hab) > SUSPECT_RESID_M:
            warnings.append(f"anchors {a}-{b}: measured and fitted floor distance differ by "
                            f"{abs(fit - hab):.2f} m (blocked path or reflection?)")
    rms = math.sqrt(sum(r * r for r in resid.values()) / len(resid)) if resid else math.nan
    room = (max(v[0] for v in pos.values()) + ROOM_MARGIN_M,
            max(v[1] for v in pos.values()) + ROOM_MARGIN_M,
            max(room_z or 0.0, max(heights.values())))
    room = tuple(max(math.ceil(v * 100) / 100, 0.01) for v in room)
    return SurveyResult(ids, pos, offset, room, resid, rms, warnings)


def write_config(path: Path, res: SurveyResult, write_offsets: bool = True) -> None:
    """Positions, room size and (optionally) offsets into anchors.json; every
    other field (bssid, rssi, comments) is kept. Anchors in the file that
    weren't surveyed are kept as they are; new ones are added."""
    data = json.loads(path.read_text())
    entries = {int(e["id"]): e for e in data.get("anchors", [])}
    for a in res.ids:
        e = entries.setdefault(a, {"id": a, "bssid": ""})
        e["x"], e["y"], e["z"] = (round(v, 3) for v in res.pos[a])
        if write_offsets:
            e["cal"] = {"a": 1.0, "b_m": round(-res.offset_m[a], 3)}
    room_x = max([res.room[0]] + [float(e["x"]) for e in entries.values()])
    room_y = max([res.room[1]] + [float(e["y"]) for e in entries.values()])
    room_z = max([res.room[2]] + [float(e["z"]) for e in entries.values()])
    data["room"] = {"x": room_x, "y": room_y, "z": room_z}
    data["anchors"] = [entries[k] for k in sorted(entries)]
    path.write_text(json.dumps(data, indent=2) + "\n")


def _kv(text: str, what: str) -> tuple[int, str]:
    if "=" not in text:
        raise ValueError(f"{what} '{text}': expected ID=VALUE")
    k, v = text.split("=", 1)
    return int(k), v


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Find anchor positions and offsets with the mobile.")
    ap.add_argument("--at", action="append", default=[], metavar="ID=FILE",
                    help="log recorded with the mobile held at anchor ID (one per anchor)")
    ap.add_argument("--z", action="append", default=[], metavar="ID=METERS",
                    help="anchor height (default: the z in the config)")
    ap.add_argument("--contact", type=float, default=0.05,
                    help="distance mobile antenna <-> anchor antenna while held there, m")
    ap.add_argument("--origin", type=int, help="anchor at (0, 0) before shifting (default: lowest id)")
    ap.add_argument("--xaxis", type=int, help="anchor on the +x axis (default: second lowest id)")
    ap.add_argument("--config", type=Path, default=PROJECT / "config" / "anchors.json")
    ap.add_argument("--write", action="store_true", help="save into the config")
    ap.add_argument("--no-offsets", action="store_true", help="with --write: keep the cal values")
    args = ap.parse_args(argv)

    try:
        cfg = load_config(args.config)
        heights = {a.id: a.z for a in cfg.anchors}
        for text in args.z:
            k, v = _kv(text, "--z")
            heights[k] = float(v)
        links = {}
        for text in args.at:
            k, v = _kv(text, "--at")
            links[k] = read_links(Path(v))
        res = survey(links, heights, args.contact, args.origin, args.xaxis, cfg.size[2])
    except (OSError, ValueError, ConfigError, SurveyError) as e:
        print(f"survey: {e}", file=sys.stderr)
        return 1

    print("anchor      x       y       z    offset (reading - true)")
    for a in res.ids:
        x, y, z = res.pos[a]
        print(f"  {a:3d}   {x:6.2f}  {y:6.2f}  {z:6.2f}   {res.offset_m[a]:+6.2f} m")
    print(f"room {res.room[0]:.2f} x {res.room[1]:.2f} x {res.room[2]:.2f} m, "
          f"fit RMS {res.rms_m:.2f} m over {len(res.pair_resid_m)} anchor pairs")
    for w in res.warnings:
        print(f"note: {w}")
    print("SURVEY_JSON " + json.dumps(res.to_json()))

    if args.write:
        write_config(args.config, res, write_offsets=not args.no_offsets)
        print(f"wrote {args.config}. Rebuild and flash the mobile (anchors don't need it).")
    else:
        print("(dry run: add --write to save into the config)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
