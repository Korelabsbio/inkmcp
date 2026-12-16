# SPDX-License-Identifier: GPL-3.0-or-later
"""Minimal client for the InkMCP bridge (one JSON object per line over TCP 127.0.0.1)."""

import json
import os
import socket
import threading
from itertools import count


class BridgeError(RuntimeError):
    pass


class BridgeClient:
    def __init__(self, host: str = "127.0.0.1", port: int | None = None, timeout: float = 30.0):
        self.host = host
        self.port = port or int(os.environ.get("INKMCP_PORT", "8765"))
        self.timeout = timeout
        self._sock: socket.socket | None = None
        self._file = None
        self._ids = count(1)
        # MCP tools may run in parallel threads: one request/response at a time.
        self._lock = threading.Lock()

    def _connect(self) -> None:
        if self._sock is not None:
            return
        try:
            self._sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        except OSError as e:
            self._sock = None
            raise BridgeError(
                f"Inkscape bridge not reachable on {self.host}:{self.port} ({e}). "
                "Start Inkscape with INKSCAPE_MCP_BRIDGE_PORT set."
            ) from e
        self._file = self._sock.makefile("rwb")

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            finally:
                self._sock = None
                self._file = None

    def call(self, cmd: str, _timeout: float | None = None, **params):
        """Send one request and return its result; raise BridgeError on failure.

        `_timeout` overrides the default timeout for slow commands (exports that
        run Python extensions can take well over 30 s on the first run).
        """
        with self._lock:
            return self._call(cmd, params, _timeout)

    def _call(self, cmd: str, params: dict, timeout: float | None = None):
        self._connect()
        self._sock.settimeout(timeout or self.timeout)
        req_id = next(self._ids)
        line = json.dumps({"id": req_id, "cmd": cmd, "params": params}) + "\n"
        try:
            self._file.write(line.encode("utf-8"))
            self._file.flush()
            raw = self._file.readline()
        except OSError as e:
            self.close()
            raise BridgeError(f"bridge I/O error: {e}") from e
        if not raw:
            self.close()
            raise BridgeError("bridge closed the connection")
        resp = json.loads(raw)
        if resp.get("id") != req_id:
            self.close()
            raise BridgeError(f"response id mismatch: {resp.get('id')} != {req_id}")
        if not resp.get("ok"):
            raise BridgeError(resp.get("error", "unknown error"))
        return resp.get("result")
