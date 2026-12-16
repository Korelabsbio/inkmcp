# SPDX-License-Identifier: GPL-3.0-or-later
"""Keep a single InkMCP server instance per user (Windows).

On start, the server records its PID and process creation time. If the file
names a previous instance that is still running (same PID *and* same creation
time, so a reused PID is never killed), that instance is terminated: it is an
orphan left behind by a previous Claude Desktop session.
"""

import json
import os
import sys
import tempfile
from pathlib import Path

PIDFILE = Path(os.environ.get("LOCALAPPDATA", tempfile.gettempdir())) / "inkmcp" / "server.pid"

if sys.platform == "win32":
    import ctypes
    from ctypes import wintypes

    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _PROCESS_TERMINATE = 0x0001
    _PROCESS_QUERY_LIMITED_INFORMATION = 0x1000

    class _FILETIME(ctypes.Structure):
        _fields_ = [("lo", wintypes.DWORD), ("hi", wintypes.DWORD)]

    _k32.OpenProcess.restype = wintypes.HANDLE
    _k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _k32.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.POINTER(_FILETIME)] * 4
    _k32.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]

    def _creation_time(handle) -> int | None:
        c, e, k, u = _FILETIME(), _FILETIME(), _FILETIME(), _FILETIME()
        if not _k32.GetProcessTimes(handle, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k), ctypes.byref(u)):
            return None
        return (c.hi << 32) | c.lo

    def _own_creation_time() -> int | None:
        h = _k32.OpenProcess(_PROCESS_QUERY_LIMITED_INFORMATION, False, os.getpid())
        if not h:
            return None
        try:
            return _creation_time(h)
        finally:
            _k32.CloseHandle(h)

    def _terminate_if_same(pid: int, created: int) -> bool:
        h = _k32.OpenProcess(_PROCESS_TERMINATE | _PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not h:
            return False
        try:
            if _creation_time(h) != created:
                return False  # PID reused by another process: leave it alone
            return bool(_k32.TerminateProcess(h, 1))
        finally:
            _k32.CloseHandle(h)


def claim() -> str:
    """Terminate a previous orphan instance (if any) and record this one. Returns a log line."""
    if sys.platform != "win32":
        return "singleton: not on Windows, skipped"
    msg = "singleton: no previous instance"
    try:
        old = json.loads(PIDFILE.read_text(encoding="utf-8"))
        if old.get("pid") != os.getpid() and _terminate_if_same(int(old["pid"]), int(old["created"])):
            msg = f"singleton: terminated previous instance pid {old['pid']}"
    except (OSError, ValueError, KeyError, TypeError):
        pass
    created = _own_creation_time()
    if created is not None:
        PIDFILE.parent.mkdir(parents=True, exist_ok=True)
        PIDFILE.write_text(json.dumps({"pid": os.getpid(), "created": created}), encoding="utf-8")
    return msg
