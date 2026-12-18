# InkMCP — Inkscape with a live MCP bridge for Claude

![InkMCP: from your prompt to a drawing in Inkscape](docs/inkmcp-overview.png)

*Drawn in Inkscape by Claude through InkMCP itself ([SVG source](docs/inkmcp-overview.svg)).*

This is a fork of **Inkscape 1.4.4** (tag `INKSCAPE_1_4_4`, upstream
https://gitlab.com/inkscape/inkscape). It lets **Claude** work directly on the
document open in Inkscape through the **Model Context Protocol (MCP)**. It is not
affiliated with the Inkscape project.

**What it is for.** You ask Claude, for example in Claude Desktop, to draw or
edit, and it works step by step on the open document: it creates shapes, text and
paths with dimensions in millimetres; applies fills, gradients and shadows,
booleans and alignment; checks every step with bounding boxes and screenshots;
saves and exports SVG, PDF, PNG and DXF R12/R14 (for example logos and panels for
FreeCAD), with undo and snapshots.

**How it connects to Claude.**

```
Claude Desktop ⇄ MCP (stdio) ⇄ inkmcp-server (Python) ⇄ JSON lines over TCP 127.0.0.1:8765 ⇄ bridge inside Inkscape (src/mcp-bridge, C++)
```

* **The bridge** is compiled into Inkscape. It starts only when the variable
  `INKSCAPE_MCP_BRIDGE_PORT` is set, listens only on `127.0.0.1` and accepts one
  client at a time. It runs commands on Inkscape's main loop through Inkscape's
  own APIs (documents, actions, undo history, export extensions). Every command
  that modifies the document creates exactly one undo step.
* **The MCP server**,
  [Korelabsbio/inkmcp-server](https://github.com/Korelabsbio/inkmcp-server), is
  started by Claude Desktop. It offers Claude typed tools in millimetres and turns
  them into bridge commands.

**Changes from upstream:** `src/mcp-bridge/`, two lines in
`src/inkscape-application.cpp` and `src/CMakeLists.txt`, the DLL list in
`CMakeScripts/InstallMSYS2.cmake`, `tools/` (launch scripts) and `INKMCP.md`.
To see them: `git diff INKSCAPE_1_4_4 inkmcp --stat`.

**Getting started:** build on Windows with MSYS2, launch with the bridge and
register the server in Claude Desktop: see [INKMCP.md](INKMCP.md).
The full development history, with the problems met and how they were solved,
is in [docs/InkMCP-development-log.pdf](docs/InkMCP-development-log.pdf).

InkMCP is one of three MCP integrations by the same author: with
[FreeCAD-MCP-Assistant](https://github.com/Korelabsbio/FreeCAD-MCP-Assistant) and the
[Components Manager](https://github.com/Korelabsbio/components-manager) database, Claude can
move a logo from Inkscape to a FreeCAD part (DXF) and manage the parts used in KiCad
([diagram](docs/mcp-ecosystem.png)).

**Security note:** the bridge has no authentication. While it is enabled, any
local process can control Inkscape. Enable it only when you use it.

**Status:** tested on Windows 11 with MSYS2 UCRT64 only. No binaries are
distributed. License: GPL-3.0-or-later, as Inkscape.

---

*The original Inkscape README follows.*

Inkscape. Draw Freely.
======================

[https://inkscape.org/](https://inkscape.org/)

Inkscape is a Free and open source vector graphics editor. It offers a rich set
of features and is widely used for both artistic and technical illustrations
such as cartoons, clip art, logos, typography, diagramming and flowcharting.
It uses vector graphics to allow for sharp printouts and renderings at
unlimited resolution and is not bound to a fixed number of pixels like raster
graphics. Inkscape uses the standardized SVG file format as its main format,
which is supported by many other applications including web browsers.

SVG Features include basic shapes, paths, text, markers, clones,
alpha blending, transforms, gradients, and grouping.
In addition, Inkscape supports Creative Commons meta-data, node-editing,
layers, complex path operations, text-on-path, and SVG XML editing.
It also imports several formats like EPS, Postscript,
JPEG, PNG, BMP, and TIFF and exports PNG as well as multiple vector-based
formats.

Inkscape's main motivations are to provide the Open Source community
with a fully W3C compliant XML, SVG, and CSS2 drawing tool emphasizing a
lightweight core with powerful features added as extensions, and the
establishment of a friendly, open, community-oriented development
processes.

[![build status](https://gitlab.com/inkscape/inkscape/badges/master/pipeline.svg)](https://gitlab.com/inkscape/inkscape/-/commits/master)
[![Build Status](https://ci.appveyor.com/api/projects/status/gitlab/inkscape/inkscape?branch=master&svg=true)](https://ci.appveyor.com/project/inkscape/inkscape)

For installation, please see: [INSTALL.md](INSTALL.md)
