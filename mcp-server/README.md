# InkMCP server (phase F1)

MCP server that drives the InkMCP build of Inkscape 1.4.4 through the local bridge
(`src/mcp-bridge`). License: GPL-3.0-or-later.

## Run Inkscape with the bridge

From MSYS2 UCRT64, in the repository root:

    ./mcp-server/run-inkscape.sh

The bridge listens on 127.0.0.1:8765 (override with `INKMCP_PORT`). Without
`INKSCAPE_MCP_BRIDGE_PORT` Inkscape behaves exactly like the original.

## Acceptance checks (no MCP client needed)

With Inkscape running and a document open, from a Windows terminal:

    cd C:\dev\inkscape\mcp-server
    python test_bridge.py

## Register with Claude

Claude Desktop (`claude_desktop_config.json`):

    {
      "mcpServers": {
        "inkmcp": {
          "command": "uv",
          "args": ["--directory", "C:\\dev\\inkscape\\mcp-server", "run", "inkmcp-server"],
          "env": { "INKMCP_PORT": "8765" }
        }
      }
    }

## Tools (F1)

| Tool | Effect |
|---|---|
| status | ping + Inkscape/bridge versions |
| get_state | SVG of the active document |
| list_actions | actions with group and parameter type |
| run_action | run one action (modifies the document) |
| screenshot | PNG render of page or drawing |
