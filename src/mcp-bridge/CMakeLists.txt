# SPDX-License-Identifier: GPL-2.0-or-later
# InkMCP bridge - added by Kore Anodos, 2026-12-15

set(mcp_bridge_SRC
  mcp-bridge.cpp

  # -------
  # Headers
  mcp-bridge.h
  third_party/json.hpp
)

add_inkscape_source("${mcp_bridge_SRC}")
