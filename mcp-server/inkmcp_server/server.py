# SPDX-License-Identifier: GPL-3.0-or-later
"""InkMCP server.

F1 tools: status, get_state, list_actions, run_action, screenshot.
F2 tools (all lengths in millimetres, origin top-left of the page, y downwards):
doc_info, new_document, add_rect, add_circle, add_ellipse, add_line, add_path,
add_text, set_style, move, align, boolean, object_to_path, delete_objects,
get_objects, get_bbox, add_layer, set_current_layer, undo, redo.
F3 tools: set_page_size, save_document, export, snapshot, list_snapshots,
restore_snapshot, get_plan, update_plan, set_step_status.
Style tools: add_gradient, add_shadow (used through set_style gradient/effect).
Bulk: insert_svg (any SVG fragment, one undo step).

Every bridge command that modifies the document creates exactly one undo step.
"""

import functools
import json
import os
import re
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any
from xml.sax.saxutils import escape, quoteattr

from mcp.server.mcpserver import Image, MCPServer
from mcp.server.mcpserver.exceptions import ToolError

from .bridge import BridgeClient, BridgeError
from . import singleton
from .svgpath import scale_path

mcp = MCPServer("inkmcp")
bridge = BridgeClient()


def tool():
    """@mcp.tool() that reports every failure with its message.

    The MCP SDK hides the text of unexpected exceptions ("Error executing tool");
    re-raising them as ToolError passes the reason (e.g. the bridge error) to Claude.
    """
    def deco(fn):
        @functools.wraps(fn)
        def wrapper(*args, **kwargs):
            try:
                return fn(*args, **kwargs)
            except ToolError:
                raise
            except Exception as e:  # noqa: BLE001
                raise ToolError(f"{type(e).__name__}: {e}") from e
        return mcp.tool()(wrapper)
    return deco


# ------------------------------------------------------------------ helpers

def _fmt(v: float) -> str:
    s = f"{v:.6f}".rstrip("0").rstrip(".")
    return "0" if s in ("-0", "") else s


def _upm() -> float:
    return float(bridge.call("doc_info")["user_per_mm"])


def _positive(name: str, v: float) -> None:
    if v is None or v <= 0:
        raise ValueError(f"{name} must be > 0 (got {v})")


def _style(fill: str | None, stroke: str | None, stroke_width_mm: float | None, upm: float) -> str:
    parts = [f"fill:{fill or 'none'}", f"stroke:{stroke or 'none'}"]
    if stroke and stroke != "none":
        sw = 0.25 if stroke_width_mm is None else stroke_width_mm
        if sw < 0:
            raise ValueError("stroke_width must be >= 0")
        parts.append(f"stroke-width:{_fmt(sw * upm)}")
    return ";".join(parts)


def _id_attr(obj_id: str | None) -> str:
    return f" id={quoteattr(obj_id)}" if obj_id else ""


_ID_ATTR = re.compile(r"""\bid\s*=\s*["']([^"']+)["']""")


def _renamed(markup: str, r: dict) -> dict:
    """Keep only renames of ids written in the markup (not ids Inkscape added)."""
    written = set(_ID_ATTR.findall(markup))
    return {k: v for k, v in (r.get("renamed") or {}).items() if k in written}


def _add(svg: str, label: str, parent: str = "layer") -> dict:
    """Insert markup; return {"ids": [...]} plus "renamed" when ids clashed."""
    r = bridge.call("add_svg", svg=svg, label=label, parent=parent)
    out = {"ids": r["ids"]}
    if ren := _renamed(svg, r):
        out["renamed"] = ren
    return out


def _add_def(svg: str, label: str) -> dict:
    """Insert one element into the document <defs>; return its final id."""
    r = bridge.call("add_svg", svg=f"<defs>{svg}</defs>", label=label, parent="root")
    ids = r.get("defs_ids") or r.get("reused") or []
    out = {"id": ids[0] if ids else None}
    if r.get("reused"):
        out["reused"] = True  # an equivalent definition with this id already existed
    if ren := _renamed(svg, r):
        out["renamed"] = ren
    return out


def _element(obj_id: str) -> ET.Element:
    root = ET.fromstring(bridge.call("get_xml")["svg"])
    for el in root.iter():
        if el.get("id") == obj_id:
            return el
    raise BridgeError(f"no object with id '{obj_id}'")


