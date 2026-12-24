# /// script
# requires-python = ">=3.11"
# dependencies = ["resvg-py==0.6.0"]
# ///
"""Draws every pinout diagram of the documentation and the app.

    uv run Documentation/images/pinout.py

The pins are listed once, in PINS, with the unique short name the app and the
documentation use for them. Positions are in mm, from the headers of
PCB/Tinylab_proto1.kicad_pcb. The channel numbers are the app's, which are the
other way round from the net names in that file (issue #364).
"""

from dataclasses import dataclass
from pathlib import Path
from xml.sax.saxutils import escape

import resvg_py

ROOT = Path(__file__).resolve().parents[2]
DOCS = ROOT / "Documentation" / "images"
MEDIA = ROOT / "Unified_App" / "assets" / "media"
FONTS = ROOT / "Unified_App" / "assets" / "fonts"

YELLOW, PINK, BLUE, ORANGE = "#ffd83d", "#f7a8f0", "#8fc7ff", "#ffb067"
GREEN, CYAN, RED, DARK, GREY = "#a5dba0", "#8fe0dc", "#ff9c94", "#c9c9c9", "#e6e6e6"


@dataclass(frozen=True)
class Pin:
    name: str
    text: str
    x: float
    y: float
    side: str  # where its label goes: left, top, right or bottom
    colour: str


P = 2.54  # header pitch
PINS = [
    # Left-edge column
    Pin("EXP1", "Expansion: supply, unfiltered", 71.12, 101.60, "left", GREY),
    Pin("EXP2", "Expansion: supply feedback", 71.12, 101.60 + P, "left", GREY),
    Pin("EXP3", "Expansion: ground", 71.12, 101.60 + 2 * P, "left", GREY),
    Pin("3V3", "+3.3 V output", 71.12, 109.22, "left", RED),
    Pin("GND", "Ground", 71.12, 109.22 + P, "left", DARK),
    Pin("DO4", "Digital Out 4", 71.12, 114.30, "left", GREEN),
    Pin("DO3", "Digital Out 3", 71.12, 114.30 + P, "left", GREEN),
    Pin("DO2", "Digital Out 2", 71.12, 114.30 + 2 * P, "left", GREEN),
    Pin("DO1", "Digital Out 1", 71.12, 114.30 + 3 * P, "left", GREEN),
    Pin("SG2-DC", "Signal Gen CH2 (DC)", 71.12, 124.46, "left", ORANGE),
    Pin("SG2-AC", "Signal Gen CH2 (AC)", 71.12, 124.46 + P, "left", ORANGE),
    Pin("SG1-DC", "Signal Gen CH1 (DC)", 71.12, 124.46 + 2 * P, "left", BLUE),
    Pin("SG1-AC", "Signal Gen CH1 (AC)", 71.12, 124.46 + 3 * P, "left", BLUE),
    # Second column
    Pin("SW1", "Power supply jumper: SW1 to SW2 is off", 73.66, 101.60, "top", GREY),
    Pin("SW2", "Power supply jumper: middle pin", 73.66, 101.60 + P, "top", GREY),
    Pin("SW3", "Power supply jumper: SW2 to SW3 is on", 73.66, 101.60 + 2 * P, "top", GREY),
    Pin("PDI-D", "AVR programming, data (do not touch)", 73.66, 109.22, "top", GREY),
    Pin("PDI-C", "AVR programming, clock (do not touch)", 73.66, 109.22 + P, "top", GREY),
    # Power supply output and fuse bypass
    Pin("PSU+", "Power Supply (positive), 4.5 to 12 V", 77.47, 110.49, "top", RED),
    Pin("PSU-", "Power Supply (ground)", 77.47 + P, 110.49, "top", DARK),
    Pin("FUSE1", "Fuse bypass: 5 V from USB", 92.52, 102.17, "top", GREY),
    Pin("FUSE2", "Fuse bypass: 5 V after the fuse", 92.52, 102.17 + P, "top", GREY),
    # Right edge
    Pin("USB", "Micro-USB connector", 106.90, 103.70, "right", GREY),
    Pin("NC1", "Not connected", 104.47, 115.20, "right", GREY),
    Pin("NC2", "Not connected", 104.47, 115.20 + P, "right", GREY),
    Pin("OSC2-DC", "Oscilloscope CH2 (DC)", 88.33, 129.35, "right", PINK),
    Pin("OSC2-AC", "Oscilloscope CH2 (AC)", 88.33 + P, 129.35, "right", PINK),
    Pin("OSC2-DC2", "Same as OSC2-DC", 88.33 + 2 * P, 129.35, "right", PINK),
    Pin("OSC2-DC3", "Same as OSC2-DC", 88.33 + 3 * P, 129.35, "right", PINK),
    Pin("LA1", "Logic Analyzer CH1", 104.47, 129.62, "right", CYAN),
    Pin("LA2", "Logic Analyzer CH2", 104.47, 129.62 + P, "right", CYAN),
    # Bottom edge
    Pin("OSC1-DC", "Oscilloscope CH1 (DC)", 85.79, 132.52, "bottom", YELLOW),
    Pin("OSC1-AC", "Oscilloscope CH1 (AC)", 85.79 + P, 132.52, "bottom", YELLOW),
    Pin("OSC1-DC2", "Same as OSC1-DC", 85.79 + 2 * P, 132.52, "bottom", YELLOW),
    Pin("OSC1-DC3", "Same as OSC1-DC", 85.79 + 3 * P, 132.52, "bottom", YELLOW),
]
assert len({p.name for p in PINS}) == len(PINS), "every pin needs a name of its own"

