"""Keep the computer from idle-sleeping during a scan.

Real (2026-12-12): macOS idle-slept for 27 minutes in the middle of a strip scan. The
scan resumed and finished, but the SA-21 ejects a strip left idle for some minutes, and
a sleep mid-transfer could leave the scanner hung. The display may still sleep.

macOS: `caffeinate -i -w <our pid>` (the assertion ends with this process, even if it is
killed). Windows: SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED). Elsewhere,
or if that fails, nothing happens.
"""
from __future__ import annotations

import contextlib
import logging
import os
import shutil
import subprocess
import sys

log = logging.getLogger("coolscan.awake")

# SetThreadExecutionState flags (Windows)
ES_CONTINUOUS = 0x80000000
ES_SYSTEM_REQUIRED = 0x00000001


@contextlib.contextmanager
def keep_awake(reason: str = "scanning"):
    """Context manager: no idle sleep while the block runs; `reason` is only for the log."""
    proc = None
    windows = False
    try:
        if sys.platform == "darwin" and shutil.which("caffeinate"):
            proc = subprocess.Popen(["caffeinate", "-i", "-w", str(os.getpid())],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            log.debug("keeping the Mac awake while %s (caffeinate pid %d)", reason, proc.pid)
        elif sys.platform == "win32":
            import ctypes
            windows = bool(ctypes.windll.kernel32.SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED))
            log.debug("keeping Windows awake while %s: %s", reason, windows)
    except Exception as e:  # never let this stop a scan
        log.debug("couldn't keep the computer awake: %s", e)
    try:
        yield
    finally:
        if proc is not None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
        if windows:
            import ctypes
            ctypes.windll.kernel32.SetThreadExecutionState(ES_CONTINUOUS)
