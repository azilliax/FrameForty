"""Protocol and decoding tests against the simulated LS-40 (no hardware needed)."""

import numpy as np
import pytest

from coolscan.imaging import decode_line
from coolscan.metering import looks_empty
from coolscan.protocol import Coolscan, NoFilmError, ScanSettings
from coolscan.simulator import SimulatedLS40, SimulatorError


def make(**kw):
    sim = SimulatedLS40(**kw)
    cs = Coolscan(sim, poll_s=0.0)
    cs.open()
    return sim, cs


def scan_all(cs, s):
    g = cs.start(s)
    rows = [decode_line(cs.read_line(g, s), g, s.samples_per_scan) for _ in range(g.height)]
    cs.finish()
    return np.stack(rows), g


def test_identify():
    sim, cs = make()
    assert cs.info.model == "LS40"
    assert cs.info.maxbits == 12
    assert cs.info.resx_max == 2900
    assert sim.reserved
    cs.close()
    assert not sim.reserved


def test_16bit_values_are_shifted_to_full_range():
    sim, cs = make()
    s = ScanSettings(depth=12, resolution=725)
    img, g = scan_all(cs, s)
    assert img.dtype == np.uint16
    assert g.shift_bits == 4
    assert img.shape == (g.height, g.width, 3)
    # every value must be a 12-bit value shifted left by 4
    assert np.all(img % 16 == 0)
    assert img.max() > 60000


def test_8bit_odd_width_padding():
    sim, cs = make()
    # choose a window that yields an odd pixel width at 8 bits
    s = ScanSettings(preview=False, depth=8, resolution=2900, xmin=0, xmax=100, ymin=0, ymax=9)
    img, g = scan_all(cs, s)
    assert g.width == 101 and g.odd_padding == 1
    # compare against what the simulator generated for the first line
    x = np.arange(g.width)
    expected_r = np.clip(np.round((0.5 + 0.45 * np.sin(2 * np.pi * (x / g.width))) * 255), 0, 255)
    assert np.array_equal(img[0, :, 0], expected_r.astype(np.uint8))


def test_infrared_channel():
    sim, cs = make()
    s = ScanSettings(depth=12, resolution=290, infrared=True)
    img, g = scan_all(cs, s)
    assert img.shape[2] == 4
    assert sim.windows[9]["exposure"] == 0
    ir = img[:, :, 3]
    assert ir.min() < ir.max() * 0.3  # dust spots present


def test_preview_never_reads_infrared():
    sim, cs = make()
    s = ScanSettings(preview=True, infrared=True)
    img, g = scan_all(cs, s)
    assert g.n_colors == 3 and img.dtype == np.uint8


def test_multisample_average():
    sim, cs = make()
    s = ScanSettings(depth=12, resolution=1450, samples_per_scan=4)
    img, g = scan_all(cs, s)
    assert sim.windows[1]["samples"] == 4
    assert np.all(img % 16 == 0)


def test_negative_flag_and_autoexposure():
    sim, cs = make()
    s = ScanSettings(preview=True, negative=True, aewb=True)
    img, g = scan_all(cs, s)
    assert sim.windows[1]["positive"] == 0
    assert g.exposure[3] == 131000


def test_autofocus_updates_focus():
    sim, cs = make()
    s = ScanSettings(preview=True, autofocus=True)
    scan_all(cs, s)
    assert cs.focus == 731


def test_strip_adapter_frame_offset():
    sim, cs = make(n_frames=6)
    s = ScanSettings(preview=True, frame=3)
    g = cs.geometry(s)
    assert g.yoffset == 2 * cs.info.frame_offset


def test_no_film():
    sim, cs = make(film=False)
    with pytest.raises(NoFilmError):
        cs.start(ScanSettings(preview=True))


def test_cancel_mid_scan():
    sim, cs = make()
    s = ScanSettings(preview=True)
    g = cs.start(s)
    cs.read_line(g, s)
    cs.cancel()
    assert sim.scan is None
    cs.close()


