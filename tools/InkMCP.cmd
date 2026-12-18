@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem InkMCP: start Inkscape with the MCP bridge enabled on 127.0.0.1
set INKSCAPE_MCP_BRIDGE_PORT=8765
start "" "%~dp0..\build\inkscape\bin\inkscape.exe" %*
