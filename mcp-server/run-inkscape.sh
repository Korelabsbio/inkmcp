#!/usr/bin/env bash
# Start the InkMCP build of Inkscape with the bridge enabled (run from MSYS2 UCRT64).
cd "$(dirname "$0")/.."
INKSCAPE_MCP_BRIDGE_PORT="${INKMCP_PORT:-8765}" ./build/inkscape/bin/inkscape.exe "$@"