def test_simulator_rejects_bad_framing():
    sim = SimulatedLS40()
    sim.write(bytes(6))
    with pytest.raises(SimulatorError):
        sim.write(b"\x00")  # should have been the 0xd0 phase check


def test_get_window_not_sent_for_infrared():
    """Regression: the LS-40 rejects 0x25 for colour 9 (sense 05-24)."""
    sim, cs = make()
    s = ScanSettings(depth=12, resolution=290, infrared=True, autofocus=True, aewb=True)
    scan_all(cs, s)
    sent = [d for kind, d in sim.log if kind == "out" and len(d) == 10 and d[0] == 0x25]
    assert sent and all(d[5] in (1, 2, 3) for d in sent)


def test_focus_is_kept_when_not_autofocusing():
    """Regression: without autofocus the scan used to send focus position 0."""
    sim, cs = make()
    sim.focus = 160
    scan_all(cs, ScanSettings(depth=12, resolution=290))
    assert sim.focus == 160


def test_metering_removes_clipping():
    from coolscan.metering import clipped_fraction, meter_exposure

    sim, cs = make(brightness=1.6)
    s = ScanSettings(depth=12, resolution=725)
    img, g = scan_all(cs, s)
    assert max(clipped_fraction(img, 65535)) > 0.05  # default exposure clips

    s2 = ScanSettings(depth=12, resolution=725)
    s2.exposure_rgb = meter_exposure(cs, s2)
    img2, g2 = scan_all(cs, s2)
    assert max(clipped_fraction(img2, 65535)) == 0.0
    assert img2.max() > 0.8 * 65535  # but still uses most of the range
    r, gr, b = s2.exposure_rgb
    assert abs(r / b - 1.2) < 1e-6  # lamp balance kept


# Real LS-40 + SA-21 (2026-12-09) with a 4-frame strip: the probe reported 6 frames
# right after loading and 4 after scanning along the strip. A slot past the end
# either reported 02-3A-00-04 once after SCAN, then "ready", with READ failing
# 05-2C-00, or scanned normally and returned an all-black image.

def test_frame_past_end_of_strip_raises_no_film():
    sim, cs = make(n_frames=6, film_frames=4)
    s = ScanSettings(preview=True, preview_resolution=290, frame=5)
    g = cs.start(s)
    with pytest.raises(NoFilmError, match="frame 5"):
        cs.read_line(g, s)
    cs.close()


def test_frame_past_end_of_strip_can_scan_black():
    sim, cs = make(n_frames=6, film_frames=4, past_end="black")
    s = ScanSettings(preview=True, preview_resolution=290, frame=5)
    img, g = scan_all(cs, s)
    assert img.shape[0] == g.height
    assert img.max() == 0
    assert looks_empty(img, 65535 if img.dtype == np.uint16 else 255)
    cs.close()


def test_last_frame_of_strip_scans_normally():
    sim, cs = make(n_frames=6, film_frames=4)
    s = ScanSettings(preview=True, preview_resolution=290, frame=4)
    img, g = scan_all(cs, s)
    assert img.shape[0] == g.height
    assert not looks_empty(img, 65535 if img.dtype == np.uint16 else 255)
    cs.close()


def test_cli_warns_on_black_frame(caplog):
    import argparse
    from coolscan.cli import run_scan
    sim, cs = make(n_frames=6, film_frames=4, past_end="black")
    s = ScanSettings(preview=True, preview_resolution=290, frame=6)
    args = argparse.Namespace(depth="16", meter=False, exposure=None)
    with caplog.at_level("WARNING"):
        run_scan(cs, s, args)
    assert "Frame 6 is all black" in caplog.text
    cs.close()


def test_frame_shift_moves_window_along_strip():
    sim, cs = make(n_frames=6)
    base = cs.geometry(ScanSettings(frame=2))
    shifted = cs.geometry(ScanSettings(frame=2, subframe_mm=5.0))
    assert shifted.yoffset - base.yoffset == int(5.0 / cs.info.unit_mm)
    assert sim.windows == {}  # geometry() alone sends nothing
    cs.close()


