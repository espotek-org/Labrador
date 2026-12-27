#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.11"
# dependencies = ["icnsutil==1.1.0"]
# ///
"""Draws the app icon and writes every platform's icon files.

    packaging/icon/make_icons.py

The outputs are committed, because the release builds don't run this. It needs
rsvg-convert (librsvg) and magick (ImageMagick).

The picture is drawn on a 1024-unit tile: the logo's dog, outlined in copper,
in front of a scope screen showing channel 1. Small sizes get simpler
drawings, because detail thinner than a pixel only blurs:
    large   everything
    medium  no graticule, thicker trace
    small   no copper either
"""
import math
import re
import subprocess
import tempfile
from pathlib import Path

import icnsutil

HERE = Path(__file__).resolve().parent
PACKAGING = HERE.parent
ANDROID_RES = PACKAGING.parent / "android/app/src/main/res"

DOG = re.search(r' d="([^"]+)"', (HERE / "dog.svg").read_text())[1]
DOG_OUTLINE = "M" + DOG.split("M")[1]  # without the eye

SCREEN_TOP, SCREEN_BOTTOM = "#22362f", "#080f0c"
GAP = "#121e1a"  # around the dog, so that the trace never touches it
GRATICULE = "#9fe8c0"
CHANNEL_1 = "#ffd500"
COPPER = "#d9834a"

TILE_RADIUS = 230


def detail_for(tile_px):
    """The drawing to use when the tile is this many pixels wide."""
    if tile_px < 28:
        return "small"
    if tile_px < 45:
        return "medium"
    return "large"


def dog(tile_px):
    detail = detail_for(tile_px)
    # The small dog has no outline, so it is drawn a little bigger.
    scale, x, y = (0.68, 120, 132) if detail == "small" else (0.66, 130, 142)
    # Half the line is behind the dog. The rest is kept at least 0.75 px wide.
    copper = 0 if detail == "small" else max(34, round(2 * 0.75 * 1024 / tile_px / scale))
    gap = 64 if detail == "small" else copper + 44
    place = f'transform="translate({x},{y}) scale({scale})" stroke-linejoin="round"'
    outline = (f'<path d="{DOG_OUTLINE}" fill="none" stroke="{COPPER}" stroke-width="{copper}" {place}/>'
               if copper else "")
    return (f'<path d="{DOG_OUTLINE}" fill="{GAP}" stroke="{GAP}" stroke-width="{gap}" {place}/>'
            f'{outline}<path d="{DOG}" fill="#fff" fill-rule="evenodd" {place}/>')


def trace(tile_px, colour=CHANNEL_1):
    # Placed so that almost a whole cycle shows: it dips above the tail, peaks
    # over the back and comes out behind the neck.
    middle, amplitude, peak_x, period = 330, 140, 445, 600
    points = " ".join(
        f"{x},{middle - amplitude * math.cos(2 * math.pi * (x - peak_x) / period):.1f}"
        for x in range(-320, 1345, 4))
    width = 54 if detail_for(tile_px) == "large" else 70
    return (f'<polyline points="{points}" fill="none" stroke="{colour}" '
            f'stroke-width="{width}" stroke-linejoin="round"/>')


def screen(tile_px):
    """The background, drawn past the tile's edges for Android to crop."""
    lines = "".join(f"M{v},-300V1324M-300,{v}H1324" for v in range(-256, 1281, 192))
    graticule = (f'<path d="{lines}" stroke="{GRATICULE}" stroke-opacity=".13" stroke-width="6"/>'
                 if detail_for(tile_px) == "large" else "")
    return ('<linearGradient id="screen" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="0" y2="1024">'
            f'<stop offset="0" stop-color="{SCREEN_TOP}"/><stop offset="1" stop-color="{SCREEN_BOTTOM}"/>'
            '</linearGradient><rect x="-300" y="-300" width="1624" height="1624" fill="url(#screen)"/>'
            + graticule + trace(tile_px))


def svg(body):
    return f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024">{body}</svg>'


