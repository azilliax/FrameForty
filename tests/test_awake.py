"""Keeping the computer awake during a scan (coolscan.awake)."""
import os
import subprocess
import sys

import pytest

from coolscan import awake


@pytest.mark.skipif(sys.platform != "darwin", reason="caffeinate is macOS only")
def test_keep_awake_holds_an_assertion_and_releases_it():
    with awake.keep_awake("test") as _:
        out = subprocess.run(["pmset", "-g", "assertions"], capture_output=True, text=True).stdout
        assert "caffeinate" in out and "PreventUserIdleSystemSleep" in out
        pids = subprocess.run(["pgrep", "-f", f"caffeinate -i -w {os.getpid()}"], capture_output=True, text=True).stdout
        assert pids.strip()
    pids = subprocess.run(["pgrep", "-f", f"caffeinate -i -w {os.getpid()}"], capture_output=True, text=True).stdout
    assert not pids.strip()


def test_keep_awake_never_stops_the_work(monkeypatch):
    def boom(*a, **k):
        raise OSError("no caffeinate")
    monkeypatch.setattr(awake.subprocess, "Popen", boom)
    ran = []
    with awake.keep_awake("test"):
        ran.append(1)
    assert ran == [1]

