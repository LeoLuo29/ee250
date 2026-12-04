"""Loads and validates config/anchors.json, the single source of truth for the
room size, anchor positions and per-anchor calibration.

Used by gen_config.py (which turns it into the mobile firmware's C header)
and by ips_ref.py / sim_walk.py.

Per-anchor fields:
    id, x, y, z          required (meters, origin at a floor corner, z up)
    bssid                optional, from the anchor's "ANCHOR,..." boot line
    cal: {a, b_m}        optional range calibration, d_true = a * d_meas + b_m
                         (default a = 1, b_m = 0, i.e. no correction)
    rssi: {p0_dbm, n}    optional RSSI path-loss model, d = 10^((p0 - rssi) / (10 n))

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import json
import re
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:  # NumPy is imported lazily: gen_config.py runs in ESP-IDF's
    import numpy as np  # Python during the firmware build, which may lack it.

MAX_ANCHORS = 8          # must match IPS_MAX_ANCHORS in ips_solver.h
MAX_ANCHOR_ID = 7        # must match the range of IPS_ANCHOR_ID in station/main/Kconfig.projbuild
DEFAULT_CAL_A = 1.0
DEFAULT_CAL_B_M = 0.0
DEFAULT_RSSI_P0_DBM = -40.0
DEFAULT_RSSI_N = 2.5

_BSSID_RE = re.compile(r"^([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$")


class ConfigError(ValueError):
    """config/anchors.json is missing something or has an impossible value."""


@dataclass(frozen=True)
class AnchorCfg:
    id: int
    bssid: str
    x: float
    y: float
    z: float
    cal_a: float = DEFAULT_CAL_A
    cal_b_m: float = DEFAULT_CAL_B_M
    rssi_p0_dbm: float = DEFAULT_RSSI_P0_DBM
    rssi_n: float = DEFAULT_RSSI_N

    @property
    def pos(self) -> "np.ndarray":
        import numpy as np
        return np.array([self.x, self.y, self.z], dtype=float)


@dataclass(frozen=True)
class RoomCfg:
    size: tuple[float, float, float]
    anchors: tuple[AnchorCfg, ...]

    def anchor(self, anchor_id: int) -> AnchorCfg | None:
        for a in self.anchors:
            if a.id == anchor_id:
                return a
        return None


def _num(obj: dict, key: str, where: str) -> float:
    value = obj.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ConfigError(f"{where}: '{key}' must be a number")
    return float(value)


def parse_config(data: dict) -> RoomCfg:
    room = data.get("room")
    if not isinstance(room, dict):
        raise ConfigError('needs "room": {"x": .., "y": .., "z": ..} in meters')
    size = tuple(_num(room, k, "room") for k in ("x", "y", "z"))
    if min(size) <= 0:
        raise ConfigError("room size must be positive")

    raw = data.get("anchors")
    if not isinstance(raw, list) or not raw:
        raise ConfigError('needs a non-empty "anchors" list')
    if len(raw) > MAX_ANCHORS:
        raise ConfigError(f"at most {MAX_ANCHORS} anchors (got {len(raw)})")

    anchors: list[AnchorCfg] = []
    seen: set[int] = set()
    for i, o in enumerate(raw):
        where = f"anchor #{i}"
        aid = int(_num(o, "id", where))
        where = f"anchor {aid}"
        if not 0 <= aid <= MAX_ANCHOR_ID:
            raise ConfigError(f"{where}: id must be 0..{MAX_ANCHOR_ID}")
        if aid in seen:
            raise ConfigError(f"duplicate anchor id {aid}")
        seen.add(aid)

        xyz = [_num(o, k, where) for k in ("x", "y", "z")]
        for name, v, limit in zip("xyz", xyz, size):
            if not -1e-6 <= v <= limit + 1e-6:
                raise ConfigError(f"{where}: {name}={v} is outside the room (0..{limit})")

        bssid = str(o.get("bssid", "") or "")
        if bssid and not _BSSID_RE.match(bssid):
            raise ConfigError(f"{where}: bssid '{bssid}' is not aa:bb:cc:dd:ee:ff")

        cal = o.get("cal", {}) or {}
        rssi = o.get("rssi", {}) or {}
        a = AnchorCfg(
            id=aid, bssid=bssid.lower(), x=xyz[0], y=xyz[1], z=xyz[2],
            cal_a=_num(cal, "a", where) if "a" in cal else DEFAULT_CAL_A,
            cal_b_m=_num(cal, "b_m", where) if "b_m" in cal else DEFAULT_CAL_B_M,
            rssi_p0_dbm=_num(rssi, "p0_dbm", where) if "p0_dbm" in rssi else DEFAULT_RSSI_P0_DBM,
            rssi_n=_num(rssi, "n", where) if "n" in rssi else DEFAULT_RSSI_N,
        )
        if a.cal_a <= 0:
            raise ConfigError(f"{where}: cal.a must be positive")
        if a.rssi_n <= 0:
            raise ConfigError(f"{where}: rssi.n must be positive")
        anchors.append(a)

    anchors.sort(key=lambda a: a.id)
    return RoomCfg(size=size, anchors=tuple(anchors))  # type: ignore[arg-type]


def load_config(path: str | Path) -> RoomCfg:
    try:
        data = json.loads(Path(path).read_text())
    except json.JSONDecodeError as e:
        raise ConfigError(f"{path}: invalid JSON: {e}") from e
    return parse_config(data)


def geometry_warnings(cfg: RoomCfg) -> list[str]:
    """Problems that don't stop the build but will hurt accuracy."""
    warnings = []
    zs = [a.z for a in cfg.anchors]
    if len(cfg.anchors) < 4:
        warnings.append(f"only {len(cfg.anchors)} anchors: 3D (ftm3d) needs at least 4")
    if max(zs) - min(zs) < 0.5:
        warnings.append(
            f"anchor heights only span {max(zs) - min(zs):.2f} m: z will be very poor "
            "(spread them between floor and ceiling)")
    missing = [a.id for a in cfg.anchors if not a.bssid]
    if missing:
        warnings.append(f"no bssid recorded for anchors {missing} (fine, matched by SSID)")
    return warnings