BOARD = (69.49, 99.21, 106.27, 133.93)  # left, top, right, bottom edge
SCALE = 12.0  # px per mm
ROW = 26.0  # px between stacked labels
FONT = 15.0
TAG_H = 22.0
MARGIN = 24.0  # the USB connector reaches 15 px past the board's edge
LEADER = 16.0  # px from the board's edge to the labels on its left
RIGHT_LEADER = 48.0  # and on its right


def tag_width(name: str) -> float:
    return 14 + 10.4 * len(name)


def label_width(pin: Pin) -> float:
    return tag_width(pin.name) + 8 + 7.6 * len(pin.text)


class Drawing:
    def __init__(self, names: set[str]):
        unknown = names - {p.name for p in PINS}
        if unknown:
            raise ValueError(f"no such pins: {sorted(unknown)}")
        self.pins = [p for p in PINS if p.name in names]
        self.side = {s: [p for p in self.pins if p.side == s] for s in ("left", "top", "right", "bottom")}
        self.left = MARGIN + max((LEADER + label_width(p) for p in self.side["left"]), default=0)
        self.top = MARGIN + 6 + ROW * len(self.side["top"])
        self.width = self.x(BOARD[2]) + MARGIN + max((RIGHT_LEADER + label_width(p) for p in self.side["right"]), default=0)
        self.height = self.y(BOARD[3]) + MARGIN + 6 + ROW * len(self.side["bottom"])
        self.out: list[str] = []

    def x(self, mm: float) -> float:
        return self.left + (mm - BOARD[0]) * SCALE

    def y(self, mm: float) -> float:
        return self.top + (mm - BOARD[1]) * SCALE

    def rect(self, x0, y0, x1, y1, fill, stroke="#9a9a9a", width=1.5, r=0.0):
        self.out.append(f'<rect x="{x0:.1f}" y="{y0:.1f}" width="{x1 - x0:.1f}" height="{y1 - y0:.1f}" '
                        f'rx="{r}" fill="{fill}" stroke="{stroke}" stroke-width="{width}"/>')

    def mm_rect(self, x, y, w, h, fill, **kw):
        self.rect(self.x(x - w / 2), self.y(y - h / 2), self.x(x + w / 2), self.y(y + h / 2), fill, **kw)

    def text(self, x, y, s, size=FONT, anchor="start"):
        self.out.append(f'<text x="{x:.1f}" y="{y + size * 0.36:.1f}" font-size="{size}" text-anchor="{anchor}" '
                        f'fill="#111">{escape(s)}</text>')

    def line(self, points, colour="#333", width=1.6):
        self.out.append(f'<polyline points="{" ".join(f"{x:.1f},{y:.1f}" for x, y in points)}" fill="none" '
                        f'stroke="{colour}" stroke-width="{width}" stroke-linejoin="round"/>')

    def label(self, pin: Pin, x: float, y: float, leftwards: bool = False):
        w = tag_width(pin.name)
        x0 = x - w if leftwards else x
        self.rect(x0, y - TAG_H / 2, x0 + w, y + TAG_H / 2, pin.colour, stroke="#333", width=1.2, r=4)
        self.text(x0 + w / 2, y, pin.name, anchor="middle")
        if leftwards:
            self.text(x0 - 8, y, pin.text, anchor="end")
        else:
            self.text(x0 + w + 8, y, pin.text)

    def board(self):
        self.rect(self.x(BOARD[0]), self.y(BOARD[1]), self.x(BOARD[2]), self.y(BOARD[3]), "#eef7f1",
                  stroke="#222", width=2.5)
        body = dict(fill="#dcdcdc")
        self.mm_rect(87.7, 103.6, 6.6, 6.6, r=22, **body)  # inductor
        self.mm_rect(93.57, 120.57, 10, 10, **body)  # microcontroller
        self.mm_rect(81.53, 122.56, 3.9, 8.7, **body)  # op-amp
        for cx, cy in ((78.40, 105.70), (97.35, 108.08), (103.19, 124.02)):  # capacitors
            self.out.append(f'<circle cx="{self.x(cx):.1f}" cy="{self.y(cy):.1f}" r="{2.6 * SCALE:.1f}" '
                            'fill="#ffffff" stroke="#9a9a9a" stroke-width="1.5"/>')
        self.mm_rect(104.6, 103.70, 5.8, 7.6, "#c4c4c4", stroke="#222")
        self.text(self.x(104.3), self.y(103.70), "USB", anchor="middle", size=14)

    def dots(self):
        shown = {p.name for p in self.pins}
        r = 0.55 * SCALE
        for p in PINS:
            if p.name == "USB":
                continue
            fill, stroke = (p.colour, "#111") if p.name in shown else ("#ffffff", "#9a9a9a")
            x, y = self.x(p.x), self.y(p.y)
            self.rect(x - r, y - r, x + r, y + r, fill, stroke=stroke, width=1.8)

    def leaders(self):
        # Each side's labels are stacked so that no line crosses another label.
        for p in self.side["left"]:
            x, y = self.x(BOARD[0]) - LEADER, self.y(p.y)
            self.line([(self.x(p.x), y), (x, y)])
            self.label(p, x, y, leftwards=True)

        # Up from the pin; those in the second column step to the right first,
        # the highest pin nearest to the column.
        top = self.side["top"]
        column = sorted((p for p in top if p.x == 73.66), key=lambda p: p.y)
        lanes = {p.name: self.x(74.55) + 6 * i for i, p in enumerate(column)}
        for p in top:
            lanes.setdefault(p.name, self.x(p.x) if p.name != "FUSE2" else self.x(p.x) + 16)
        for row, p in enumerate(sorted(top, key=lambda p: lanes[p.name])):
            x, y = lanes[p.name], self.top - 20 - ROW * (len(top) - 1 - row)
            self.line([(self.x(p.x), self.y(p.y)), (x, self.y(p.y)), (x, y)])
            self.label(p, x - 3, y)

        bottom = self.side["bottom"]
        for row, p in enumerate(bottom):
            x, y = self.x(p.x), self.y(BOARD[3]) + 20 + ROW * (len(bottom) - 1 - row)
            self.line([(x, self.y(p.y)), (x, y)])
            self.label(p, x - 3, y)

        # OSC2 is inside the board: up from the pin, right between the
        # microcontroller and the header, then up to a row beside the board.
        edge = self.x(BOARD[2])
        label_x = edge + RIGHT_LEADER
        inner = [p for p in self.side["right"] if p.name.startswith("OSC2")]
        for p in self.side["right"]:
            if p in inner:
                i = inner.index(p)
                lane = self.y(126.45) + 7 * i
                bend = edge + 10 + 8 * i
                y = self.y(120.10) + ROW * i
                self.line([(self.x(p.x), self.y(p.y)), (self.x(p.x), lane), (bend, lane), (bend, y), (label_x, y)])
            else:
                y = self.y(p.y)
                self.line([(self.x(p.x), y), (label_x, y)])
            self.label(p, label_x, y)

    def svg(self) -> str:
        return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.width:.0f}" height="{self.height:.0f}" '
                f'viewBox="0 0 {self.width:.0f} {self.height:.0f}" font-family="Arial, Helvetica, sans-serif">\n'
                f'<rect width="100%" height="100%" fill="#ffffff"/>\n' + "\n".join(self.out) + "\n</svg>\n")