def _object_ids() -> set[str]:
    objs = bridge.call("list_objects", max_depth=100, limit=0)["objects"]
    return {o["id"] for o in objs if o["id"]}


def _bboxes(ids: list[str]) -> dict[str, dict]:
    res = bridge.call("get_bbox", ids=ids)["bbox"]
    out = {}
    for i in ids:
        g = res[i]["geometric"]
        if g is None:
            raise BridgeError(f"object '{i}' has no bounding box")
        out[i] = g
    return out


def _translate(obj_id: str, dx_user: float, dy_user: float, label: str) -> None:
    el = _element(obj_id)
    old = el.get("transform")
    t = f"translate({_fmt(dx_user)},{_fmt(dy_user)})"
    new = f"{t} {old}" if old else t
    bridge.call("set_attributes", id=obj_id, attrs={"transform": new}, label=label)


# ------------------------------------------------------------- F1 tools

@tool()
def status() -> dict:
    """Check the connection to Inkscape and report Inkscape and bridge versions."""
    bridge.call("ping")
    return bridge.call("version")


for _p, _u in (("", "http://www.w3.org/2000/svg"),
               ("xlink", "http://www.w3.org/1999/xlink"),
               ("inkscape", "http://www.inkscape.org/namespaces/inkscape"),
               ("sodipodi", "http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd")):
    ET.register_namespace(_p, _u)


@tool()
def get_state(id: str | None = None, max_chars: int = 100_000) -> str:
    """Return SVG source: the whole document, or only the element with this id.

    The text is cut at max_chars (0 = no limit) with a final note saying so.
    For large documents use get_objects(parent=..., match=...) to find ids first.
    """
    svg = bridge.call("get_xml")["svg"]
    if id:
        root = ET.fromstring(svg)
        el = next((e for e in root.iter() if e.get("id") == id), None)
        if el is None:
            raise BridgeError(f"no object with id '{id}'")
        el.tail = None
        svg = ET.tostring(el, encoding="unicode")
    if max_chars > 0 and len(svg) > max_chars:
        return svg[:max_chars] + f"\n<!-- InkMCP: truncated, {len(svg)} characters in total -->"
    return svg


@tool()
def list_actions(contains: str = "") -> list[dict]:
    """List available Inkscape actions (name, group app/win/doc, param_type).

    Use `contains` to filter by substring, e.g. "export" or "path".
    """
    actions = bridge.call("list_actions")["actions"]
    if contains:
        actions = [a for a in actions if contains in a["name"]]
    return actions


@tool()
def run_action(name: str, arg: Any = None) -> dict:
    """Run one Inkscape action on the active document.

    `arg` must match the action's param_type: b=bool, i=int, d=number, s=string,
    (dd)=[number, number], none=null. This modifies the document: confirm with
    the user before calling it.
    """
    return bridge.call("run_action", name=name, arg=arg)


@tool()
def screenshot(dpi: float = 96.0, area: str = "page") -> Image:
    """Render the active document to PNG (area 'page' or 'drawing') and return the image."""
    result = bridge.call("render_png", dpi=dpi, area=area)
    return Image(path=result["path"])


# ------------------------------------------------------------- F2 tools

@tool()
def doc_info() -> dict:
    """Page size in mm, viewBox, user units per mm, current layer and file name."""
    return bridge.call("doc_info")


@tool()
def new_document(width_mm: float, height_mm: float) -> dict:
    """Open a new document window with a page of width_mm x height_mm (1 user unit = 1 mm)."""
    _positive("width_mm", width_mm)
    _positive("height_mm", height_mm)
    # Own window, page size set through the SPDocument API (no stale doc_info).
    bridge.call("new_document", width_mm=width_mm, height_mm=height_mm)
    return bridge.call("doc_info")


@tool()
def add_rect(x: float, y: float, width: float, height: float, corner_radius: float = 0.0,
             fill: str | None = None, stroke: str | None = "#000000", stroke_width: float | None = 0.25,
             id: str | None = None) -> dict:
    """Add a rectangle (mm). x,y = top-left corner. Colors as CSS (e.g. '#ff0000' or 'none')."""
    _positive("width", width)
    _positive("height", height)
    if corner_radius < 0:
        raise ValueError("corner_radius must be >= 0")
    k = _upm()
    r = f' rx="{_fmt(corner_radius * k)}" ry="{_fmt(corner_radius * k)}"' if corner_radius else ""
    svg = (f'<rect{_id_attr(id)} x="{_fmt(x * k)}" y="{_fmt(y * k)}" width="{_fmt(width * k)}" '
           f'height="{_fmt(height * k)}"{r} style="{_style(fill, stroke, stroke_width, k)}"/>')
    return _add(svg, "InkMCP: rectangle")


