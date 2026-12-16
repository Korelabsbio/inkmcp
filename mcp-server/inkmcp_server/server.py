# SPDX-License-Identifier: GPL-3.0-or-later
"""InkMCP server - phase F1 tools: status, get_state, list_actions, run_action, screenshot."""

from typing import Any

from mcp.server.mcpserver import Image, MCPServer

from .bridge import BridgeClient, BridgeError

mcp = MCPServer("inkmcp")
bridge = BridgeClient()


@mcp.tool()
def status() -> dict:
    """Check the connection to Inkscape and report Inkscape and bridge versions."""
    bridge.call("ping")
    return bridge.call("version")


@mcp.tool()
def get_state() -> str:
    """Return the SVG source of the active Inkscape document."""
    return bridge.call("get_xml")["svg"]


@mcp.tool()
def list_actions(contains: str = "") -> list[dict]:
    """List available Inkscape actions (name, group app/win/doc, param_type).

    Use `contains` to filter by substring, e.g. "export" or "path".
    """
    actions = bridge.call("list_actions")["actions"]
    if contains:
        actions = [a for a in actions if contains in a["name"]]
    return actions


@mcp.tool()
def run_action(name: str, arg: Any = None) -> dict:
    """Run one Inkscape action on the active document.

    `arg` must match the action's param_type: b=bool, i=int, d=number, s=string,
    (dd)=[number, number], none=null. This modifies the document: confirm with
    the user before calling it.
    """
    return bridge.call("run_action", name=name, arg=arg)


@mcp.tool()
def screenshot(dpi: float = 96.0, area: str = "page") -> Image:
    """Render the active document to PNG (area 'page' or 'drawing') and return the image."""
    result = bridge.call("render_png", dpi=dpi, area=area)
    return Image(path=result["path"])


def main() -> None:
    try:
        mcp.run()
    except BridgeError as e:  # pragma: no cover
        raise SystemExit(str(e))


if __name__ == "__main__":
    main()
