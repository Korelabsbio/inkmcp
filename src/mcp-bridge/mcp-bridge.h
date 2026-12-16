// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * InkMCP bridge: local TCP endpoint that lets an external MCP server drive
 * the running Inkscape instance.
 *
 * Added by Kore Anodos, 2026-12-15 (InkMCP fork of Inkscape 1.4.4).
 *
 * The bridge is disabled unless the environment variable
 * INKSCAPE_MCP_BRIDGE_PORT is set to a port number (1024-65535).
 * It listens on 127.0.0.1 only and serves one client at a time.
 * Protocol: one JSON object per line, request {"id","cmd","params"},
 * response {"id","ok","result"|"error"}.
 */

#ifndef INKSCAPE_MCP_BRIDGE_H
#define INKSCAPE_MCP_BRIDGE_H

class InkscapeApplication;

namespace Inkscape {
namespace MCPBridge {

/// Start the bridge if INKSCAPE_MCP_BRIDGE_PORT is set. Safe to call once at startup.
void start(InkscapeApplication *app);

} // namespace MCPBridge
} // namespace Inkscape

#endif // INKSCAPE_MCP_BRIDGE_H
