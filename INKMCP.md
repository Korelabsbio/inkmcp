# InkMCP — Inkscape 1.4.4 with a local MCP bridge

InkMCP is a fork of [Inkscape](https://inkscape.org) 1.4.4 that lets an AI assistant
(Claude, through the Model Context Protocol) draw and edit the document open in
Inkscape, step by step, with millimetre precision.

* Fork base: tag `INKSCAPE_1_4_4`, branch `inkmcp`.
* Changes to Inkscape: the new module `src/mcp-bridge/` plus two lines
  (`src/inkscape-application.cpp`, `src/CMakeLists.txt`), each marked with date and author;
  the DLL list in `CMakeScripts/InstallMSYS2.cmake`; launch scripts in `tools/`.
* MCP server: separate repository
  [Korelabsbio/inkmcp-server](https://github.com/Korelabsbio/inkmcp-server) (Python).
* License: GPL-3.0-or-later, like the Inkscape binary it builds on
  (see `COPYING`). `src/mcp-bridge/third_party/json.hpp` is nlohmann/json 3.11.3, MIT.
* No binaries are distributed: build it yourself as described below.

## How it works

```
Claude ──MCP (stdio)──► inkmcp-server (Python)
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
   git clone https://github.com/Korelabsbio/inkmcp.git /c/dev/inkscape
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

From Windows: double-click `tools\InkMCP.cmd` (or a desktop shortcut to it).
From the repository root, in UCRT64:

```
bash tools/run-inkscape.sh
```

The bridge version is reported by the MCP tool `status`; the server requires
0.4.1 or later.

## MCP server

The MCP server lives in its own repository:
[Korelabsbio/inkmcp-server](https://github.com/Korelabsbio/inkmcp-server).
Install it with [uv](https://docs.astral.sh/uv/), which creates the environment:

```
git clone https://github.com/Korelabsbio/inkmcp-server.git C:\dev\inkmcp-server
cd C:\dev\inkmcp-server
uv sync
```

Register it in Claude Desktop (`claude_desktop_config.json`; with the Microsoft
Store version the file is under `%LOCALAPPDATA%\Claude-Data\claude_<id>\`, not
`%APPDATA%\Claude\`), pointing at the environment's Python (with Claude Desktop
19.39161, launching through `uv run` fails):

```json
"inkmcp": {
  "command": "C:\\dev\\inkmcp-server\\.venv\\Scripts\\python.exe",
  "args": ["-m", "inkmcp_server.server"],
  "env": { "INKMCP_PORT": "8765" }
}
```

After changing the configuration, close Claude Desktop completely (see the
server's README if the change seems to have no effect).

The list of tools and the usage notes are in the server's README.

## Bridge notes

* Commands that modify the document each create one undo step; `undo` and `redo`
  return the names of the operations.
* If an export extension fails, Inkscape shows a modal error window: the bridge
  waits until it is closed, so the call times out. Close the window to continue.
* DXF export uses Inkscape's Python extensions: it needs the DLLs of build step 6.
  The first export after starting Inkscape can take more than a minute.
* The bridge has no authentication: while it is enabled, any local process can
  control Inkscape. Enable it only when you use it.
