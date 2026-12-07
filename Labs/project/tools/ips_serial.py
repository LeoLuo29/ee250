"""Parser for the mobile ESP32's serial output (engineering prompt, section 5.3).

This is the ONE parser for these lines. The visualizer and any logging or
evaluation script import it from here, so every tool reads the same format.

Machine-readable lines (comma-separated, no spaces):

    RNG,<t_ms>,<anchor_id>,<dist_cm>,<rtt_ps>,<rssi>,<frames>,<status>
    POS,<t_ms>,<method>,<x>,<y>,<z>,<sx>,<sy>,<sz>,<residual_m>,<n>,<flags>

- t_ms is the mobile's uptime in milliseconds.
- method is e.g. "ftm3d", "fixedz" or "rssi".
- A number may be empty or "nan" when unknown (e.g. z under BAD_GEOMETRY).
- flags is a "|"-separated list such as "BAD_GEOMETRY|Z_CLAMPED", or empty.

Every other line (ESP_LOG output, the human-readable "POS  x= ..." line,
"#" comments in log files) is ignored: parse_line() returns None.
"""

from __future__ import annotations

import math
import re
from dataclasses import dataclass

KNOWN_METHODS: tuple[str, ...] = ("ftm3d", "fixedz", "rssi", "delta")

_ANSI_ESCAPE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
_RNG_FIELDS = 8
_POS_FIELDS = 12


@dataclass(frozen=True)
class RangeRecord:
    """One FTM measurement to one anchor."""

    t_ms: int
    anchor: int
    dist_cm: float | None
    rtt_ps: int | None
    rssi: int | None
    frames: int | None
    status: str

    @property
    def ok(self) -> bool:
        return self.status.lower() == "ok" and self.dist_cm is not None


@dataclass(frozen=True)
class PosRecord:
    """One position estimate from one method."""

    t_ms: int
    method: str
    x: float | None
    y: float | None
    z: float | None
    sx: float | None
    sy: float | None
    sz: float | None
    residual_m: float | None
    n_anchors: int | None
    flags: tuple[str, ...]

    @property
    def has_xy(self) -> bool:
        return self.x is not None and self.y is not None


Record = RangeRecord | PosRecord


def clean_line(raw: str) -> str:
    """Strip ANSI colour codes, NULs and surrounding whitespace / CR."""
    return _ANSI_ESCAPE.sub("", raw).replace("\x00", "").strip()


def _opt_float(text: str) -> float | None:
    text = text.strip()
    if text == "" or text.lower() in ("nan", "-", "none", "null"):
        return None
    value = float(text)
    return None if math.isnan(value) or math.isinf(value) else value


def _opt_int(text: str) -> int | None:
    text = text.strip()
    if text == "" or text.lower() in ("nan", "-", "none", "null"):
        return None
    return int(text)


def _parse_rng(parts: list[str]) -> RangeRecord | None:
    if len(parts) != _RNG_FIELDS:
        return None
    return RangeRecord(
        t_ms=int(parts[1]),
        anchor=int(parts[2]),
        dist_cm=_opt_float(parts[3]),
        rtt_ps=_opt_int(parts[4]),
        rssi=_opt_int(parts[5]),
        frames=_opt_int(parts[6]),
        status=parts[7].strip() or "unknown",
    )


def _parse_pos(parts: list[str]) -> PosRecord | None:
    if len(parts) != _POS_FIELDS:
        return None
    method = parts[2].strip()
    if not method:
        return None
    flags = tuple(f for f in (s.strip() for s in parts[11].split("|")) if f)
    return PosRecord(
        t_ms=int(parts[1]),
        method=method,
        x=_opt_float(parts[3]),
        y=_opt_float(parts[4]),
        z=_opt_float(parts[5]),
        sx=_opt_float(parts[6]),
        sy=_opt_float(parts[7]),
        sz=_opt_float(parts[8]),
        residual_m=_opt_float(parts[9]),
        n_anchors=_opt_int(parts[10]),
        flags=flags,
    )


def parse_line(raw: str) -> Record | None:
    """Parse one serial line. Returns None for anything that isn't RNG/POS
    or is malformed (wrong field count, bad numbers)."""
    line = clean_line(raw)
    try:
        if line.startswith("RNG,"):
            return _parse_rng(line.split(","))
        if line.startswith("POS,"):
            return _parse_pos(line.split(","))
    except ValueError:
        return None
    return None


def format_record(rec: Record) -> str:
    """Inverse of parse_line (used by the demo source and in tests)."""

    def f(v: float | None, digits: int = 3) -> str:
        return "" if v is None else f"{v:.{digits}f}"

    def i(v: int | None) -> str:
        return "" if v is None else str(v)

    if isinstance(rec, RangeRecord):
        return (f"RNG,{rec.t_ms},{rec.anchor},{f(rec.dist_cm, 1)},{i(rec.rtt_ps)},"
                f"{i(rec.rssi)},{i(rec.frames)},{rec.status}")
    return (f"POS,{rec.t_ms},{rec.method},{f(rec.x)},{f(rec.y)},{f(rec.z)},"
            f"{f(rec.sx)},{f(rec.sy)},{f(rec.sz)},{f(rec.residual_m)},"
            f"{i(rec.n_anchors)},{'|'.join(rec.flags)}")
