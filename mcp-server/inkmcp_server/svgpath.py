# SPDX-License-Identifier: GPL-3.0-or-later
"""Scale SVG path data uniformly (mm -> document user units)."""

import re

_TOKEN = re.compile(r"[MmLlHhVvCcSsQqTtAaZz]|[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")

# number of arguments per command
_ARGS = {"m": 2, "l": 2, "h": 1, "v": 1, "c": 6, "s": 4, "q": 4, "t": 2, "a": 7, "z": 0}
# arc: rx ry rotation large-arc sweep x y -> indices not scaled
_ARC_FIXED = {2, 3, 4}


def _fmt(v: float) -> str:
    s = f"{v:.6f}".rstrip("0").rstrip(".")
    return "0" if s in ("-0", "") else s


def scale_path(d: str, k: float) -> str:
    """Return path data `d` with all lengths multiplied by `k`.

    Arc rotation and flags are left unchanged. Raises ValueError on malformed data.
    """
    tokens = _TOKEN.findall(d)
    if "".join(tokens).replace(" ", "") == "" or not tokens:
        raise ValueError("empty path data")
    out: list[str] = []
    cmd = None
    idx = 0
    for tok in tokens:
        if tok.isalpha():
            cmd = tok
            idx = 0
            out.append(tok)
            if cmd in "Zz":
                cmd = None
            continue
        if cmd is None:
            raise ValueError(f"number without command in path data: {tok}")
        n = _ARGS[cmd.lower()]
        pos = idx % n
        v = float(tok)
        if not (cmd in "Aa" and pos in _ARC_FIXED):
            v *= k
        out.append(_fmt(v))
        idx += 1
        # implicit lineto after moveto
        if cmd in "Mm" and idx == 2:
            cmd = "L" if cmd == "M" else "l"
            idx = 0
    return " ".join(out)
