# SPDX-License-Identifier: GPL-3.0-or-later
"""Minimal client for the InkMCP bridge (one JSON object per line over TCP 127.0.0.1)."""

import json
import os
import socket
import threading
from itertools import count


class BridgeError(RuntimeError):
    pass


class _ConnectionLost(BridgeError):
    """The TCP connection broke (reset/EOF), e.g. because Inkscape was restarted."""


# Oldest bridge this server works with (commands undo/redo, list_objects filters,
# add_svg with defs and id-clash handling, get_xml with SVG default namespace).
MIN_BRIDGE = (0, 4, 1)


def _parse_version(v: str) -> tuple[int, ...]:
    try:
        return tuple(int(x) for x in v.split("."))
    except (AttributeError, ValueError):
        return (0,)


# Commands that do not modify the document: safe to repeat after a reconnection.
READ_ONLY = frozenset({
    "ping", "version", "doc_info", "list_actions", "list_objects",
    "get_xml", "get_bbox", "render_png",
})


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
            reused = self._sock is not None
            try:
                return self._call(cmd, params, _timeout)
            except _ConnectionLost as e:
                if not reused:
                    raise BridgeError(str(e)) from e
                # The kept connection belonged to a previous Inkscape session.
                if cmd in READ_ONLY:
                    return self._call(cmd, params, _timeout)  # reconnects once
                raise BridgeError(
                    f"connection to Inkscape was reset (Inkscape restarted?): '{cmd}' was NOT "
                    "retried, to avoid applying it twice. Check the document state "
                    "(get_objects) and repeat the command if needed."
                ) from e

    def _call(self, cmd: str, params: dict, timeout: float | None = None):
        new = self._sock is None
        self._connect()
        if new:
            self._check_version()
        return self._exchange(cmd, params, timeout)

    def _check_version(self) -> None:
        """Refuse an Inkscape build whose bridge is older than MIN_BRIDGE."""
        v = (self._exchange("version", {}, None) or {}).get("bridge", "")
        if _parse_version(v) < MIN_BRIDGE:
            self.close()
            need = ".".join(map(str, MIN_BRIDGE))
            raise BridgeError(
                f"the Inkscape bridge is version {v or 'unknown'}, this server needs {need} or later: "
                "rebuild Inkscape from https://github.com/Korelabsbio/inkmcp (branch inkmcp)."
            )

    def _exchange(self, cmd: str, params: dict, timeout: float | None = None):
        self._sock.settimeout(timeout or self.timeout)
        req_id = next(self._ids)
        line = json.dumps({"id": req_id, "cmd": cmd, "params": params}) + "\n"
        try:
            self._file.write(line.encode("utf-8"))
            self._file.flush()
            raw = self._file.readline()
        except TimeoutError as e:  # the command may still be running: never retried
            self.close()
            raise BridgeError(f"bridge I/O error: timed out after {timeout or self.timeout:.0f} s") from e
        except OSError as e:
            self.close()
            raise _ConnectionLost(f"bridge I/O error: {e}") from e
        if not raw:
            self.close()
            raise _ConnectionLost("bridge closed the connection")
        resp = json.loads(raw)
        if resp.get("id") != req_id:
            self.close()
            raise BridgeError(f"response id mismatch: {resp.get('id')} != {req_id}")
        if not resp.get("ok"):
            raise BridgeError(resp.get("error", "unknown error"))
        return resp.get("result")