def pinout(names: set[str]) -> str:
    d = Drawing(names)
    d.board()
    d.leaders()
    d.dots()
    return d.svg()


def bootloader_jumper() -> str:
    d = Drawing({"GND", "DO1"})
    d.board()
    d.leaders()
    d.dots()
    gnd, do1 = d.side["left"]
    x, y0, y1 = d.x(gnd.x), d.y(gnd.y), d.y(do1.y)
    d.out.append(f'<path d="M {x:.1f} {y0:.1f} C {x + 75:.1f} {y0 + 25:.1f}, {x + 75:.1f} {y1 - 25:.1f}, '
                 f'{x:.1f} {y1:.1f}" fill="none" stroke="#e00000" stroke-width="7" stroke-linecap="round"/>')
    return d.svg()


def write_png(svg: str, path: Path, zoom: int):
    path.write_bytes(bytes(resvg_py.svg_to_bytes(
        svg_string=svg, zoom=zoom, font_files=[str(FONTS / "arial.ttf")], skip_system_fonts=True)))
    print(f"wrote {path.relative_to(ROOT)}", flush=True)


def starting(*prefixes: str) -> set[str]:
    return {p.name for p in PINS if p.name.startswith(prefixes)}


def main():
    full = pinout({p.name for p in PINS})
    (ROOT / "pinout.svg").write_text(full)
    print("wrote pinout.svg", flush=True)
    write_png(full, DOCS / "pinout-full.png", 2)
    write_png(full, MEDIA / "global-pinout.png", 1)
    write_png(pinout(starting("OSC", "GND")), MEDIA / "osc-pinout.png", 1)
    write_png(pinout(starting("SG", "GND")), MEDIA / "sg-pinout.png", 1)
    write_png(pinout(starting("PSU", "SW")), MEDIA / "psu-pinout.png", 1)
    jumper = bootloader_jumper()
    write_png(jumper, DOCS / "recovery-jumper.png", 2)
    write_png(jumper, MEDIA / "gobindar-diagram.png", 1)


if __name__ == "__main__":
    main()