@tool()
def add_circle(cx: float, cy: float, r: float, fill: str | None = None, stroke: str | None = "#000000",
               stroke_width: float | None = 0.25, id: str | None = None) -> dict:
    """Add a circle (mm): centre cx,cy and radius r."""
    _positive("r", r)
    k = _upm()
    svg = (f'<circle{_id_attr(id)} cx="{_fmt(cx * k)}" cy="{_fmt(cy * k)}" r="{_fmt(r * k)}" '
           f'style="{_style(fill, stroke, stroke_width, k)}"/>')
    return _add(svg, "InkMCP: circle")


@tool()
def add_ellipse(cx: float, cy: float, rx: float, ry: float, fill: str | None = None,
                stroke: str | None = "#000000", stroke_width: float | None = 0.25, id: str | None = None) -> dict:
    """Add an ellipse (mm): centre cx,cy and radii rx, ry."""
    _positive("rx", rx)
    _positive("ry", ry)
    k = _upm()
    svg = (f'<ellipse{_id_attr(id)} cx="{_fmt(cx * k)}" cy="{_fmt(cy * k)}" rx="{_fmt(rx * k)}" '
           f'ry="{_fmt(ry * k)}" style="{_style(fill, stroke, stroke_width, k)}"/>')
    return _add(svg, "InkMCP: ellipse")


@tool()
def add_line(x1: float, y1: float, x2: float, y2: float, stroke: str = "#000000",
             stroke_width: float = 0.25, id: str | None = None) -> dict:
    """Add a straight line (mm) from (x1,y1) to (x2,y2)."""
    k = _upm()
    svg = (f'<line{_id_attr(id)} x1="{_fmt(x1 * k)}" y1="{_fmt(y1 * k)}" x2="{_fmt(x2 * k)}" '
           f'y2="{_fmt(y2 * k)}" style="{_style(None, stroke, stroke_width, k)}"/>')
    return _add(svg, "InkMCP: line")


@tool()
def add_path(d: str, fill: str | None = None, stroke: str | None = "#000000",
             stroke_width: float | None = 0.25, id: str | None = None) -> dict:
    """Add a path. `d` is SVG path data with all coordinates in mm (M, L, H, V, C, S, Q, T, A, Z)."""
    k = _upm()
    svg = f'<path{_id_attr(id)} d="{scale_path(d, k)}" style="{_style(fill, stroke, stroke_width, k)}"/>'
    return _add(svg, "InkMCP: path")


@tool()
def add_text(x: float, y: float, text: str, font_size: float = 3.5, font_family: str = "sans-serif",
             anchor: str = "start", fill: str = "#000000", id: str | None = None) -> dict:
    """Add a single-line text (mm). x,y = baseline point; anchor 'start' | 'middle' | 'end'."""
    _positive("font_size", font_size)
    if anchor not in ("start", "middle", "end"):
        raise ValueError("anchor must be 'start', 'middle' or 'end'")
    k = _upm()
    style = f"font-size:{_fmt(font_size * k)};font-family:{font_family};text-anchor:{anchor};fill:{fill}"
    svg = (f'<text{_id_attr(id)} x="{_fmt(x * k)}" y="{_fmt(y * k)}" style={quoteattr(style)} '
           f'xml:space="preserve">{escape(text)}</text>')
    return _add(svg, "InkMCP: text")


@tool()
def set_style(id: str, fill: str | None = None, stroke: str | None = None,
              stroke_width: float | None = None, gradient: str | None = None,
              effect: str | None = None) -> dict:
    """Change the style of an object; other style properties are kept.

    fill / stroke: CSS colors; stroke_width in mm.
    gradient: id of a gradient made with add_gradient (sets the fill).
    effect: id of a filter made with add_shadow, or 'none' to remove the effect.
    """
    el = _element(id)
    props = {}
    for item in (el.get("style") or "").split(";"):
        if ":" in item:
            key, val = item.split(":", 1)
            props[key.strip()] = val.strip()
    if fill is not None:
        props["fill"] = fill
    if gradient is not None:
        _check_id(gradient)
        props["fill"] = f"url(#{gradient})"
    if effect is not None:
        if effect == "none":
            props.pop("filter", None)
        else:
            _check_id(effect)
            props["filter"] = f"url(#{effect})"
    if stroke is not None:
        props["stroke"] = stroke
    if stroke_width is not None:
        if stroke_width < 0:
            raise ValueError("stroke_width must be >= 0")
        props["stroke-width"] = _fmt(stroke_width * _upm())
    style = ";".join(f"{a}:{b}" for a, b in props.items())
    return bridge.call("set_attributes", id=id, attrs={"style": style}, label="InkMCP: style")


