# coolscan-test

A small command-line test app that runs a **Nikon Coolscan IV ED (LS-40)** directly over USB on **Windows 11** and **modern macOS** (Intel and Apple Silicon). It needs no Nikon software and no kernel driver.

It talks to the scanner through libusb. The command layer is a Python port of the open-source SANE `coolscan3` driver, so it should also work with the LS-50 and LS-5000, but it has only been tested against the LS-40.

> **Status: proof of concept.** It has been tested end to end against the built-in scanner simulator, but **not yet against real hardware**. The steps below show you how to test it on the real scanner, and what to send back if something goes wrong.

---

## 0. Install

You need Python 3.9 or newer.

* **Windows 11:** install Python from python.org and tick **"Add python.exe to PATH"**.
* **macOS:** `brew install python`, or install Python from python.org.

From this folder, run:

```bash
python -m venv .venv
# Windows:  .venv\Scripts\activate
# macOS:    source .venv/bin/activate
pip install -r requirements.txt
```

The `libusb-package` package includes the libusb library for Windows and macOS. On macOS you can also run `brew install libusb` if you prefer to use Homebrew's copy.

To check the install, run against the simulator (no scanner needed):

```bash
python -m coolscan probe --simulate
python -m coolscan scan --simulate -o sim.tif --infrared --proof
```

## 1. Check the hardware

### macOS: check with SANE first

macOS needs no driver, and SANE can confirm that the scanner, cable and libusb all work:

```bash
brew install sane-backends
scanimage -L                      # should list something like: device `coolscan3:usb:libusb:020:004' is a Nikon LS-40 ED film scanner
scanimage -d 'coolscan3:usb:libusb:020:004' -A          # list the options (use your device name)
scanimage -d 'coolscan3:usb:libusb:020:004' --preview=yes --format=png -o sane_preview.png
```

If that works, the hardware is fine. **Quit `scanimage` (and VueScan, if you use it) before running this app**, because only one program can use the scanner at a time.

### Windows 11: install the WinUSB driver (one time)

SANE doesn't run natively on Windows, so the app's own `devices` and `probe` commands are the hardware check there. Windows first needs the generic Microsoft WinUSB driver attached to the scanner:

1. Switch on the scanner and connect it.
2. Download **Zadig** from https://zadig.akeo.ie and run it.
3. Choose **Options → List All Devices**.
4. Pick the scanner. Its USB ID must be **04B0 4000**; the name may show as "LS-40 ED" or "Nikon Scanner".
5. Set the target driver to **WinUSB** and click **Install Driver** (or **Replace Driver**).

This replaces any Nikon Scan or VueScan driver that was attached to the scanner, so those programs won't see it while WinUSB is installed. To undo it: open Device Manager, right-click the scanner, choose **Uninstall device**, tick "Delete the driver software", then unplug the scanner and plug it back in.

## 2. Test plan (run in order)

Add `--trace <file>.log` to any command to record every USB command and response. If anything fails, those logs are what I need to fix it.

| # | Command | What it proves |
|---|---------|----------------|
| 1 | `python -m coolscan devices` | The scanner is visible over USB and libusb works |
| 2 | `python -m coolscan probe --trace probe.log` | The command framing works: the scanner identifies itself and reports its resolution, bit depth, scan area and focus range |
| 3 | Insert a mounted slide (MA-20 adapter), then `python -m coolscan preview -o preview.png --trace preview.log` | A complete low-resolution 8-bit scan |
| 4 | `python -m coolscan scan -o test.tif --dpi 1450 --proof --trace scan.log` | A 16-bit TIFF at half resolution, plus a quick-look PNG |
| 5 | `python -m coolscan scan -o full.tif --infrared --proof --rotate 90` | Autofocus, full 2900 dpi, 16-bit, and the infrared channel (saved as `full_ir.tif`) |
| 6 | `python -m coolscan eject` | Mechanical control |

Optional extras:

* **Colour negatives:** add `--negative`. The scanner inverts the image itself; the orange mask is not removed yet (that's later work).
* **Exposure:** by default the app first runs a quick low-resolution scan to find the brightest part of the frame, then sets the exposure so those highlights sit just below clipping. It keeps the R:G:B balance. After every scan it prints how much of each channel clipped. `--no-meter` turns metering off. The scanner's own auto-exposure is still available with `--ae` or `--aewb`.
* **Focus:** `scan` autofocuses by default; `--no-autofocus` leaves the lens where it is. `preview` doesn't autofocus unless you add `--autofocus`.
* **Manual exposure:** `--exposure R G B`. The defaults are `1200 1200 1000`.
* **Multi-sampling:** `--samples 4`.
* **Strip adapter (SA-21):** `python -m coolscan strip -o roll.tif --negative` finds the pictures on the strip and writes each one whole as `roll_1.tif`, `roll_2.tif`, …, plus `roll_survey.png` showing what it found. The SA-21 scans in fixed windows that don't line up with the pictures, so each picture is scanned from two windows and joined. `--survey-only` just finds the pictures; `--pictures 2,3` scans only those. `scan --frame 2` still scans one raw window.
* **Rotation:** the scanner reads across the film, so a landscape slide comes out on its side. `--rotate 90` turns it upright. Insert slides with the long side of the picture running along the slot. If a slide goes in turned 90°, you'll only see a band across the middle of the picture, with black above and below.

## What to send back

If a step fails, send:

* the console output
* the `--trace` log for that step
* your OS version

If a step works, a sentence on how the image looks also helps: framing, orientation, exposure, sharpness, and how long the scan took.

## Known unknowns (the things real hardware will settle)

* **Strip-adapter frame spacing:** SANE's frame-offset formula was verified only on the LS-30. On the LS-40, frames 2 and later with the SA-21 may land off-centre.
* **Scan speed:** like SANE, the app reads one line per USB request and checks the scanner is ready before each one. That's safe, but probably slower than Nikon Scan. Batching several lines per request is the next optimisation once the basics work.
* **Infrared channel:** on real slides the IR scan shows a faint ghost of the picture as well as the dust. That's normal: film dyes, especially Kodachrome's, absorb a little infrared, so separating dust from the ghost is the job of the cleaning step (step 5), not the scan.
* **Odd-width 8-bit scans with multi-sampling:** this app handles the padding bytes slightly differently from SANE in this one case. It doesn't affect normal use.

## Layout

```
coolscan/transport.py  USB access via pyusb/libusb (device lookup, bulk endpoints, raw trace)
coolscan/protocol.py   Coolscan command layer, ported from SANE coolscan3
coolscan/imaging.py    line decoding (planar → RGB/IR), 16-bit scaling, TIFF/PNG output
coolscan/strip.py      strip adapter: finds the pictures and joins scan windows
coolscan/simulator.py  strict simulated LS-40 used by --simulate and the tests
coolscan/cli.py        the `coolscan` command
tests/                 pytest suite (runs against the simulator)
```

Run the tests with `pip install pytest && python -m pytest`.

## Licence

GPL-2.0-only. The protocol layer is derived from SANE's `coolscan3.c` (© 2007-08 Tower Technologies / Alessandro Zummo, based on `coolscan2.c` by András Major, Ariel Garcia and Giuseppe Sacco), which is licensed under GPL version 2. See `LICENSE`.
