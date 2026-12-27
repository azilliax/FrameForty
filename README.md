# FrameForty

Software to run the **Nikon Coolscan IV ED (LS-40)** film scanner on current computers, with no Nikon software. It should also work with the **Coolscan V ED (LS-50)** and **Super Coolscan 5000 ED (LS-5000)**, but those haven't been tested yet (see [Scanners](#scanners)). The app talks to the scanner over USB itself: on macOS it needs no driver at all, on Windows it uses WinUSB, which is part of Windows, and on Linux the kernel's own USB interface.

- **Slides** (MA-20 slide mount adapter; MA-21 on the LS-50 and LS-5000) and **film strips** (SA-21 strip adapter: every picture scanned whole, even where it lies across two of the scanner's windows).
- **Infrared dust removal** for slides and colour negatives; dust and scratch removal from the picture itself for black-and-white film, which blocks infrared.
- **Colour and fade correction** for slides; **colour and black-and-white negative conversion**, with automatic detection of the film type.
- Up to the scanner's full resolution (2900 dpi on the LS-40), 16 bits per channel. Each scan is saved as one finished picture (`NAME.tif`, sRGB); **Scanner › Also Keep Raw Scans** keeps the raw scan too, so it can be processed again later.

## Status

| | Runs on | Tried with the real scanner |
|---|---|---|
| **FrameForty for macOS** (SwiftUI) | macOS 13 or newer, **Apple Silicon** | Slides, colour and black-and-white negative strips |
| **FrameForty for Windows** (WPF) | Windows 10 (1903 or newer) and 11, x64 | Slides (MA-20); the strip adapter not yet |
| **FrameForty for Linux** (GTK 4) | GTK 4.10 or newer, x86-64 | Not yet: only the simulated scanner |
| **`coolscan` Python tools** | macOS, Windows | Everything above (the original version) |

The apps share one C++ engine and do the same scanning and processing; they're 5–7 times faster at processing than the Python tools.

- Used with one LS-40 (firmware 1.05); see [Scanners](#scanners) for the other models.
- The macOS app isn't built for Intel Macs yet: the Intel build compiles but hasn't been run.
- Neither app is signed with a developer certificate, so macOS and Windows warn the first time (see below).

### Scanners

| Scanner | Connection | Status |
|---|---|---|
| **Coolscan IV ED (LS-40)** | USB (`04b0:4000`) | Supported, used with a real one |
| **Coolscan V ED (LS-50)** | USB (`04b0:4001`) | Should work, **not tested** |
| **Super Coolscan 5000 ED (LS-5000)** | USB (`04b0:4002`) | Should work, **not tested** |
| Super Coolscan 4000 ED, 8000 ED, 9000 ED | FireWire | Not supported |

The LS-50 and LS-5000 use the same scanner commands as the LS-40 (the command layer is ported from SANE's `coolscan3` driver, which supports them), and FrameForty reads each scanner's resolution, bit depth and frame size from the scanner itself, so the apps' Resolution menu and Device Status follow whichever is connected. What to expect on them, until someone has tried one:

- **Slides** in the MA-21 slide mount adapter should work, up to 4000 dpi, with dust removal and colour correction. Batch scanning should too.
- **Film strips** (SA-21) may not come out right: the strip handling uses distances measured on the LS-40.
- **Their extra features aren't supported yet**: multi-sampling, the SF-210 slide feeder and the SA-30 roll film adapter.
- The colour and negative processing was tuned on LS-40 scans; it should work on the others, but may need adjusting.

To try the apps or the command line without one, the simulator can be an LS-50 or LS-5000 with slides: `--sim-model LS-50` on the command line, or `COOLSCAN_SIM_MODEL=LS-50` in the environment for the apps' simulated scanner. The FireWire models would need a whole new transport (and the 8000 and 9000 take 120 film), so they're out of reach for now.

---

## Installing FrameForty

Download the latest version from this project's **Releases** page.

### macOS

1. Open `FrameForty-VERSION.dmg` and drag **FrameForty** onto **Applications**.
2. The first time, macOS says it can't check the app for malicious software. Click **Done**, then go to **System Settings › Privacy & Security**, scroll down and click **Open Anyway** next to FrameForty. This is needed only once.

No driver is needed: connect the scanner and open the app.

### Windows

1. Run `FrameForty-VERSION.msi`. If Windows SmartScreen says it protected your PC, click **More info › Run anyway**. The installer puts FrameForty in Program Files for all users, with a Start menu shortcut and, if you leave the box ticked, one on the desktop. It needs nothing else: .NET Framework 4.8 is part of Windows 10 (1903 or newer) and 11.
2. **The scanner's driver, once:** connect the scanner, switch it on and open FrameForty. It finds the scanner and says it needs its driver: click **Install Driver…** in Device Status and say **Yes** at the administrator prompt. This attaches **WinUSB**, Windows' own generic USB driver; nothing is downloaded. **Scanner › Remove Scanner Driver…** takes it off again, for example before using other scanning software.

   To do it by hand instead, in Device Manager: under **Other devices**, right-click **LS-40 ED** › **Update driver** › **Browse my computer for drivers** › **Let me pick from a list of available drivers on my computer** › **Universal Serial Bus devices** › **WinUsb Device**.

To uninstall, use **Settings › Apps**. The scanner's driver stays attached; remove it from the app first if you want it gone too.

### Linux

Install the package you built (see below): `sudo apt install ./frameforty_VERSION_amd64.deb`. It needs only GTK 4, and it installs a udev rule that lets you use the scanner without administrator rights. If the scanner was already connected, unplug it and plug it back in.

### Using it

1. Connect the scanner and switch it on (it takes about 30 seconds to get ready).
2. Open FrameForty: it finds the scanner by itself and shows it under **Device Status**. If the scanner was off, switch it on and press **Check**.
3. Insert a slide or a strip, choose the settings and press **Preview** or **Scan**. With the strip adapter, Preview shows the whole strip with its pictures found, and Scan scans every picture (`NAME_1.tif`, `NAME_2.tif` …). Load strips emulsion side up (the dull side), the end with picture 1 first.

Scans are saved in **Pictures › FrameForty** unless you choose another folder; previews are only shown, not saved there. **Help** explains the settings, the files and strip loading. **Scanner › Use Simulated Scanner** runs the app without a scanner.

Only one program can use the scanner at a time. If a scan is interrupted (by unplugging the scanner, for example), switch the scanner off and on before the next one.

---

## Building from source

The apps are built from `native/`: the engine in `native/engine/`, the macOS app in `native/app/`, the Windows app in `native/windows/`, the Linux app in `native/linux/`.

### macOS

You need only Apple's Command Line Tools (no Xcode, Homebrew or other downloads). If you don't have them: `xcode-select --install`.

```bash
make -C native          # native/build/FrameForty.app and the coolscan-native command
make -C native test     # engine tests
make -C native dist     # the app in a disk image: native/build/dist/FrameForty-VERSION.dmg
make -C native release  # everything: app, CLI, engine tests, then the disk image
```

The app is signed ad hoc, for running on the Mac that built it; elsewhere it needs **Open Anyway** once, as above. The version comes from `native/app/Info.plist`. `make -C native dist ARCHS="arm64 x86_64"` builds a universal app, but the Intel half hasn't been tried.

### Windows

You need Microsoft's free **Visual Studio Build Tools 2022** (visualstudio.microsoft.com › Downloads › Tools for Visual Studio › Build Tools) with the workloads **Desktop development with C++** and **.NET desktop build tools**. Then, from a Command Prompt in this folder:

```bat
native\windows\build.cmd             :: engine DLL, coolscan-native.exe, engine tests and the app
native\windows\build.cmd test        :: the same, then run the engine tests
native\windows\build.cmd installer   :: the same, then the MSI
native\windows\build.cmd release     :: everything: build, engine tests, then the MSI
```

The app ends up in `native\build\windows\FrameForty\` (FrameForty.exe and frameforty-engine.dll) and the installer in `native\build\windows\installer\FrameForty-VERSION.msi`. The C++ runtime is linked in, so nothing else needs installing on the user's PC. The MSI is made with WiX 5, which the build fetches by itself. The version comes from `native/windows/app/AssemblyInfo.cs` (keep it the same as the Mac's).

### Linux

You need a C++ compiler, make and GTK 4's development files. On Debian and Ubuntu:

```bash
sudo apt install build-essential pkg-config libgtk-4-dev
make -C native          # native/build/frameforty and the coolscan-native command
make -C native test     # engine tests, and the USB code against a simulated scanner
make -C native deb      # the package: native/build/dist/frameforty_VERSION_ARCH.deb
```

`make -C native cli` builds only the command-line tool, without GTK. A package runs on the distribution release it was built on and newer ones. The version comes from `native/app/Info.plist`, as on the Mac.

### Command line

The builds also make `coolscan-native` (devices, probe, preview, scan, strip, process, eject, load, reset; on Windows also `driver status|install|remove`), with the same options as the Python `coolscan` command below.

---

## `coolscan` tools (Python)

The original version: command-line tools and a local web interface. They're slower than the apps but share their file formats and options, and the test suite compares the two engines.

### Install

You need Python 3.9 or newer (on Windows from python.org, with **"Add python.exe to PATH"** ticked; on macOS Apple's `/usr/bin/python3` works). From this folder:

```bash
python -m venv .venv
# Windows:  .venv\Scripts\activate
# macOS:    source .venv/bin/activate
pip install -r requirements.txt
```

The `libusb-package` package includes the libusb library, so nothing else is needed on macOS. On Windows the scanner needs WinUSB attached, as for the app (the app's **Install Driver…**, the Device Manager steps above, or Zadig).

To check the install against the simulator (no scanner needed):

```bash
python -m coolscan probe --simulate
python -m coolscan scan --simulate -o sim.tif --infrared --proof
```

### Use

```bash
python -m coolscan devices                      # is the scanner there?
python -m coolscan probe                        # scanner, firmware, adapter, film
python -m coolscan preview -o preview.png
python -m coolscan scan -o slide.tif --dust --color
python -m coolscan strip -o strip.tif           # every picture on an SA-21 strip
python -m coolscan process slide.tif            # redo dust removal / colour on a saved raw scan
python -m coolscan gui                          # the same in a local web page
```

`python -m coolscan COMMAND --help` lists the options. The command-line tools always keep the raw scan (`NAME.tif`) beside the finished picture (`NAME_final.tif`).

---

## Layout

```
native/engine/         C++ engine: USB (IOKit / WinUSB / usbfs), protocol, simulator, scanning, strips,
                       processing; capi.h is the C interface the apps use
native/app/            the macOS app (SwiftUI); Resources/ holds the About and Help texts
native/windows/app/    the Windows app (WPF, C#, .NET Framework 4.8)
native/windows/installer/   the MSI (WiX)
native/windows/build.cmd    the Windows build
native/linux/app/      the Linux app (GTK 4, C++); beside it the udev rule, icons and .deb packaging
native/cli/            the coolscan-native command
native/tests/          engine tests
coolscan/              the Python tools: protocol.py (command layer), strip.py, dust.py, color.py,
                       negative.py, marks.py, simulator.py (simulated LS-40), cli.py, gui.py
tests/                 pytest suite (simulator), including native-against-Python comparisons
tools/reference.py     checks processing against a set of real scans (kept outside the repository)
CLAUDE.md              detailed development notes, including what was learned from the real hardware
```

Run the Python tests with `pip install pytest && python -m pytest` (the native comparisons run when the native build exists).

### CI

`.gitlab-ci.yml` builds and tests on every push, on three self-hosted GitLab runners shared with another project: `macos` (Apple Silicon, shell executor), `windows` (Windows 11, PowerShell shell executor) and `linux` (Docker executor; the jobs run in `ubuntu:24.04`). Each job builds the engine, CLI and app, runs the engine tests and then the pytest suite. The Windows runner needs the same Build Tools workloads as above, plus Python 3.9 or newer.

To release, set the version in `native/app/Info.plist` and `native/windows/app/AssemblyInfo.cs`, commit, and push a tag `vVERSION` (`git tag -a v0.6.0 -m "notes" && git push origin v0.6.0`). After the tests pass, CI builds `FrameForty-VERSION.dmg`, `FrameForty-VERSION.msi` and `frameforty_VERSION_amd64.deb`, stores them in the project's package registry and creates the release on the **Releases** page, with the tag's message as its notes. A tag that doesn't match the version in both files fails before anything is built. A suffix such as `v0.6.0-rc1` is allowed for test releases.

## Licence

GPL-2.0-only. The protocol layer is derived from SANE's `coolscan3.c` (© 2007-08 Tower Technologies / Alessandro Zummo, based on `coolscan2.c` by András Major, Ariel Garcia and Giuseppe Sacco), which is licensed under GPL version 2. See `LICENSE`.

Nikon, Coolscan and the adapter names are trademarks of Nikon Corporation. FrameForty is not made or endorsed by Nikon; the names are used only to say which scanner it works with.
