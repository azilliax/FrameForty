# FrameForty

Software to run the **Nikon Coolscan IV ED (LS-40)** film scanner on current computers, with no Nikon software and no kernel driver. The app talks to the scanner over USB itself.

- **Slides** (MA-20 slide mount adapter) and **film strips** (SA-21 strip adapter: every picture scanned whole, even where it lies across two of the scanner's windows).
- **Infrared dust removal** for slides and colour negatives; dust and scratch removal from the picture itself for black-and-white film, which blocks infrared.
- **Colour and fade correction** for slides; **colour and black-and-white negative conversion**, with automatic detection of the film type.
- Up to 2900 dpi, 16 bits per channel. The app saves the finished picture (`NAME.tif`, sRGB); **Scanner › Also Keep Raw Scans** keeps the raw scan too (`NAME.tif` raw, `NAME_final.tif` finished), so it can be processed again later. The command-line tools always keep the raw scan.

It has been used with a real LS-40 (firmware 1.05) on macOS on Apple Silicon: slides, strips of colour negatives and a strip of black-and-white negatives. The command layer is ported from SANE's `coolscan3` driver, so the LS-50 and LS-5000 may work too, but they haven't been tried.

There are two parts:

| | What | Runs on |
|---|---|---|
| **FrameForty app** (`native/`) | A native macOS app (SwiftUI) on a C++ engine | macOS 13 or newer (Apple Silicon; the disk image also runs on Intel) |
| **`coolscan` tools** (`coolscan/`) | The original Python command-line tools, plus a local web interface | macOS, Windows 11 |

Both do the same scanning and processing; the app is 5–7 times faster at processing. A native Windows version is planned.

---

## FrameForty (macOS app)

### Build

You need only Apple's Command Line Tools (no Xcode, Homebrew or other downloads). If you don't have them: `xcode-select --install`.

```bash
make -C native          # builds native/build/FrameForty.app and the coolscan-native command
make -C native test     # engine tests
make -C native dist     # universal app (Apple Silicon + Intel) in native/build/dist/FrameForty-VERSION.dmg
```

`native/build/FrameForty.app` is a single, self-contained app: drag it into Applications. It's signed for the Mac it was built on only; on another Mac, allow it once in System Settings › Privacy & Security.

### Use

1. Connect the scanner and switch it on (it takes about 30 seconds to get ready).
2. Open FrameForty: it finds the scanner by itself and shows it under **Device Status**.
3. Insert a slide or a strip, choose the settings and press **Preview** or **Scan**. With the strip adapter, Preview shows the whole strip with its pictures found, and Scan scans every picture (`NAME_1.tif`, `NAME_2.tif` …).

Scans are saved in `~/Pictures/FrameForty` unless you choose another folder. **Help › FrameForty Help** explains the settings, the files and strip loading (emulsion side up, picture 1 end first). **Scanner › Use Simulated Scanner** runs the app without a scanner.

The same engine has a command-line tool, `native/build/coolscan-native` (devices, probe, preview, scan, strip, process, eject, load, reset), with the same options as the Python `coolscan` command.

---

## `coolscan` tools (Python; macOS and Windows)

### Install

You need Python 3.9 or newer.

* **Windows 11:** install Python from python.org and tick **"Add python.exe to PATH"**.
* **macOS:** use Apple's `/usr/bin/python3` or Python from python.org.

From this folder, run:

```bash
python -m venv .venv
# Windows:  .venv\Scripts\activate
# macOS:    source .venv/bin/activate
pip install -r requirements.txt
```

The `libusb-package` package includes the libusb library for Windows and macOS.

To check the install, run against the simulator (no scanner needed):

```bash
python -m coolscan probe --simulate
python -m coolscan scan --simulate -o sim.tif --infrared --proof
```

### Windows 11: install the WinUSB driver (one time)

Windows first needs the generic Microsoft WinUSB driver attached to the scanner:

1. Switch on the scanner and connect it.
2. Download **Zadig** from https://zadig.akeo.ie and run it.
3. Choose **Options → List All Devices**.
4. Pick the scanner. Its USB ID must be **04B0 4000**; the name may show as "LS-40 ED" or "Nikon Scanner".
5. Set the target driver to **WinUSB** and click **Install Driver** (or **Replace Driver**).

This replaces any Nikon Scan or VueScan driver that was attached to the scanner, so those programs won't see it while WinUSB is installed. To undo it: open Device Manager, right-click the scanner, choose **Uninstall device**, tick "Delete the driver software", then unplug the scanner and plug it back in.

### Use

```bash
python -m coolscan devices                      # is the scanner there?
python -m coolscan probe                        # scanner, firmware, adapter, film
python -m coolscan preview -o preview.png
python -m coolscan scan -o slide.tif --dust --color
python -m coolscan strip -o strip.tif           # every picture on an SA-21 strip
python -m coolscan process slide.tif            # redo dust removal / colour on a saved scan
python -m coolscan gui                          # the same in a local web page
```

`python -m coolscan COMMAND --help` lists the options. Only one program can use the scanner at a time, so quit any other scanning software first. If a scan is interrupted, switch the scanner off and on before the next one.

---

## Layout

```
native/engine/         C++ engine: USB (IOKit), protocol, simulator, scanning, strips, processing
native/app/            the FrameForty app (SwiftUI); Resources/ holds the About and Help texts
native/cli/            the coolscan-native command
native/tests/          engine tests
coolscan/              the Python tools: protocol.py (command layer), strip.py, dust.py, color.py,
                       negative.py, marks.py, simulator.py (simulated LS-40), cli.py, gui.py
tests/                 pytest suite (simulator), including native-against-Python comparisons
tools/reference.py     checks processing against a set of real scans (kept outside the repository)
CLAUDE.md              detailed development notes, including what was learned from the real hardware
```

Run the Python tests with `pip install pytest && python -m pytest` (the native comparisons run when `native/build` exists).

## Licence

GPL-2.0-only. The protocol layer is derived from SANE's `coolscan3.c` (© 2007-08 Tower Technologies / Alessandro Zummo, based on `coolscan2.c` by András Major, Ariel Garcia and Giuseppe Sacco), which is licensed under GPL version 2. See `LICENSE`.

Nikon, Coolscan and the adapter names are trademarks of Nikon Corporation. FrameForty is not made or endorsed by Nikon; the names are used only to say which scanner it works with.
