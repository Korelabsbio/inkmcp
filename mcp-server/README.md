# inkmcp-server — let Claude draw in Inkscape

MCP server that lets **Claude** (for example in Claude Desktop) work live on the
document open in **Inkscape**, through the
[Model Context Protocol](https://modelcontextprotocol.io).

It talks to a small bridge compiled into Inkscape, so it needs the InkMCP build of
Inkscape: **[Korelabsbio/inkmcp](https://github.com/Korelabsbio/inkmcp)**, a fork of
Inkscape 1.4.4 (branch `inkmcp`). With a stock Inkscape the server cannot connect.

## What it is for

You ask Claude to draw or edit, and it works step by step on the open document:

* shapes, text and paths with dimensions in millimetres, origin at the top-left of the page;
* fills, strokes, gradients and drop shadows, booleans, alignment, layers;
* checks after every step with bounding boxes and screenshots;
* save, export SVG, plain SVG, PDF, PNG and DXF R12/R14 (for example logos and
  panels to import in FreeCAD);
* one undo step per command, named undo/redo, snapshots and a step-by-step plan
  stored next to the document.

## How it connects to Claude

```
Claude Desktop ──MCP (stdio)──► inkmcp-server (this repository, Python)
                                    │ one JSON object per line, TCP 127.0.0.1:8765
                                    ▼
                    Inkscape + src/mcp-bridge (C++, Korelabsbio/inkmcp)
```

* Claude Desktop starts this server and talks to it over stdio.
* The server turns each tool call into one bridge command and sends it to
  Inkscape over a local TCP connection.
* The bridge runs the command on Inkscape's main loop with Inkscape's own APIs
  (documents, actions, undo history, export extensions). It is off unless
  Inkscape is started with `INKSCAPE_MCP_BRIDGE_PORT`, listens on 127.0.0.1 only
  and serves one client at a time.
* At connection time the server checks the bridge version (0.4.1 or later required).
* If Inkscape is restarted, read-only commands reconnect and retry once; commands
  that modify the document are never retried, so nothing is applied twice.

## Install

Requirements: Windows with the InkMCP build of Inkscape (see the fork's
`INKMCP.md`), [uv](https://docs.astral.sh/uv/), Claude Desktop.

```
git clone https://github.com/Korelabsbio/inkmcp-server.git C:\dev\inkmcp-server
```

Register the server in Claude Desktop (`claude_desktop_config.json`; on recent
Windows versions the file is under `%LOCALAPPDATA%\Claude-Data\claude_<id>\`, not
`%APPDATA%\Claude\`):

```json
"mcpServers": {
  "inkmcp": {
    "command": "C:\\Users\\<you>\\.local\\bin\\uv.exe",
    "args": ["--directory", "C:\\dev\\inkmcp-server", "run", "inkmcp-server"],
    "env": { "INKMCP_PORT": "8765" }
  }
}
```

Restart Claude Desktop completely (Quit from the notification area) after any
change to the configuration or to the server code. The server terminates a
previous orphan instance of itself at start-up.

## Use

1. Start Inkscape with the bridge enabled: `tools\InkMCP.cmd` in the fork (or
   `tools/run-inkscape.sh` from MSYS2 UCRT64).
2. Open Claude Desktop and ask, for example, "check the connection to Inkscape"
   (tool `status`), then describe the drawing.

Check the bridge without any MCP client (Inkscape running, a document open):

```
python test_bridge.py [port]
```

## Tools (all lengths in mm, origin at the top-left of the page)

| Group | Tools |
|---|---|
| Status | `status`, `doc_info`, `get_state` (`id`, `max_chars`), `screenshot` |
| Document | `new_document`, `set_page_size`, `save_document`, `export` (svg, plain_svg, pdf, png, dxf_r14, dxf_r12) |
| Shapes | `add_rect`, `add_circle`, `add_ellipse`, `add_line`, `add_path`, `add_text` |
| Editing | `set_style` (fill, stroke, gradient, effect), `move`, `align`, `boolean`, `object_to_path`, `delete_objects` |
| Style | `add_gradient` (linear, vertical/horizontal/diagonal), `add_shadow` (drop shadow, 3D effect) |
| Bulk | `insert_svg` (any SVG fragment, one undo step; coordinates in user units; `<defs>` content goes to the document `<defs>`; clashing ids are renamed `id-NNN` with references updated, reported in `renamed`) |
| Layers | `add_layer`, `set_current_layer` |
| Reading | `get_objects` (filters `parent`, `match`, `limit`), `get_bbox` |
| History | `undo`, `redo` (return the names of the operations), `snapshot`, `list_snapshots`, `restore_snapshot` |
| Plan | `get_plan`, `update_plan`, `set_step_status` |
| Generic | `list_actions`, `run_action` |

## Notes

* DXF export uses Inkscape's Python extensions. The first export after starting
  Inkscape can take more than a minute (the server waits up to 180 s).
* If an extension fails, Inkscape shows a modal error window: the bridge waits
  until it is closed, so the tool call times out. Close the window to continue.
* `restore_snapshot` opens the snapshot in a new window and never overwrites the
  current document.
* Security: the bridge has no authentication. While it is enabled, any local
  process can control Inkscape. Enable it only when you use it.
* Tested on Windows 11 only.

## License

GPL-3.0-or-later (see `LICENSE`). Not affiliated with the Inkscape project.
