# SPDX-License-Identifier: GPL-3.0-or-later
"""F1 acceptance checks for the InkMCP bridge. Standard library only.

Usage (Inkscape already running with INKSCAPE_MCP_BRIDGE_PORT=8765 and a document open):
    python test_bridge.py [port]
"""

import sys

sys.path.insert(0, ".")
from inkmcp_server.bridge import BridgeClient, BridgeError  # noqa: E402

port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
b = BridgeClient(port=port)
fails = 0


def check(name, fn):
    global fails
    try:
        out = fn()
        print(f"[OK]   {name}: {out}")
    except Exception as e:  # noqa: BLE001
        fails += 1
        print(f"[FAIL] {name}: {e}")


check("ping", lambda: b.call("ping"))
check("version", lambda: b.call("version"))
check("list_actions (count)", lambda: len(b.call("list_actions")["actions"]))
check("get_xml (length)", lambda: len(b.call("get_xml")["svg"]))
check("render_png", lambda: b.call("render_png", dpi=96, area="page"))
check("run_action select-all", lambda: b.call("run_action", name="select-all", arg=None))


def unknown_action():
    try:
        b.call("run_action", name="no-such-action")
    except BridgeError as e:
        return f"error as expected: {e}"
    raise AssertionError("unknown action did not fail")


check("unknown action -> error", unknown_action)


def bad_arg():
    try:
        b.call("run_action", name="export-dpi", arg="not-a-number")
    except BridgeError as e:
        return f"error as expected: {e}"
    raise AssertionError("bad argument did not fail")


check("wrong argument type -> error", bad_arg)
check("ping after errors", lambda: b.call("ping"))

print("\nRESULT:", "all checks passed" if fails == 0 else f"{fails} check(s) failed")
sys.exit(1 if fails else 0)