def tile(px, share=1.0, radius=TILE_RADIUS):
    """The finished icon, its tile filling `share` of the picture's width."""
    margin = 512 * (1 - share)
    # A light edge keeps the tile visible on a dark taskbar.
    edge = (f'<rect x="7" y="7" width="1010" height="1010" rx="{radius - 7}" fill="none" '
            'stroke="#fff" stroke-opacity=".2" stroke-width="14"/>')
    return svg(f'<clipPath id="tile"><rect width="1024" height="1024" rx="{radius}"/></clipPath>'
               f'<g transform="translate({margin},{margin}) scale({share})"><g clip-path="url(#tile)">'
               f'{screen(px * share)}{dog(px * share)}{edge}</g></g>')


def android_layer(body):
    # A layer is 108 dp wide and the launcher shows about the middle 72 dp.
    return svg(f'<g transform="translate(170.667,170.667) scale(.666667)">{body}</g>')


def android_monochrome(tile_px):
    # Themed icons use only the shape, so this is the dog without copper, and the
    # gap and the eye have to be holes.
    shape = dog(1).replace(GAP, "#000")
    trace_only = trace(tile_px, "#fff")
    return android_layer('<mask id="m" maskUnits="userSpaceOnUse" x="-300" y="-300" width="1624" height="1624">'
                         f'{trace_only}{shape}</mask>'
                         '<rect x="-300" y="-300" width="1624" height="1624" fill="#fff" mask="url(#m)"/>')


def png(picture, px, path):
    path.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["rsvg-convert", "-w", str(px), "-h", str(px), "-o", path],
                   input=picture.encode(), check=True)


def webp(picture, px, path, scratch):
    png(picture, px, scratch / "layer.png")
    subprocess.run(["magick", scratch / "layer.png", "-define", "webp:lossless=true", path], check=True)


def windows(scratch):
    # Every size Windows 11 asks for at 100% to 400% scaling, so that it never
    # has to resize one.
    sizes = (16, 20, 24, 30, 32, 36, 40, 48, 60, 64, 72, 80, 96, 256)
    files = []
    for px in sizes:
        files.append(scratch / f"windows-{px}.png")
        png(tile(px), px, files[-1])
    subprocess.run(["magick", *files, PACKAGING / "windows/appicon.ico"], check=True)


def linux():
    for px in (16, 24, 32, 48, 64, 128, 256, 512):
        png(tile(px), px, PACKAGING / f"linux/icons/hicolor/{px}x{px}/apps/espotek-labrador.png")


def macos(scratch):
    # Nothing under 64 px. When the file has a 16 or 32 px picture, macOS 27
    # shows it shrunken inside a grey box; without one it scales the 64 px
    # picture down, with no box.
    icns = icnsutil.IcnsFile()
    for name, px in (("32x32@2x", 64), ("128x128", 128), ("128x128@2x", 256),
                     ("256x256", 256), ("256x256@2x", 512), ("512x512", 512), ("512x512@2x", 1024)):
        # Apple's template: the tile is 824 of the picture's 1024.
        file = scratch / f"icon_{name}.png"
        png(tile(px, 824 / 1024), px, file)
        icns.add_media(file=str(file))
    icns.write(str(PACKAGING / "macos/iconfile.icns"))


def android(scratch):
    for density, ratio in (("mdpi", 1), ("hdpi", 1.5), ("xhdpi", 2), ("xxhdpi", 3), ("xxxhdpi", 4)):
        folder = ANDROID_RES / f"mipmap-{density}"
        layer = int(108 * ratio)
        legacy = int(48 * ratio)
        visible = 72 * ratio
        webp(android_layer(screen(visible)), layer, folder / "ic_launcher_background.webp", scratch)
        webp(android_layer(dog(visible)), layer, folder / "ic_launcher_foreground.webp", scratch)
        webp(android_monochrome(visible), layer, folder / "ic_launcher_monochrome.webp", scratch)
        # Android 7.1, the oldest supported, has no layers.
        webp(tile(legacy, 0.92), legacy, folder / "ic_launcher.webp", scratch)
        webp(tile(legacy, 0.96, radius=512), legacy, folder / "ic_launcher_round.webp", scratch)


def main():
    with tempfile.TemporaryDirectory() as folder:
        scratch = Path(folder)
        windows(scratch)
        linux()
        macos(scratch)
        android(scratch)


if __name__ == "__main__":
    main()