@tool()
def move(ids: list[str], dx: float, dy: float) -> dict:
    """Move objects by dx, dy (mm). One undo step per object."""
    k = _upm()
    for i in ids:
        _translate(i, dx * k, dy * k, "InkMCP: move")
    return {"moved": ids}


@tool()
def align(ids: list[str], mode: str, relative_to: str = "page") -> dict:
    """Align objects by their geometric bounding box.

    mode: left | right | top | bottom | hcenter | vcenter.
    relative_to: 'page', 'first' (first id is the reference and does not move) or 'selection'.
    One undo step per moved object.
    """
    if mode not in ("left", "right", "top", "bottom", "hcenter", "vcenter"):
        raise ValueError("invalid mode")
    if relative_to not in ("page", "first", "selection"):
        raise ValueError("invalid relative_to")
    if not ids:
        raise ValueError("ids must not be empty")
    info = bridge.call("doc_info")
    k = float(info["user_per_mm"])
    bb = _bboxes(ids)
    if relative_to == "page":
        ref = {"x": 0.0, "y": 0.0, "width": info["width_mm"], "height": info["height_mm"]}
    elif relative_to == "first":
        ref = bb[ids[0]]
    else:
        x0 = min(b["x"] for b in bb.values())
        y0 = min(b["y"] for b in bb.values())
        x1 = max(b["x"] + b["width"] for b in bb.values())
        y1 = max(b["y"] + b["height"] for b in bb.values())
        ref = {"x": x0, "y": y0, "width": x1 - x0, "height": y1 - y0}
    targets = ids[1:] if relative_to == "first" else ids
    for i in targets:
        b = bb[i]
        dx = dy = 0.0
        if mode == "left":
            dx = ref["x"] - b["x"]
        elif mode == "right":
            dx = (ref["x"] + ref["width"]) - (b["x"] + b["width"])
        elif mode == "hcenter":
            dx = (ref["x"] + ref["width"] / 2) - (b["x"] + b["width"] / 2)
        elif mode == "top":
            dy = ref["y"] - b["y"]
        elif mode == "bottom":
            dy = (ref["y"] + ref["height"]) - (b["y"] + b["height"])
        else:
            dy = (ref["y"] + ref["height"] / 2) - (b["y"] + b["height"] / 2)
        if abs(dx) > 1e-9 or abs(dy) > 1e-9:
            _translate(i, dx * k, dy * k, "InkMCP: align")
    return {"aligned": targets, "mode": mode, "relative_to": relative_to}


_BOOLEAN = {
    "union": "path-union",
    "difference": "path-difference",
    "intersection": "path-intersection",
    "exclusion": "path-exclusion",
    "division": "path-division",
}


@tool()
def boolean(op: str, ids: list[str]) -> dict:
    """Boolean operation: union | difference | intersection | exclusion | division.

    Inkscape uses z-order: for 'difference' the upper object is cut from the lower one.
    Returns the ids that appeared and disappeared.
    """
    if op not in _BOOLEAN:
        raise ValueError(f"op must be one of {sorted(_BOOLEAN)}")
    if len(ids) < 2:
        raise ValueError("at least two objects are required")
    before = _object_ids()
    bridge.call("select", ids=ids)
    bridge.call("run_action", name=_BOOLEAN[op], arg=None)
    after = _object_ids()
    return {"created": sorted(after - before), "removed": sorted(before - after)}


@tool()
def object_to_path(ids: list[str]) -> dict:
    """Convert objects (rect, circle, text, ...) to paths."""
    before = _object_ids()
    bridge.call("select", ids=ids)
    bridge.call("run_action", name="object-to-path", arg=None)
    after = _object_ids()
    return {"created": sorted(after - before), "removed": sorted(before - after)}


