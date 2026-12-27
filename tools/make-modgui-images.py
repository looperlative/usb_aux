#!/usr/bin/env python3
# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only
"""Render the screenshot and thumbnail for the pedal.

Writes screenshot-usb-aux.png and thumbnail-usb-aux.png.

The live pedal UI is drawn by the browser from stylesheet-usb-aux.css - these
PNGs are only what mod-ui shows in the plugin browser and the pedalboard
constructor, which cannot run CSS. They are generated rather than hand-drawn so
the geometry below can be kept in step with the stylesheet by editing one place.

If modgui:screenshot / modgui:thumbnail are missing, mod-ui falls back to its own
default pedal image (webserver.py, EffectImage.parse_url_path) - so a stale image
here is a cosmetic bug, never a broken plugin.

    python3 tools/make-modgui-images.py

Needs Pillow on the HOST only; nothing generated here is built or run on device.
"""

import math
import os
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is required: pip install --user Pillow")

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(HERE, "modgui")

# Geometry mirrors stylesheet-usb-aux.css. Supersampled and downscaled at the
# end, because PIL has no antialiased primitives.
SS = 4
W, H = 230, 540

# Oxblood, matching the CSS body gradient stops.
BODY_TOP = (0x6A, 0x2A, 0x2E)
BODY_MID = (0x4A, 0x1C, 0x20)
BODY_BOT = (0x2A, 0x0F, 0x12)

SCREW = (0x12, 0x06, 0x0A)
WELL_TOP = (0x1A, 0x0A, 0x0C)
WELL_BOT = (0x0F, 0x05, 0x07)
LAMP_OFF = (0x33, 0x26, 0x28)

KNOB_LIGHT = (0xF2, 0xED, 0xE6)
KNOB_DARK = (0x62, 0x5A, 0x4C)
POINTER = (0x1A, 0x0A, 0x0C)

LABEL = (0xE6, 0xDC, 0xDC)
VALUE = (0xB8, 0xA8, 0xA8)

# .ua-status: left 48, right 24, top 40, 10px/12px padding, two 22px rows and
# the 2px + 18px glitch row.
WELL_X0, WELL_X1 = 48, W - 24
WELL_Y0 = 40
WELL_Y1 = WELL_Y0 + 10 + 22 * 2 + 2 + 18 + 10
READOUT = (0x8C, 0x80, 0x80)
GLITCH = (0x6A, 0x5E, 0x60)

# .mod-control-group top 150; the 60px cap is centred in the row.
KNOB_CY = 150 + 30
KNOB_R = 30
# The default of 10 ms on a 5..100 range, over mod-ui's 270 degree sweep.
KNOB_ANGLE = -135 + 270 * (10 - 5) / (100 - 5)
KNOB_VALUE = "10 ms"


def lerp(a, b, t):
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def body_gradient(draw, w, h):
    """Vertical three-stop gradient, matching the CSS 0% / 46% / 100% stops."""
    for y in range(h):
        t = y / (h - 1)
        if t < 0.46:
            colour = lerp(BODY_TOP, BODY_MID, t / 0.46)
        else:
            colour = lerp(BODY_MID, BODY_BOT, (t - 0.46) / 0.54)
        draw.line([(0, y), (w, y)], fill=colour)


def rounded_mask(w, h, radius):
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, w - 1, h - 1], radius, fill=255)
    return mask


def font(size, bold=False):
    """Best-effort system font. Falls back to PIL's bitmap font, which is ugly
    but keeps the script working on a machine with no DejaVu installed."""
    names = (
        ["DejaVuSans-Bold.ttf", "LiberationSans-Bold.ttf"]
        if bold
        else ["DejaVuSans.ttf", "LiberationSans-Regular.ttf"]
    )
    for name in names:
        for root in ("/usr/share/fonts/truetype/dejavu", "/usr/share/fonts/truetype/liberation",
                     "/usr/share/fonts/TTF", "/usr/share/fonts"):
            path = os.path.join(root, name)
            if os.path.exists(path):
                return ImageFont.truetype(path, size)
    try:
        return ImageFont.truetype(names[0], size)
    except OSError:
        return ImageFont.load_default()


def centred(draw, y, text, fnt, fill, w):
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text(((w - (box[2] - box[0])) / 2 - box[0], y), text, font=fnt, fill=fill)


def status_well(draw):
    """The recessed panel with one unlit lamp and readout per bus. Drawn in the
    no-device state, which is what the face shows before the first status
    arrives - a screenshot claiming a running interface would be claiming
    hardware."""
    x0, x1 = WELL_X0 * SS, WELL_X1 * SS
    y0, y1 = WELL_Y0 * SS, WELL_Y1 * SS
    for i in range(round(y1 - y0)):
        colour = lerp(WELL_TOP, WELL_BOT, i / max(1, round(y1 - y0) - 1))
        draw.rectangle([x0, y0 + i, x1, y0 + i + 1], fill=colour)
    draw.rounded_rectangle([x0, y0, x1, y1], 8 * SS, outline=BODY_MID, width=3 * SS)

    label_font = font(12 * SS, bold=True)
    for row, text in enumerate(("AUX 1", "AUX 2")):
        cy = (WELL_Y0 + 10 + 22 * row + 11) * SS
        lx = (WELL_X0 + 12 + 5.5) * SS
        r = 5.5 * SS
        draw.ellipse([lx - r, cy - r, lx + r, cy + r], fill=LAMP_OFF)
        box = draw.textbbox((0, 0), text, font=label_font)
        draw.text((lx + r + 10 * SS - box[0], cy - (box[3] - box[1]) / 2 - box[1]),
                  text, font=label_font, fill=LABEL)
        right(draw, (WELL_X1 - 12) * SS, cy, "no device", font(11 * SS), READOUT)

    gy = (WELL_Y0 + 10 + 22 * 2 + 2 + 9) * SS
    right(draw, (WELL_X1 - 12) * SS, gy, "0 glitches", font(10 * SS), GLITCH)


