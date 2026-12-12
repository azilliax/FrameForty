"""Adapter detection (INQUIRY VPD page 0x01), checked against bytes from a real LS-40.

Real LS-40, firmware 1.05 (2026-12-11): page 0x01 is "Mount" with the MA-20 slide
mount adapter and "6Strip" with the SA-21 strip adapter, with or without film.
"""

from coolscan.cli import main
from coolscan.protocol import Coolscan
from coolscan.simulator import SimulatedLS40, StripModel

# Real page 0x01 replies (2026-12-11)
REAL_MOUNT = bytes.fromhex("06 01 00 07 06 4d 6f 75 6e 74 00")
REAL_6STRIP = bytes.fromhex("06 01 00 08 07 36 53 74 72 69 70 00")


def make(**kw):
    sim = SimulatedLS40(**kw)
    cs = Coolscan(sim, poll_s=0.0)
    cs.open()
    return sim, cs


def test_simulator_page01_matches_real_bytes():
    assert SimulatedLS40(adapter="Mount")._inquiry_page(0x01) == REAL_MOUNT
    assert SimulatedLS40(adapter="6Strip")._inquiry_page(0x01) == REAL_6STRIP


def test_detects_slide_mount_adapter():
    _, cs = make()
    assert cs.info.adapter == "Mount"
    assert not cs.info.is_strip_adapter
    assert "MA-20" in cs.info.adapter_desc


def test_detects_strip_adapter():
    _, cs = make(n_frames=6, strip=StripModel())
    assert cs.info.adapter == "6Strip"
    assert cs.info.is_strip_adapter
    assert "SA-21" in cs.info.adapter_desc


def test_unknown_or_missing_adapter_is_not_fatal():
    _, cs = make(adapter="Gizmo")
    assert cs.info.adapter == "Gizmo" and not cs.info.is_strip_adapter
    assert "unknown" in cs.info.adapter_desc
    _, cs = make(adapter="")
    assert cs.info.adapter == "" and cs.info.adapter_desc == "none or unknown"


def test_probe_prints_adapter(capsys):
    assert main(["probe", "--simulate", "--sim-strip"]) == 0
    assert "SA-21 strip film adapter" in capsys.readouterr().out


def test_scan_with_strip_adapter_scans_whole_pictures(tmp_path, capsys):
    out = tmp_path / "s.tif"
    assert main(["scan", "--simulate", "--sim-strip", "--dpi", "580", "-o", str(out)]) == 0
    text = capsys.readouterr().out
    assert "SA-21 strip adapter detected" in text
    assert "4 picture(s)" in text
    assert all((tmp_path / f"s_{k}.tif").exists() for k in (1, 2, 3, 4))
    assert not out.exists()


def test_scan_with_frame_scans_one_raw_window(tmp_path, capsys):
    out = tmp_path / "w.tif"
    assert main(["scan", "--simulate", "--sim-strip", "--dpi", "580", "--frame", "2", "-o", str(out)]) == 0
    assert "strip adapter detected" not in capsys.readouterr().out
    assert out.exists()


def test_scan_ae_with_strip_adapter_is_refused(tmp_path):
    assert main(["scan", "--simulate", "--sim-strip", "--ae", "-o", str(tmp_path / "x.tif")]) == 2


def test_strip_with_slide_adapter_is_refused(tmp_path):
    assert main(["strip", "--simulate", "-o", str(tmp_path / "x.tif")]) == 2
    assert not (tmp_path / "x_survey.png").exists()


def test_no_film_in_strip_adapter_explains_auto_eject(tmp_path, capsys, caplog):
    """Real SA-21 (2026-12-11): the strip was ejected by itself after sitting idle, and
    the next scan found 02-3A-00-01. The message should say so."""
    import pytest
    from coolscan.protocol import NoFilmError, ScanSettings
    _, cs = make(n_frames=6, strip=StripModel(), film=False)
    with pytest.raises(NoFilmError, match="ejects the strip by itself"):
        cs.start(ScanSettings())
    _, cs = make(film=False)
    with pytest.raises(NoFilmError, match="no film or adapter"):
        cs.start(ScanSettings())


def test_frame_offset_option(capsys):
    assert main(["probe", "--simulate", "--sim-strip", "--frame-offset", "4332"]) == 0
    assert "frame offset 4332" in capsys.readouterr().out
