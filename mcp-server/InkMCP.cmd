@echo off
rem InkMCP: avvia Inkscape con il ponte MCP attivo su 127.0.0.1
set INKSCAPE_MCP_BRIDGE_PORT=8765
start "" "C:\dev\inkscape\build\inkscape\bin\inkscape.exe" %*
