# Vendored libusb (Windows builds)

This is **libusb 1.0.30**, the Windows subset of its sources, with the three patches
below applied. `cmake/BundledLibusb.cmake` compiles it into the Windows exe as the
static target `labrador_libusb`; macOS, Linux, Pi and Android builds don't
use it (they take libusb from the system or `deps/libusb-android`).

## Why a copy, and why patched

In-app firmware updates on Windows go through the Atmel DFU bootloader
(`03EB:2FE4`), bound to the **libusb-win32** kernel driver (`libusb0.sys`),
which libusb-1.0 drives through `libusbK.dll`. With the libusbK.dll that the
driver package installs (3.0.7.0), `ControlTransfer` hands libusb's own
OVERLAPPED to the kernel and then reports success even though the request
is normally still in flight (`GetLastError()` says `WAIT_TIMEOUT`), without
ever filling in the byte count. Released libusb takes that success to mean
"no kernel I/O happened", overwrites the OVERLAPPED's status fields with an
uninitialised length and posts a second completion packet, racing the
kernel's real completion. dfu-programmer sees successful transfers come back
with `actual_length` 0 (or garbage), aborts the flash after the erase, and
the board is left stuck in the bootloader (espotek-org/Labrador#450, #458
for the measurements, #459 for the diagnosis). Measured on a Labrador board
with `control_length` (libusb's new test program, see below): about 2% of
control transfers come back with the wrong length on stock libusb 1.0.30.

No libusb release has the fix yet, so the sources live here with it applied.
Keeping a copy in the repo (rather than fetching and patching a tarball at
configure time) means the build is reproducible offline and the exact code
shipped is reviewable in git.

## Provenance

| | |
|---|---|
| Release | libusb 1.0.30 |
| Tarball | `https://github.com/libusb/libusb/releases/download/v1.0.30/libusb-1.0.30.tar.bz2` |
| SHA-256 | `fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf` |
| Licence | LGPL-2.1-or-later (`COPYING`) |

Files copied verbatim from the tarball (nothing else is needed to build the
Windows backend; `update.sh` holds the same list):

```
libusb/{core,descriptor,hotplug,io,strerror,sync}.c
libusb/{libusb,libusbi,version,version_nano}.h
libusb/os/{events_windows,threads_windows,windows_common,windows_usbdk,windows_winusb}.{c,h}
msvc/config.h          # libusb's hand-written config.h, used for MSVC builds
COPYING
```

MinGW builds use `../../cmake/libusb_mingw_config.h` as `config.h` instead
(the equivalent of what libusb's `./configure` generates for a MinGW static
build).

## Patches (`patches/`)

Applied on top of the copied files, in order. Each one is the same change as
submitted upstream, so it can be dropped as soon as a libusb release carries
it.

1. `0001-windows-do-not-synthesize-a-completion-the-kernel-will-deliver.patch`
   — `libusb/os/windows_common.{c,h}`: `windows_submit_transfer()` stores a
   sentinel (`WINDOWS_OVERLAPPED_NOT_SUBMITTED`) in the OVERLAPPED before the
   backend runs. `DeviceIoControl()` replaces it with `STATUS_PENDING` the
   moment a driver DLL hands the OVERLAPPED to the kernel, so when a backend
   reports a "synchronous" success, `windows_force_sync_completion()` can tell
   a request the kernel owns (its completion packet, with the right byte
   count, will arrive by itself) from one the DLL emulated without kernel I/O
   (the HID descriptor emulation, the SET_CONFIGURATION shortcut, libusbK
   3.0.8+ on libusb0.sys), and only synthesizes a completion for the latter.
   An earlier form of this patch tested for `STATUS_PENDING` itself, which
   only catches requests the kernel has already finished; on the bootloader
   that is a minority, so it still produced about 0.1% wrong lengths. The
   sentinel form measured 0 wrong lengths in 3,000,000 transfers (50 runs of
   `control_length`, 20,000 iterations each of sync/async `GET_DESCRIPTOR`
   and `GET_STATUS`; libusb0.sys 1.2.6.0, libusbK.dll 3.0.7.0, Windows 11).
   Upstream: libusb fork branch `EspoTek/libusb:windows-sync-control-length`
   (PR to follow). Supersedes the "prefer the completion-port length when
   the two disagree" variant from #459, which guarded against the symptom;
   this removes the double completion that caused it.
2. `0002-windows-run-the-io-completion-thread-at-time-critical-priority.patch`
   - `libusb/os/windows_common.c`: the I/O completion thread runs at
   `THREAD_PRIORITY_TIME_CRITICAL`. Every completion reaches the event thread
   through it, so when it waits behind normal-priority work (Defender, Windows
   Update, a build) no transfer is resubmitted and a stream loses frames once
   its queued transfers run out; librador raises its own event thread the same
   way. Not submitted upstream: whether a library should pick its threads'
   priority is libusb's call, so this stays a Labrador patch until libusb
   offers an option for it.
3. `0003-windows-hand-every-failed-isochronous-transfer-back-to-the-application.patch`
   - `libusb/os/windows_winusb.c`: an isochronous transfer that comes back
   with an error, a single bad packet included, goes to the application's
   callback, and only its next submission drops ContinueStream. Released
   libusb resubmitted it itself instead, for as long as it kept failing. Its
   frames vanished without librador recording a gap, an endpoint that kept
   failing was retried out of sight (on Windows 10 an iso1 data endpoint
   delivered nothing while its meta endpoint ran on), and a transfer whose
   resubmission failed was never reported; librador waits for every transfer
   to come back before freeing it, so that could hold a teardown for ever.
   Not yet submitted upstream (libusb master still resubmits).

## Updating

```sh
Unified_App/deps/libusb/update.sh 1.0.31 <sha256 of the release tarball>
```

The script downloads the release tarball, verifies the hash, replaces the
copied files, and re-applies every patch in `patches/`. If a patch no longer
applies, check whether upstream shipped the fix (the `windows_common.c`
hunks will be there already) and delete the patch; otherwise rebase it. Then
update the table above and the version in this file's title.
