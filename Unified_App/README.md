# EspoTek Labrador

Free, open-source app for the [EspoTek Labrador](https://espotek.com/labrador)
USB board — turns your computer, Raspberry Pi or Android phone into an
oscilloscope, signal generator, power supply, logic analyser, multimeter and
data logger.

Built from a single C++ codebase (SDL3, Dear ImGui, ImPlot and the merged
`librador` library) with three layouts:

- **Desktop** (Windows / macOS / Linux) — menu-bar layout with a single side panel
- **Mobile** (Android) — touch tile layout, shipped as an APK
- **Compact** — 800×480-class LCDs (Raspberry Pi 3 and newer)

## Building

All desktop builds use CMake presets (see `CMakePresets.json`); the top-level
`Makefile` is a thin convenience wrapper. Dependencies (SDL3, ImGui, ImPlot,
librador, fonts) are vendored under `deps/` — the only system requirements are
a C++17 toolchain, CMake ≥ 3.22, Ninja, pkg-config and libusb-1.0 (except on
Windows, see below).

### macOS

```sh
brew install cmake ninja pkg-config libusb
make macos            # = cmake --preset macos && cmake --build --preset macos
./build/macos/labrador
```

### Linux

```sh
sudo apt install build-essential cmake ninja-build pkg-config libusb-1.0-0-dev \
    libgl1-mesa-dev libx11-dev libxext-dev libxrandr-dev libxcursor-dev \
    libxfixes-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev \
    libegl1-mesa-dev libdecor-0-dev libpipewire-0.3-dev libdbus-1-dev
make linux
./build/linux/labrador
```

(The X11/Wayland dev packages are for the vendored SDL3 build.)

### Raspberry Pi (Pi 3 and newer)

```sh
make pi               # GLES 2.0 renderer (LABRADOR_GLES2=ON)
./build/pi/labrador
```

### Windows

From a shell with a C++ toolchain (MSVC “x64 Native Tools” or MSYS2 MinGW64)
plus CMake and Ninja (e.g. `pacman -S mingw-w64-x86_64-{toolchain,cmake,ninja,pkgconf}`):

```sh
make windows
build\windows\labrador.exe
```

libusb is not needed from the system on Windows: a copy of libusb 1.0.30
lives in `deps/libusb` with a fix for the libusb-win32 bootloader driver
already applied (provenance, patch and update procedure in
`deps/libusb/README.md`), and `cmake/BundledLibusb.cmake` builds it into the
exe. Without that fix in-app firmware updates fail part-way.

### Android

Requires the Android SDK + NDK (the Gradle project drives the same CMake tree):

```sh
make android          # = cd android && ./gradlew assembleDebug
```

APK lands in `android/app/build/outputs/apk/debug/`.

## Running

- `./labrador` — the layout auto-selects by platform/resolution; override with
  the View ▸ Layout menu or `LABRADOR_LAYOUT=desktop|mobile|compact`.
- `./labrador --smoke` — render 60 frames and exit (CI smoke test). Add
  `LABRADOR_FRAME_DUMP=<path.ppm>` to dump the final frame for visual review.
- `./labrador --auto-qa <out_dir>` — run the full QA (hardware loopback
  tests, firmware round trip, screenshot tour) and write a report; see below.
- `LABRADOR_SG1` / `LABRADOR_SG2=WAVE:FREQ:VPP[:BASE]` (labrador-cli's signal
  syntax) start with that signal generator on, so a screenshot of a board
  with its generators looped back shows live traces.
- Any other argument is an error (exit status 2).
- Settings persist to `settings.ini` in the per-user pref dir
  (macOS: `~/Library/Application Support/EspoTek/Labrador/`).

## Updates

A copy installed from one of the release's packages keeps itself up to date
(`src/update/`). It reads `update-manifest.txt` from the `continuous` release at
launch and every half hour, offers a newer build in a dialog, and after one click
downloads, installs and restarts. **Help > Check for updates** asks straight away.

- **What it trusts:** the manifest is signed in CI with an Ed25519 key whose
  public half is in `CMakeLists.txt`, and carries each package's SHA-512.
  GitHub itself is not trusted, and only a build whose commit is newer than the
  installed one is offered. Replacing the key would strand every installed copy.
- **A new version is tried out first:** before anything is replaced it has to draw a
  few frames in a hidden window (`--try-start`). One that can't, a refused
  permission or a failed download leaves the installed version as it is, still open,
  with the reason in a dialog.
- **How it installs:** the macOS app bundle and the AppImage are swapped in place,
  and the old one is put back if the new one doesn't start. The `.deb` goes through
  `apt` and Windows through its installer, so both ask for permission once (a
  Chromebook doesn't: its Linux has no password).
- **Where it is off:** copies built from source (`LABRADOR_UPDATER` is OFF by
  default), `--smoke`, `--auto-qa` and `--qa` runs, and Android.
- **What it needs:** `curl`. The AppImage brings its own, the `.deb` depends on it,
  macOS has it, and so does Windows since 10 version 1803.

`cmake --build build/linux --target update_tests && build/linux/update_tests`
checks the signature handling and the decisions. Every later build must keep
accepting `--after-update <pid> <file>` and `--try-start`, and every later Setup
`/Updating=<pid>` and `/TriedOut=<file>`, because the old build is what starts the
new one.

## Command-line tool

`labrador-cli` is a headless companion built from the same tree
(`cli/`, target `labrador_cli`, lands in `build/<preset>/cli/`). It reports
the board's firmware and calibration, drives the signal generators, measures
levels and frequencies, captures full-rate scope samples around a trigger to
CSV, checks the USB stream for lost frames and flashes the bundled firmware,
for scripts and headless boxes. The installers ship it: beside `labrador.exe`
on Windows, inside `Labrador.app/Contents/MacOS` on macOS, on `PATH` from the
`.deb`, and as `<AppImage> cli ...` from the AppImage.

```sh
labrador-cli info
labrador-cli siggen --sg1 sine:1000:2:0.5
labrador-cli measure --sg1 square:2000:2:0.5
labrador-cli capture --trigger ch1:rising:1.5 --pre 0.05 --post 0.1 --out edge.csv
labrador-cli stream-test --sg1 sine:354.1:2:0.5 --check ch1
labrador-cli update-firmware
```

Options, output format and more examples: [`cli/README.md`](cli/README.md).

## On a Chromebook (beta)

Chromebook support is a beta. It was tested in ChromeOS virtual machines, with
a real board as well, but not yet on a physical Chromebook. If something
misbehaves, please tell us with Help ▸ Report a problem.

The Linux packages run in ChromeOS's Linux environment (Settings ▸ About
ChromeOS ▸ Linux development environment). Download the `.deb` for the
Chromebook's processor (`x86_64` for Intel and AMD, `arm64` for ARM), move it
to **Linux files** in the Files app, and in the Terminal's Linux tab run:

```sh
sudo apt update && sudo apt install ./Labrador-for-Linux-*.deb
```

Labrador is then in the launcher. When the board is plugged in, ChromeOS asks
what to do with it: choose **Connect to Linux**. It remembers the answer for
the next time.

A firmware update restarts the board as a different USB device, its
bootloader, so the first time ChromeOS asks once more: choose **Connect to
Linux** again. The update waits two minutes for that.

There the app always streams over the bulk transport, because the
isochronous ones can stop the USB controller ChromeOS emulates for Linux
(`usb_is_crosvm()` in `librador/usbcallhandler.cpp`). ChromeOS draws Linux apps
without the graphics chip unless `chrome://flags#crostini-gpu-support` is on,
so the app takes more CPU there than on other computers.

The standard sample rate has room for the delays ChromeOS adds between USB
reads; the 1 MSa/s beta has little, and can lose data on ChromeOS versions that
pass on one read at a time (162 does).

## Automatic QA of a release build

With SG1 wired to CH1 and SG2 to CH2, the release binary tests itself and the
board in one run (no QA build needed): hardware loopback tests, a firmware
round trip through the DFU bootloader, and a screenshot tour of every layout,
theme, side-panel page and text size with live traces, written up as
`report.json` with plots and PNG screenshots:

```sh
./labrador --auto-qa /tmp/qa-report     # exit status 0 only if every test passed
```

See [`docs/auto-qa.md`](docs/auto-qa.md) for the tests, their measured
tolerances and the report format.

## UI tests (QA builds)

```sh
cmake --preset macos -DLABRADOR_QA=ON -B build/macos-qa
cmake --build build/macos-qa
./build/macos-qa/labrador --qa          # headless suite; non-zero exit on failure
./build/macos-qa/labrador --qa=hw      # hardware loopback: SG1→OSC1, SG2→OSC2
```

QA builds embed the [Dear ImGui Test Engine](https://github.com/ocornut/imgui_test_engine)
(interactive test windows appear when run without `--qa`). The suite lives in
`src/qa/QaSuite.cpp`.

### Automated QA with Claude

The repo ships a Claude Code skill (`.claude/skills/labrador-qa/SKILL.md`)
that automates the whole QA workflow. From a Claude Code session in this
repo, either invoke it directly or just ask:

```
/labrador-qa                      # or:
"QA the unified app"              # report-only: run everything, report defects
"QA the unified app and fix what you find"   # find-and-fix + re-verification
```

It runs three passes:

1. **Headless UI tests** — builds the QA build and runs the `--qa` suite.
2. **Screenshot matrix** — renders every theme / side-panel page / text size
   via `--smoke` + `LABRADOR_FRAME_DUMP` and visually reviews the frames for
   cut-off text, overlap, contrast and layout breakage.
3. **Hardware loopback** — with a board plugged in and **SG1 wired to OSC1,
   SG2 wired to OSC2**, verifies generated-vs-captured amplitude and
   frequency end-to-end (skipped when no board is present).

In report mode nothing is modified; in fix mode defects are fixed at root
cause and re-verified (both build configs, failing tests re-run, screenshots
re-captured) before a full regression pass. See the skill file for the test
engine's path/label conventions when adding new tests.

## Source layout

```
src/app/           App shell: SDL/GL lifecycle, librador session, settings, fonts
src/ui/            One Frontend per form factor (desktop, android, lowres)
src/instruments/   Instrument widgets shared by the desktop/compact layouts
src/qa/            --qa test suite (QA builds only)
src/platform/      File dialogs, paths, Android glue
cli/               labrador-cli: headless capture / firmware tool over librador
librador/          Merged librador (USB protocol, decoding, DAQ)
deps/              Vendored SDL3/ImGui/ImPlot forks, test engine, stb, exprtk
assets/            Fonts (with licenses), pinout images, help text
firmware/          Board firmware images used by the reflash/recovery flows
```
