"""Every resolution the web interface offers is one the LS-40 scans at.

The scanner scans at its maximum (2900 dpi on the LS-40) divided by a whole number, and the
engines pick that number by rounding down (pitch = max // dpi). A menu value that isn't
2900 // n is scanned at a different resolution: "967 dpi" used to scan at 1450 dpi.

The apps build their menus from the scanner's own maximum (max // 1..10); the engine tests
check those on every simulated model ("the apps' resolutions ... on every model").
"""
from coolscan.gui import DPIS

LS40_MAX = 2900


def scanned_at(dpi):
    return LS40_MAX // max(1, LS40_MAX // dpi)


def test_web_interface_resolutions_are_real():
    for d in DPIS:
        assert scanned_at(d) == d, f"{d} dpi would scan at {scanned_at(d)} dpi"