@tool()
def delete_objects(ids: list[str]) -> dict:
    """Delete objects by id (one undo step)."""
    return bridge.call("delete_objects", ids=ids)


@tool()
def get_objects(parent: str | None = None, match: str = "", max_depth: int = 3, limit: int = 200) -> dict:
    """List drawable objects: id, tag, label, layer flag, parent, depth, number of
    children and geometric bbox in mm.

    parent: id of a group or layer to explore (default: the whole document);
    depth 0 = its direct children. match: case-insensitive substring of id or
    label (non-matching groups are still descended). limit: max objects returned
    (0 = no limit); 'total' and 'truncated' tell whether more exist.
    """
    params = {"max_depth": max_depth, "match": match, "limit": limit}
    if parent:
        params["parent"] = parent
    return bridge.call("list_objects", **params)


@tool()
def get_bbox(ids: list[str]) -> dict:
    """Geometric and visual (with stroke) bounding boxes of objects, in mm."""
    return bridge.call("get_bbox", ids=ids)


@tool()
def add_layer(name: str, make_current: bool = True) -> dict:
    """Create a top-level layer and optionally make it the current layer."""
    svg = f'<g inkscape:groupmode="layer" inkscape:label={quoteattr(name)}/>'
    ids = _add(svg, "InkMCP: new layer", parent="root")["ids"]
    if make_current and ids and ids[0]:
        bridge.call("set_current_layer", id=ids[0])
    return {"ids": ids}


@tool()
def set_current_layer(id: str) -> dict:
    """Make the layer with this id the current layer (where new objects are added)."""
    return bridge.call("set_current_layer", id=id)


@tool()
def undo(steps: int = 1) -> dict:
    """Undo the last step(s); returns the names of the undone operations."""
    return bridge.call("undo", steps=steps)


@tool()
def redo(steps: int = 1) -> dict:
    """Redo undone step(s); returns the names of the redone operations."""
    return bridge.call("redo", steps=steps)


INSERT_TIMEOUT = 120.0  # s, for large fragments (thousands of elements)


@tool()
def insert_svg(markup: str, parent: str = "layer", label: str = "InkMCP: insert SVG") -> dict:
    """Insert an SVG fragment as ONE undoable step (fast path for many objects).

    markup: one or more SVG elements (<g>, <path>, <text>, <defs>, gradients, ...),
    without the outer <svg> element. Coordinates are in document user units:
    multiply mm by doc_info()['user_per_mm'] (1 for documents made with new_document).
    The svg, xlink, inkscape and sodipodi namespaces are predeclared.
    parent: 'layer' (current layer; a transformed layer is compensated) or 'root'.
    Children of <defs> go into the document <defs>. Ids that already exist are
    renamed (id-NNN) and references inside the markup are updated: see 'renamed'.
    Returns the number of top-level elements inserted and the first 50 ids.
    """
    if parent not in ("layer", "root"):
        raise ValueError("parent must be 'layer' or 'root'")
    head = markup.lstrip()[:200].lower()
    if head.startswith("<?xml") or re.match(r"<svg[\s>]", head):
        raise ValueError("pass the content of <svg>, not the whole document")
    r = bridge.call("add_svg", _timeout=INSERT_TIMEOUT, svg=markup, label=label, parent=parent)
    ids = r["ids"]
    return {"count": len(ids), "ids": ids[:50], "truncated": len(ids) > 50, "layer_id": r.get("layer_id"),
            "defs_ids": r.get("defs_ids", [])[:50], "reused": r.get("reused", []), "renamed": _renamed(markup, r)}


# ------------------------------------------------------------- style tools

_ID = re.compile(r"^[A-Za-z_][A-Za-z0-9_.-]{0,63}$")


def _check_id(obj_id: str) -> None:
    if not _ID.match(obj_id):
        raise ValueError(f"invalid id: {obj_id!r}")


_DIRECTIONS = {
    "vertical": ("0", "0", "0", "1"),     # top -> bottom
    "horizontal": ("0", "0", "1", "0"),   # left -> right
    "diagonal": ("0", "0", "1", "1"),     # top-left -> bottom-right
}


