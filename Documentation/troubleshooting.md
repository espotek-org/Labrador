# Troubleshooting

## The board isn't detected

Work through these in order:

1. **Swap the USB cable.** Charge-only micro-USB cables have no data wires
   and are everywhere. This fixes more Labradors than everything else
   combined.
2. **Unplug everything from the board's pins**, then unplug and replug the
   USB cable twice. (A pin wired to GND during plug-in can put the board into
   bootloader mode — see below.)
3. **Give it a port of its own.** The Labrador reserves substantial USB
   bandwidth to guarantee gap-free streaming. Move it away from hubs shared
   with webcams, audio devices, keyboards and mice — ideally straight into
   the computer, or into a hub shared only with non-streaming devices
   (flash drives and the like).
4. **Raspberry Pi 4**: the USB-A ports need VL805 firmware `0138a1` or later
   — update with `sudo rpi-eeprom-update`.

### Windows driver issues

If the app installs but the board never connects, open Device Manager:

* Board listed under **libusbK USB Devices** *with a yellow triangle* — the
  driver is fine but USB bandwidth is short; see point 3 above.
* Board listed under **Other Devices** — the driver didn't install. Re-run
  the installer and make sure **both** driver checkboxes are ticked (don't
  hand-pick libusb-win32/libusb0 variants in Device Manager).
* Not listed at all — cable or bootloader mode; see points 1–2 above.

### macOS / Linux

Install libusb if the app complains (`brew install libusb` on macOS). On
Linux, make sure the udev rules are installed (see the repository README)
and replug the board — without them only root can open the device.

## Orange status: bootloader mode / flashing

**Bootloader mode** is the board's firmware-update state. It's entered
automatically during updates, or manually by shorting **DO1 (Digital Out 1)
to GND while plugging the board in**.

The app handles this by itself: if it sees a board stuck in bootloader mode
it reflashes the right firmware and reconnects (status: *"Recovering board
from bootloader mode — do not unplug"*). Just wait for the green dot.

Corollary: if you deliberately put the board in bootloader mode for other
tools (e.g. `dfu-programmer`), close the Labrador app first, or it will
helpfully "rescue" your board out of it.

**Windows:** the bootloader is a separate USB device (`03EB:2FE4`) and needs
its own driver (libusb-win32; the installer sets it up silently). To
reinstall it by hand, run `driver\Bootloader_Install\dpinst64.exe` in the
app folder as administrator (`dpinst32.exe` on 32-bit Windows). Without it
the app reports *"Board never appeared in bootloader mode"* and the update
fails; the board comes back as normal after an unplug/replug. Run the
driver installer with the board unplugged, then retry the update. The driver
is the same one earlier (Qt) installers set up, so an existing install does
not need to change anything. Do **not** use Zadig to swap drivers.

On PCs that have had Atmel or Microchip tools installed, or that got Atmel's
DFU driver from Windows Update, older versions left the bootloader under
*Atmel Corporation* in Device Manager with error code 18, and every update
failed (#457). The installer's bootloader driver now ranks above Atmel's.
If Device Manager still shows the bootloader under Atmel, put the board in
bootloader mode and run the driver installer above while it is plugged in.

## "Sorry to Interrupt!" — the misconfigured-board dialog

If the app detects a board with corrupted/incompatible firmware
configuration, it shows a repair dialog asking you to:

1. Connect **DO1** (Digital Out 1) to **GND** with a jumper:

   ![Recovery jumper: DO1 to GND](images/recovery-jumper.png)

2. Unplug and replug the USB cable, leaving the jumper in place.

The app waits for the board to reappear in bootloader mode, reflashes it,
and reports *"Board repaired and reconnected successfully."* Remove the
jumper afterwards.

**Cancel** closes the dialog without repairing the board. It comes back the
next time you plug that board in.

## Red status: Safety mode

*"Labrador has entered Safety Mode. This can happen if the PSU voltage is set
too high."* — the board shut its supply down to protect itself (usually a
short or over-load on the PSU+ pin, or too much total current for USB).
Remove the load, then unplug and replug the board.

## Red status: Uninitialised state

The board enumerated but isn't producing data — this can happen when the
board powered up before the OS had USB ready (seen on some Pi setups). The
app resets the USB link automatically twice; if the status stays red, unplug
and replug the board. `Esc` (Reset USB connection) is the manual version.

## Readings look offset or scaled wrong

Run `Device → Calibration…` — two short wizards (scope, then PSU) that null
out part tolerances. See the [user manual](user-manual.md#calibration).
Also check you're not accidentally on an **AC-coupled** pin (steady voltages
read as 0 V there), and that your circuit's ground really is connected to
the board's GND pin.

## The scope trace is noisy

Some noise is normal at high gain — the board resolves millivolts over a
±20 V range with an 8-bit ADC (12-bit in single-channel and multimeter
modes). For cleaner readings: use the multimeter mode for DC measurements,
keep wires short, and prefer the 12-bit input modes when you only need one
channel.

## Manual firmware recovery (last resort)

If the app can't flash the board at all, you can do it by hand with
`dfu-programmer` (Homebrew/apt package of the same name):

```sh
# 1. Short DO1 (Digital Out 1) to GND, plug the board in (bootloader mode)
# 2. Point it at the firmware hex shipped with the app:
dfu-programmer atxmega32a4u erase --force
dfu-programmer atxmega32a4u flash labrafirm_0019_03.hex
```

The `.hex` files live in the app's resources (`firmware/` next to the
executable, `labrafirm_<version>_<variant>.hex`). The microcontroller is an
ATxmega32A4U.

On Windows the hex is at `assets\firmware\labrafirm_0019_03.hex` inside the
install folder (default `C:\Program Files\EspoTek Labrador`). This app does
not ship a standalone `dfu-programmer.exe`; use the one from the original Qt
app's `firmware` folder or a build of
[dfu-programmer](https://github.com/dfu-programmer/dfu-programmer) that links
libusb-win32/libusb-1.0, and quote the hex path because of the space in
`Program Files`.

## Still stuck?

Search or open an issue at
[github.com/espotek-org/Labrador](https://github.com/espotek-org/Labrador/issues),
or email `admin@espotek.com` — the developer answers.
