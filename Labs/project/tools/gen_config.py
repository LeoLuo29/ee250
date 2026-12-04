"""Generates the mobile firmware's anchors_config.h from config/anchors.json.

The mobile's build runs this automatically (mobile/main/CMakeLists.txt) and
writes the header into the build folder, so it is never edited by hand and
can't fall out of date. Run it yourself only to look at the output:

    python3 tools/gen_config.py                       # print to the terminal
    python3 tools/gen_config.py --out /tmp/anchors_config.h

Uses only the Python standard library plus ips_config.py, so it runs inside
ESP-IDF's own Python environment.

Written with AI assistance (Claude); reviewed and tested by the team.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

# Allow "python3 tools/gen_config.py" as well as "python -m tools.gen_config".
sys.path.insert(0, str(Path(__file__).resolve().parent))

from ips_config import ConfigError, RoomCfg, geometry_warnings, load_config  # noqa: E402

DEFAULT_JSON = Path(__file__).resolve().parent.parent / "config" / "anchors.json"


def render_header(cfg: RoomCfg, source: str) -> str:
    lines = [
        "/*",
        f" * GENERATED from {source} by tools/gen_config.py. DO NOT EDIT.",
        " * Change the JSON instead; the mobile's build regenerates this file.",
        " */",
        "#ifndef IPS_ANCHORS_CONFIG_H",
        "#define IPS_ANCHORS_CONFIG_H",
        "",
        '#include "ips_anchor_cfg.h"',
        "",
        f"#define IPS_ROOM_X {cfg.size[0]!r}",
        f"#define IPS_ROOM_Y {cfg.size[1]!r}",
        f"#define IPS_ROOM_Z {cfg.size[2]!r}",
        f"#define IPS_NUM_ANCHORS {len(cfg.anchors)}",
        "",
        "static const ips_anchor_cfg_t IPS_ANCHORS[IPS_NUM_ANCHORS] = {",
        "    /* id, bssid, x, y, z, cal_a, cal_b_m, rssi_p0_dbm, rssi_n */",
    ]
    for a in cfg.anchors:
        lines.append(
            f'    {{{a.id}, "{a.bssid}", {a.x!r}, {a.y!r}, {a.z!r}, '
            f"{a.cal_a!r}, {a.cal_b_m!r}, {a.rssi_p0_dbm!r}, {a.rssi_n!r}}},")
    lines += ["};", "", "#endif /* IPS_ANCHORS_CONFIG_H */", ""]
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--json", type=Path, default=DEFAULT_JSON, help="anchors.json to read")
    ap.add_argument("--out", type=Path, help="header to write (default: print it)")
    args = ap.parse_args(argv)

    try:
        cfg = load_config(args.json)
    except (OSError, ConfigError) as e:
        print(f"gen_config: {e}", file=sys.stderr)
        return 1
    for w in geometry_warnings(cfg):
        print(f"gen_config: warning: {w}", file=sys.stderr)

    text = render_header(cfg, "config/anchors.json")
    if args.out is None:
        sys.stdout.write(text)
        return 0
    # Only rewrite when the content changes, so the firmware doesn't rebuild
    # for nothing.
    if not args.out.exists() or args.out.read_text() != text:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