@tool()
def add_gradient(id: str, colors: list[str], direction: str = "vertical") -> dict:
    """Create a linear gradient (relative to each object it is applied to).

    colors: two or more CSS colors, evenly spaced, from start to end.
    direction: vertical (top->bottom) | horizontal (left->right) | diagonal.
    Apply it with set_style(id=<object>, gradient=<returned id>).
    """
    _check_id(id)
    if len(colors) < 2:
        raise ValueError("at least two colors are required")
    if direction not in _DIRECTIONS:
        raise ValueError(f"direction must be one of {sorted(_DIRECTIONS)}")
    x1, y1, x2, y2 = _DIRECTIONS[direction]
    n = len(colors)
    stops = "".join(
        f'<stop offset="{_fmt(i / (n - 1))}" style={quoteattr(f"stop-color:{c};stop-opacity:1")}/>'
        for i, c in enumerate(colors))
    svg = f'<linearGradient id={quoteattr(id)} x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}">{stops}</linearGradient>'
    return _add_def(svg, "InkMCP: gradient")


@tool()
def add_shadow(id: str, dx: float = 1.2, dy: float = 1.2, blur: float = 0.8,
               opacity: float = 0.35, color: str = "#000000") -> dict:
    """Create a drop-shadow filter (3D effect). dx, dy, blur in mm; opacity 0..1.

    Apply it with set_style(id=<object>, effect=<returned id>).
    """
    _check_id(id)
    if blur < 0 or not 0 <= opacity <= 1:
        raise ValueError("blur must be >= 0 and opacity between 0 and 1")
    k = _upm()
    svg = (f'<filter id={quoteattr(id)} x="-25%" y="-25%" width="160%" height="160%" '
           f'style="color-interpolation-filters:sRGB">'
           f'<feGaussianBlur in="SourceAlpha" stdDeviation="{_fmt(blur * k)}" result="blur"/>'
           f'<feOffset in="blur" dx="{_fmt(dx * k)}" dy="{_fmt(dy * k)}" result="offset"/>'
           f'<feFlood flood-color={quoteattr(color)} flood-opacity="{_fmt(opacity)}" result="color"/>'
           f'<feComposite in="color" in2="offset" operator="in" result="shadow"/>'
           f'<feMerge><feMergeNode in="shadow"/><feMergeNode in="SourceGraphic"/></feMerge>'
           f'</filter>')
    return _add_def(svg, "InkMCP: shadow")


# ------------------------------------------------------------- F3 tools

@tool()
def set_page_size(width_mm: float, height_mm: float) -> dict:
    """Resize the page (mm) keeping the document scale: existing objects are not resized."""
    _positive("width_mm", width_mm)
    _positive("height_mm", height_mm)
    return bridge.call("set_page_size", width_mm=width_mm, height_mm=height_mm)


def _abs_path(path: str) -> str:
    p = Path(path).expanduser()
    if not p.is_absolute():
        raise ValueError(f"path must be absolute: {path}")
    p.parent.mkdir(parents=True, exist_ok=True)
    return str(p)


@tool()
def save_document(path: str) -> dict:
    """Save the active document as Inkscape SVG at an absolute path; it becomes the document file.

    A plan kept in memory is written next to it (<name>.inkmcp-plan.json).
    """
    r = bridge.call("save_document", path=_abs_path(path))
    if _plan_mem.get(_UNSAVED) is not None:
        _write_plan(r["path"], _plan_mem.pop(_UNSAVED))
    return r


EXPORT_TIMEOUT = 180.0  # s; Python extensions (DXF) are slow, especially the first time

_EXPORT = {
    "svg": "org.inkscape.output.svg.inkscape",
    "plain_svg": "org.inkscape.output.svg.plain",
    "pdf": "org.inkscape.output.pdf.cairorenderer",  # cairo-renderer-pdf-out.cpp
    "dxf_r14": "org.ekips.output.dxf_outlines",
    "dxf_r12": "org.inkscape.output.dxf_twelve",
}


@tool()
def export(path: str, format: str, text_to_path: bool = False, area: str = "page", dpi: float = 96.0) -> dict:
    """Export the active document to an absolute path.

    format: svg | plain_svg | pdf | dxf_r14 | dxf_r12 | png.
    text_to_path: convert texts to paths in the exported file only (the document is restored).
    area and dpi apply to png only ('page' or 'drawing').
    """
    path = _abs_path(path)
    if format == "png":
        return bridge.call("render_png", path=path, dpi=dpi, area=area)
    if format not in _EXPORT:
        raise ValueError(f"format must be one of {sorted(_EXPORT) + ['png']}")
    converted = False
    if text_to_path:
        texts = [o["id"] for o in bridge.call("list_objects", max_depth=100, limit=0)["objects"]
                 if o["id"] and o["tag"] == "svg:text"]
        if texts:
            bridge.call("select", ids=texts)
            bridge.call("run_action", name="object-to-path", arg=None)
            converted = True
    try:
        return bridge.call("export_document", _timeout=EXPORT_TIMEOUT, path=path, extension_id=_EXPORT[format])
    finally:
        if converted:
            bridge.call("undo")