def test_eject_accepts_no_film_afterwards():
    """Regression: after eject the SA-21 reports 02-3A-00-01 ("no film"); eject
    used to wait for READY and time out (real LS-40, 2026-12-09)."""
    sim, cs = make(n_frames=6)
    cs.ready_timeout_s = 2
    cs.eject()  # sees 02-04-01, then 06-28-00 once, then 02-3A-00-01
    assert sim.film is False
    assert cs.sense == (2, 0x3A, 0, 1)
    assert not cs.film_present()
    cs.close()


def test_reset_without_film_does_not_time_out():
    sim, cs = make(film=False)
    cs.ready_timeout_s = 2
    cs.reset()
    cs.close()


def test_cli_eject(capsys):
    from coolscan.cli import main
    assert main(["eject", "--simulate"]) == 0
    assert "eject: done" in capsys.readouterr().out


def test_negative_frame_shift_keeps_set_boundary_valid():
    """Regression: --frame 3 --frame-shift -1 made frame 1's SET BOUNDARY start
    negative, which the real LS-40 rejects (05-26-00, 2026-12-10)."""
    sim, cs = make(n_frames=6)
    s = ScanSettings(preview=True, preview_resolution=290, frame=3, subframe_mm=-1.0)
    img, g = scan_all(cs, s)
    assert g.yoffset == 2 * cs.info.frame_offset - int(1.0 / cs.info.unit_mm)
    cs.close()


# ---------------------------------------------------------------- batched reads
# NikonScan reads many lines per READ and the firmware sends exactly the bytes
# asked for (Nikon-Coolscan-RE, driver-guide/scan-data-transfer.md). The
# simulator refuses a READ that is not whole lines or runs past the image end.

def scan_batched(cs, s):
    g = cs.start(s)
    rows = [decode_line(raw, g, s.samples_per_scan) for raw in cs.iter_lines(g, s)]
    cs.finish()
    return np.stack(rows), g


@pytest.mark.parametrize("settings", [
    ScanSettings(preview=True),
    ScanSettings(depth=12, resolution=725, infrared=True),
    ScanSettings(depth=8, resolution=1450 // 3),  # odd width: pad byte per plane
])
def test_batched_reads_match_one_line_per_read(settings):
    sim1, cs1 = make()
    cs1.read_chunk_bytes = 0
    img1, g1 = scan_batched(cs1, settings)
    assert sim1.reads == g1.height

    sim2, cs2 = make()
    cs2.read_chunk_bytes = 7 * g1.line_bytes_in  # 7 lines per READ; the last READ is shorter
    img2, g2 = scan_batched(cs2, settings)
    assert cs2.lines_per_read(g2, settings) == 7
    assert sim2.reads == -(-g2.height // 7)
    assert np.array_equal(img1, img2)


def test_default_read_size_batches_lines():
    sim, cs = make()
    s = ScanSettings(depth=12, resolution=725)
    img, g = scan_batched(cs, s)
    per = cs.lines_per_read(g, s)
    assert per > 1 and per * g.line_bytes_in <= 256 * 1024
    assert sim.reads == -(-g.height // per)


def test_image_data_split_into_bursts_is_reassembled():
    # The firmware's DMA bursts are 4094 bytes, not a whole number of 64-byte
    # packets, so one USB read can end early; the host must keep reading.
    _, cs1 = make()
    s = ScanSettings(depth=12, resolution=725)
    img1, _ = scan_batched(cs1, s)
    sim2, cs2 = make(burst=4094)
    img2, _ = scan_batched(cs2, s)
    assert np.array_equal(img1, img2)


def test_no_reads_past_the_last_line():
    sim, cs = make()
    s = ScanSettings(preview=True)
    img, g = scan_batched(cs, s)
    assert img.shape[0] == g.height
    with pytest.raises(Exception, match="already been read"):
        cs.read_lines(g, s, 1)


def test_frame_past_end_of_strip_raises_no_film_batched():
    sim, cs = make(n_frames=6, film_frames=4)
    s = ScanSettings(preview=True, preview_resolution=290, frame=5)
    g = cs.start(s)
    with pytest.raises(NoFilmError, match="frame 5"):
        next(cs.iter_lines(g, s))
