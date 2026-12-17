# InkMCP — Inkscape 1.4.4 with a local MCP bridge

InkMCP is a fork of [Inkscape](https://inkscape.org) 1.4.4 that lets an AI assistant
(Claude, through the Model Context Protocol) draw and edit the document open in
Inkscape, step by step, with millimetre precision.

* Fork base: tag `INKSCAPE_1_4_4`, branch `inkmcp`.
* Changes to Inkscape: the new module `src/mcp-bridge/` plus two lines
  (`src/inkscape-application.cpp`, `src/CMakeLists.txt`), each marked with date and author.
* MCP server: `mcp-server/` (Python).
* License: GPL-3.0-or-later, like the Inkscape binary it builds on
  (see `COPYING`). `src/mcp-bridge/third_party/json.hpp` is nlohmann/json 3.11.3, MIT.
* No binaries are distributed: build it yourself as described below.

## How it works

```
Claude ──MCP (stdio)──► mcp-server (Python)
                            │ JSON lines over TCP 127.0.0.1
                            ▼
                Inkscape + src/mcp-bridge (C++)
```

The bridge is **off by default**. It starts only when the environment variable
`INKSCAPE_MCP_BRIDGE_PORT` is set (1024–65535), listens on 127.0.0.1 only and
serves one client at a time. Without the variable Inkscape behaves exactly like
the original. Every command that modifies the document creates one undo step.

## Build on Windows (MSYS2)

1. Install MSYS2 in `C:\msys64` and open the **MSYS2 UCRT64** shell.
   If `pacman -Syu` reports keyring errors, run
   `pacman-key --init && pacman-key --populate msys2` first.
2. Update: `pacman -Syu` (repeat until nothing is left), then `pacman -S git`.
3. Get the source and the branch:
   ```
   git clone <this repository> /c/dev/inkscape
   cd /c/dev/inkscape
   git switch inkmcp
   git submodule update --init --recursive
   ```
4. Dependencies — use the script **of this branch** (the one on Inkscape `master`
   installs the GTK4 dependencies of 1.5):
   ```
   ./buildtools/msys2installdeps.sh
   ```
5. Configure and build. PDF **import** must be disabled: the Poppler version
   shipped by MSYS2 is newer than the one Inkscape 1.4.4 was written for
   (`src/extension/internal/pdfinput/pdf-input.cpp` does not compile).
   PDF **export** is not affected (it uses Cairo).
   ```
   mkdir build && cd build
   cmake -G Ninja -DCMAKE_BUILD_TYPE=Debug -DENABLE_POPPLER=OFF -DENABLE_POPPLER_CAIRO=OFF ..
   ninja && ninja install
   ```
   The CMake message about a failed symbolic link (`inkscape_datadir`) only
   affects the test suite.
6. Check that the installed tree has every DLL it needs (Python extensions
   included). `CMakeScripts/InstallMSYS2.cmake` copies a fixed list of DLLs written
   for older MSYS2 packages; this fork adds `libz-1.dll` (zlib name used by the
   current MSYS2 Python: without it the DXF export fails with
   `DLL load failed while importing zlib`), OpenSSL 4 (`libcrypto-4*`, `libssl-4*`),
   GnuTLS and its dependencies, `libavif`, `libjasper` and `libx264`.
   The `api-ms-win-*` entries reported by the checker are Windows API sets: ignore them.
   ```
   pacman -S mingw-w64-ucrt-x86_64-ntldd
   python buildtools/msys2checkdeps.py check-missing build/inkscape -w build/inkscape/bin 2>&1 | grep -v api-ms-win
   ```

## Run

From the repository root, in UCRT64:

```
bash mcp-server/run-inkscape.sh
```

## MCP server

Requires [uv](https://docs.astral.sh/uv/). Check the bridge without any MCP client
(Inkscape running, a document open):

```
cd mcp-server
python test_bridge.py
```

Register in Claude Desktop (`claude_desktop_config.json`; on recent Windows
versions the file is under `%LOCALAPPDATA%\Claude-Data\claude_<id>\`, not
`%APPDATA%\Claude\`):

```json
"inkmcp": {
  "command": "C:\\Users\\<you>\\.local\\bin\\uv.exe",
  "args": ["--directory", "C:\\dev\\inkscape\\mcp-server", "run", "inkmcp-server"],
  "env": { "INKMCP_PORT": "8765" }
}
```

Restart Claude Desktop completely after changing the server code. The server
terminates a previous orphan instance of itself at start-up.

## Tools (all lengths in mm, origin at the top-left of the page)

| Group | Tools |
|---|---|
| Status | `status`, `doc_info`, `get_state`, `screenshot` |
| Document | `new_document`, `set_page_size`, `save_document`, `export` (svg, plain_svg, pdf, png, dxf_r14, dxf_r12) |
| Shapes | `add_rect`, `add_circle`, `add_ellipse`, `add_line`, `add_path`, `add_text` |
| Editing | `set_style` (fill, stroke, gradient, effect), `move`, `align`, `boolean`, `object_to_path`, `delete_objects` |
| Style | `add_gradient` (linear, vertical/horizontal/diagonal), `add_shadow` (drop shadow, 3D effect) |
| Bulk | `insert_svg` (any SVG fragment, current layer or root, one undo step; coordinates in user units; `<defs>` content goes to the document `<defs>`; clashing ids are renamed `id-NNN` with references updated, reported in `renamed`) |
| Layers | `add_layer`, `set_current_layer` |
| Reading | `get_objects` (filters `parent`, `match`, `limit`), `get_bbox`, `get_state` (`id`, `max_chars`) |
| History | `undo`, `redo` (return the names of the operations),  `snapshot`, `list_snapshots`, `restore_snapshot` |
| Plan | `get_plan`, `update_plan`, `set_step_status` |
| Generic | `list_actions`, `run_action` |

Notes:

* DXF export uses Inkscape's Python extensions: it needs a working Python with the
  extension modules in the build (see build step 6). The first export after
  starting Inkscape can take more than a minute (the server waits up to 180 s).
* If an extension fails, Inkscape shows a modal error window: the bridge waits
  until it is closed, so the tool call times out. Close the window to continue.
* `restore_snapshot` opens the snapshot in a new window and never overwrites the
  current document.
* After Inkscape is restarted, the first call finds the old connection closed:
  read-only commands reconnect and retry once; commands that modify the document
  are not retried (to avoid applying them twice) and report an explicit error.
