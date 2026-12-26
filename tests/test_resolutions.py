"""Every resolution the apps offer is one the LS-40 scans at.

The scanner scans at its maximum (2900 dpi on the LS-40) divided by a whole number, and the
engines pick that number by rounding down (pitch = max // dpi). A menu value that isn't
2900 // n is scanned at a different resolution: "967 dpi" used to scan at 1450 dpi.
"""
import os
import re

import pytest

from coolscan.gui import DPIS

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LS40_MAX = 2900

# The resolution lists in each app, as source text.
APP_LISTS = {
    "macOS": ("native/app/ScannerModel.swift", r"let dpis = \[([^\]]*)\]"),
    "Windows": ("native/windows/app/ScannerModel.cs", r"Resolutions \{ get; \} = new\[\] \{([^}]*)\}"),
    "Linux": ("native/linux/app/main.cpp", r"const int DPIS\[\] = \{([^}]*)\}"),
}


def scanned_at(dpi):
    return LS40_MAX // max(1, LS40_MAX // dpi)


def app_dpis(path, pattern):
    with open(os.path.join(ROOT, path), encoding="utf-8") as f:
        m = re.search(pattern, f.read())
    assert m, f"resolution list not found in {path}"
    return [int(v) for v in re.findall(r"\d+", m.group(1)) if int(v) > 0]  # 0: the maximum


@pytest.mark.parametrize("app", sorted(APP_LISTS))
def test_app_resolutions_are_real(app):
    path, pattern = APP_LISTS[app]
    for d in app_dpis(path, pattern):
        assert scanned_at(d) == d, f"{app}: {d} dpi would scan at {scanned_at(d)} dpi"


def test_web_interface_resolutions_are_real():
    for d in DPIS:
        assert scanned_at(d) == d, f"{d} dpi would scan at {scanned_at(d)} dpi"