def right(draw, x, cy, text, fnt, fill):
    """Right-aligned at x, vertically centred on cy, as .ua-readout floats."""
    box = draw.textbbox((0, 0), text, font=fnt)
    draw.text((x - box[2], cy - (box[3] - box[1]) / 2 - box[1]), text, font=fnt, fill=fill)


def knob(draw, cx, cy, r, angle_deg):
    """Cream cap with a pointer, matching .mod-knob-image + .mod-knob-pointer."""
    draw.ellipse([cx - r, cy - r + 2 * SS, cx + r, cy + r + 2 * SS], fill=(0x18, 0x08, 0x0A))
    for i in range(r, 0, -1):
        t = 1 - (i / r)
        draw.ellipse(
            [cx - i, cy - i, cx + i, cy + i],
            fill=lerp(KNOB_DARK, KNOB_LIGHT, t ** 0.7),
        )

    theta = math.radians(angle_deg - 90)
    x0 = cx + math.cos(theta) * (r * 0.30)
    y0 = cy + math.sin(theta) * (r * 0.30)
    x1 = cx + math.cos(theta) * (r * 0.82)
    y1 = cy + math.sin(theta) * (r * 0.82)
    draw.line([(x0, y0), (x1, y1)], fill=POINTER, width=max(1, round(3 * SS / 2)))


def render(label):
    w, h = W * SS, H * SS
    img = Image.new("RGB", (w, h), BODY_BOT)
    draw = ImageDraw.Draw(img)

    body_gradient(draw, w, h)

    # Corner screws
    for x in (18 * SS, w - 18 * SS):
        for y in (16 * SS, h - 16 * SS):
            draw.ellipse([x - 4 * SS, y - 4 * SS, x + 4 * SS, y + 4 * SS], fill=SCREW)

    status_well(draw)

    knob(draw, w / 2, KNOB_CY * SS, KNOB_R * SS, KNOB_ANGLE)
    title_y = KNOB_CY + KNOB_R + 6
    centred(draw, title_y * SS, "LATENCY", font(10 * SS, bold=True), LABEL, w)
    centred(draw, (title_y + 13) * SS, KNOB_VALUE, font(10 * SS), VALUE, w)

    # Brand plate. Unspaced: "LOOPERLATIVE" is twelve characters, and tracking it
    # the way a six-character brand can be would overrun a 230px pedal.
    brand = font(15 * SS, bold=True)
    text = "LOOPERLATIVE"
    box = draw.textbbox((0, 0), text, font=brand)
    tw, th = box[2] - box[0], box[3] - box[1]
    bx, by = (w - tw) / 2, 314 * SS
    draw.rounded_rectangle(
        [bx - 11 * SS, by - 5 * SS, bx + tw + 11 * SS, by + th + 8 * SS],
        9 * SS, outline=(0xC0, 0xA8, 0xA8), width=2 * SS,
    )
    draw.text((bx - box[0], by - box[1]), text, font=brand, fill=(0xE4, 0xD4, 0xD4))

    # Bypass light, lit
    draw.ellipse([w / 2 - 7 * SS, 353 * SS, w / 2 + 7 * SS, 367 * SS], fill=(0xE8, 0x3B, 0x3B))
    draw.ellipse([w / 2 - 3 * SS, 356 * SS, w / 2 + 3 * SS, 362 * SS], fill=(0xFF, 0xB0, 0xB0))

    # Footswitch: CSS puts it at bottom:96px, height 66, so its centre is
    # H - 96 - 33.
    fx, fy, fr = w / 2, (H - 96 - 33) * SS, 33 * SS
    draw.ellipse([fx - fr, fy - fr, fx + fr, fy + fr], fill=(0x16, 0x10, 0x12))
    draw.ellipse([fx - fr + 5 * SS, fy - fr + 4 * SS, fx + fr - 5 * SS, fy + fr - 6 * SS],
                 fill=(0x9E, 0x96, 0x96))
    draw.ellipse([fx - fr + 11 * SS, fy - fr + 9 * SS, fx + fr - 11 * SS, fy + fr - 13 * SS],
                 fill=(0xD6, 0xCE, 0xCE))

    centred(draw, 456 * SS, label, font(20 * SS), (0xF7, 0xF3, 0xEF), w)

    img = img.resize((W, H), Image.LANCZOS)
    img = img.convert("RGBA")
    img.putalpha(rounded_mask(W, H, 16))
    return img


# slug -> the name drawn on the pedal. The slug matches the filenames in
# modgui.ttl; change one, change both.
VARIANTS = (
    ("usb-aux", "USB Aux Out"),
)


def main():
    os.makedirs(OUT, exist_ok=True)

    for slug, label in VARIANTS:
        shot = render(label)

        screenshot = os.path.join(OUT, "screenshot-%s.png" % slug)
        thumbnail = os.path.join(OUT, "thumbnail-%s.png" % slug)

        shot.save(screenshot)
        # 64px tall, same aspect - the size mod-ui's own default thumbnail uses.
        shot.resize((round(W * 64 / H), 64), Image.LANCZOS).save(thumbnail)

        for path in (screenshot, thumbnail):
            print("  wrote %s (%d bytes)"
                  % (os.path.relpath(path, HERE), os.path.getsize(path)))


if __name__ == "__main__":
    main()