def _snapshot_dir() -> Path:
    fn = bridge.call("doc_info").get("filename")
    if fn:
        p = Path(fn)
        return p.with_name(p.stem + ".snapshots")
    return Path(tempfile.gettempdir()) / "inkmcp-snapshots" / "untitled"


_NAME = re.compile(r"^[A-Za-z0-9 _.-]{1,64}$")


@tool()
def snapshot(name: str) -> dict:
    """Save a named copy of the active document (the document file name does not change).

    Saved document: <name>.snapshots/ next to it; unsaved: a temporary folder.
    """
    if not _NAME.match(name):
        raise ValueError("name: 1-64 characters among letters, digits, space, _ . -")
    d = _snapshot_dir()
    d.mkdir(parents=True, exist_ok=True)
    return bridge.call("save_copy", path=str(d / f"{name}.svg"))


@tool()
def list_snapshots() -> list[dict]:
    """List snapshots of the active document (name, path, size)."""
    d = _snapshot_dir()
    if not d.is_dir():
        return []
    return [{"name": f.stem, "path": str(f), "bytes": f.stat().st_size} for f in sorted(d.glob("*.svg"))]


@tool()
def restore_snapshot(name: str) -> dict:
    """Open a snapshot in a NEW window; the current document is left untouched."""
    f = _snapshot_dir() / f"{name}.svg"
    if not f.is_file():
        raise ValueError(f"snapshot not found: {name}")
    return bridge.call("open_document", path=str(f))


# Plan of numbered steps, as in ClaudeCAD. Stored next to the saved document
# (<name>.inkmcp-plan.json); kept in memory while the document is unsaved.
_UNSAVED = "<unsaved>"
_plan_mem: dict[str, list] = {}
_STATUS = ("todo", "doing", "done", "error", "skipped")


def _plan_file(fn: str) -> Path:
    p = Path(fn)
    return p.with_name(p.stem + ".inkmcp-plan.json")


def _write_plan(fn: str, steps: list) -> None:
    _plan_file(fn).write_text(json.dumps({"steps": steps}, indent=2, ensure_ascii=False), encoding="utf-8")


def _load_plan() -> tuple[str | None, list]:
    fn = bridge.call("doc_info").get("filename")
    if fn:
        f = _plan_file(fn)
        if f.is_file():
            return fn, json.loads(f.read_text(encoding="utf-8")).get("steps", [])
        return fn, []
    return None, _plan_mem.get(_UNSAVED, [])


def _store_plan(fn: str | None, steps: list) -> None:
    if fn:
        _write_plan(fn, steps)
    else:
        _plan_mem[_UNSAVED] = steps


@tool()
def get_plan() -> dict:
    """Return the plan of the active document: numbered steps with status."""
    fn, steps = _load_plan()
    return {"document": fn, "steps": steps}


@tool()
def update_plan(steps: list[str]) -> dict:
    """Replace the plan with these step descriptions (all 'todo'), numbered from 1."""
    fn, _ = _load_plan()
    new = [{"n": i + 1, "text": t, "status": "todo"} for i, t in enumerate(steps)]
    _store_plan(fn, new)
    return {"document": fn, "steps": new}


@tool()
def set_step_status(n: int, status: str, note: str = "") -> dict:
    """Set the status of plan step n: todo | doing | done | error | skipped (optional note)."""
    if status not in _STATUS:
        raise ValueError(f"status must be one of {_STATUS}")
    fn, steps = _load_plan()
    for s in steps:
        if s["n"] == n:
            s["status"] = status
            if note:
                s["note"] = note
            break
    else:
        raise ValueError(f"no step {n}")
    _store_plan(fn, steps)
    return {"document": fn, "steps": steps}


def main() -> None:
    print(singleton.claim(), file=sys.stderr)
    try:
        mcp.run()
    except BridgeError as e:  # pragma: no cover
        raise SystemExit(str(e))


if __name__ == "__main__":
    main()
