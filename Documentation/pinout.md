# Pinout reference

Orient the board with the **micro-USB connector at the top right** (this is
how every diagram below is drawn).

![Full pinout diagram](images/pinout-full.png)

Every pin has a short name of its own. The app, these pages and the diagram
all use the same names, and `Help → Pinout Diagram` shows this diagram in the
app.

## Left-edge header (top → bottom)

| Pin | Function | Notes |
|---|---|---|
| **3V3** | 3.3 V supply output | Handy for powering logic |
| **GND** | Ground | **Connect your circuit's ground here** |
| **DO4** | Digital Out 4, 3.3 V | 50 Ω source impedance |
| **DO3** | Digital Out 3, 3.3 V | |
| **DO2** | Digital Out 2, 3.3 V | |
| **DO1** | Digital Out 1, 3.3 V | Also used to enter bootloader mode (short to GND before plugging in) |
| **SG2-DC** | Signal Gen CH2 output, DC-coupled | The one to use for most work |
| **SG2-AC** | Signal Gen CH2 output, AC-coupled | Audio / op-amp work |
| **SG1-DC** | Signal Gen CH1 output, DC-coupled | The one to use for most work |
| **SG1-AC** | Signal Gen CH1 output, AC-coupled | Audio / op-amp work |

## Bottom header (left → right): Oscilloscope CH1

| Pin | Function |
|---|---|
| **OSC1-DC** | CH1 input, DC-coupled — use this one by default |
| **OSC1-AC** | CH1 input, AC-coupled |
| **OSC1-DC2** | Same node as OSC1-DC |
| **OSC1-DC3** | Same node as OSC1-DC |

## Interior header (above the CH1 header): Oscilloscope CH2

| Pin | Function |
|---|---|
| **OSC2-DC** | CH2 input, DC-coupled — use this one by default |
| **OSC2-AC** | CH2 input, AC-coupled |
| **OSC2-DC2** | Same node as OSC2-DC |
| **OSC2-DC3** | Same node as OSC2-DC |

## Right edge

| Pin | Function |
|---|---|
| **USB** | Micro-USB connector, power + data to the host |
| **NC1**, **NC2** | Not connected |
| **LA1** | Logic Analyzer CH1, digital input, 3 MSa/s, tolerates 3.3 / 5 / 12 V |
| **LA2** | Logic Analyzer CH2, digital input, 3 MSa/s, tolerates 3.3 / 5 / 12 V |

## Power supply pins (interior, near the top-left capacitor)

| Pin | Function |
|---|---|
| **PSU+** | The programmable 4.5–12 V output |
| **PSU-** | Ground return for the supply |

On a breadboard, run these to the **side power rails** rather than the main
grid, to keep accidental shorts away from your circuit.

## Service pins (top left, and left of the USB connector)

| Pin | Function |
|---|---|
| **SW1**, **SW2**, **SW3** | Power supply on/off jumper: on SW1 and SW2 the PSU+ output is off, on SW2 and SW3 it is on |
| **EXP1**, **EXP2**, **EXP3** | Power supply expansion header (unfiltered supply, feedback, ground), for hardware add-ons; not needed in normal use |
| **PDI-D**, **PDI-C** | AVR programming header, data and clock. **Do not touch** — factory programming only |
| **FUSE1**, **FUSE2** | Fuse bypass: FUSE1 is 5 V straight from USB, FUSE2 is 5 V after the fuse. Short them together to bypass the ~400 mA self-resetting fuse. Only do this if you know why you need to. |

## AC vs DC coupled pins

Every scope input and signal-generator output exists twice: **DC-coupled**
and **AC-coupled**.

* The **DC** pins pass the signal through unchanged. **Use these unless you
  have a specific reason not to.**
* The **AC** pins put a capacitor in series, which removes the DC (average)
  component of the signal. This is useful for audio work and for interfacing
  with dual-supply op-amp circuits, but it will *distort* square waves and
  make steady voltages read as zero — a classic beginner trap.

## Duplicate oscilloscope pins

OSC1-DC2 and OSC1-DC3 are wired to the same node as OSC1-DC, and OSC2-DC2 and
OSC2-DC3 to the same node as OSC2-DC. They exist so the multimeter, which
measures from OSC1-DC (+) to OSC2-DC (−), has convenient places to build its
measurement circuits. For ordinary scope use you can ignore them — or use them
as a second physical connection point for the same channel.

## Electrical limits (memorise the first two)

| | Limit |
|---|---|
| Oscilloscope input range | **−20 V to +20 V**, 1 MΩ input impedance |
| Logic analyzer inputs | 3.3 / 5 / 12 V logic |
| Signal generator output | 0.15–9 V peak-to-peak, ≤ 10 mA, 50 Ω output impedance; the output ceiling also tracks the PSU setting (max ≈ PSU voltage − 1.2 V) |
| Power supply output | 4.5–12 V, ≤ 0.75 W total; ripple grows with load (≈ ±300 mV at 10 V/10 mA, ±700 mV at 10 V/100 mA) |
| Digital outputs | 3.3 V through 50 Ω |
| 3V3 output | Shares the USB power budget (≈ 400 mA fuse for the whole board) |
| Multimeter | ±20 V; current ≈ 100 µA–10 A, resistance ≈ 1 Ω–100 kΩ, capacitance ≈ 10 nF–1 mF, all depending on your reference resistor |
