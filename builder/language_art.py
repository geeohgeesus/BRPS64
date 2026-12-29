"""BRPS64's first-launch UI assets, rasterized once by the artwork build.

Positions are in the 1080p design space. The PS5 renders the selection and
scrolls the same seven rows at every output resolution. No runtime fonts.
"""
from __future__ import annotations

import re
import struct
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFont

from builder.artwork import ASSETS, orbital_background

# Keep this in the same order as br_languages. The builder checks it below.
# The last column is the name in the Follow PS5 row.
LANGUAGES = (
    ("auto", "Follow PS5", "", ""),
    ("ja", "日本語", "Japanese", "Japanese"),
    ("en-US", "English", "United States", "English (US)"),
    ("en-GB", "English", "United Kingdom", "English (UK)"),
    ("fr", "Français", "France", "Français (FR)"),
    ("fr-CA", "Français", "Canada", "Français (CA)"),
    ("de", "Deutsch", "German", "Deutsch"),
    ("it", "Italiano", "Italian", "Italiano"),
    ("es", "Español", "España", "Español (ES)"),
    ("es-419", "Español", "Latinoamérica", "Español (LatAm)"),
    ("nl", "Nederlands", "Dutch", "Nederlands"),
    ("pt", "Português", "Portugal", "Português (PT)"),
    ("pt-BR", "Português", "Brasil", "Português (BR)"),
    ("ru", "Русский", "Russian", "Russian"),
    ("ko", "한국어", "Korean", "Korean"),
    ("zh-Hans", "简体中文", "Simplified Chinese", "Chinese (Simplified)"),
    ("zh-Hant", "繁體中文", "Traditional Chinese", "Chinese (Traditional)"),
)
SIZE = (1920, 1080)
PAPER, GOLD = "#eef6ff", "#ffcf90"
TYPE = ASSETS / "type"
LABELS = TYPE / "language"
# These five complete words are kept as raster labels because Barlow does
# not include their scripts. Only the finished artwork ships with the game.
LOCAL_TYPE = {
    "ja": ("YuGothB.ttc", 39), "ru": ("NotoSans-BoldItalic.ttf", 40),
    "ko": ("malgunbd.ttf", 39), "zh-Hans": ("msyhbd.ttc", 38),
    "zh-Hant": ("msjhbd.ttc", 38),
}


def font(size):
    return ImageFont.truetype(str(TYPE / "BarlowSemiCondensed-BoldItalic.ttf"), size)


def lettering(text, face):
    left, top, right, bottom = face.getbbox(text)
    image = Image.new("L", (right - left + 4, bottom - top + 4))
    ImageDraw.Draw(image).text((2 - left, 2 - top), text, font=face, fill=255)
    return image.crop(image.getbbox())


def render_native_labels(font_folder: Path):
    """Optional authoring step for the non-Latin labels on a Windows workstation."""
    LABELS.mkdir(exist_ok=True)
    for key, name, _, _ in LANGUAGES:
        if key in LOCAL_TYPE:
            filename, size = LOCAL_TYPE[key]
            face = ImageFont.truetype(str(font_folder / filename), size)
            label = lettering(name, face)
            if key != "ru":
                label = label.transform((label.width + 9, label.height), Image.Transform.AFFINE,
                                        (1, .14, -7, 0, 1, 0), Image.Resampling.BICUBIC)
            label.crop(label.getbbox()).save(LABELS / (key + ".png"))


def place(image, mask, x, y, color):
    image.paste(color, (x, y - mask.height // 2, x + mask.width, y - mask.height // 2 + mask.height), mask)


def background():
    view = orbital_background(SIZE)
    # A horizontal falloff keeps the sunrise, flights and stars unobstructed.
    opacity = Image.new("L", (SIZE[0], 1))
    opacity.putdata([round(238 * (1 - t*t*(3 - 2*t))) for x in range(SIZE[0])
                     for t in [max(0, min(1, (x - 705) / 398))]])
    view.paste((3, 12, 26), (0, 0, *SIZE), opacity.resize(SIZE))
    # The Home emblem and two-tone loading wordmark share the clear sky.
    size = 374
    with Image.open(ASSETS / "barrel-roll-ship.png") as icon:
        emblem = icon.convert("RGB").resize((size, size), Image.Resampling.LANCZOS)
    fade = Image.new("L", emblem.size)
    # Keep the ship and wingtip wakes above the wordmark. Fade out the
    # icon's own horizon so the full-screen sky shows through.
    def coverage(x, y):
        edge = min(x, size-x, y, size*.89-y-.50*x, 283-y)
        return round(255 * min(1, max(0, edge / 23)))
    fade.putdata([coverage(x,y) for y in range(size) for x in range(size)])
    x, y = 1243, 13
    original = view.crop((x, y, x + size, y + size))
    luminance = emblem.convert("L").point(lambda p: min(255, max(0, (p-14)*5)))
    view.paste(ImageChops.screen(original, emblem), (x, y), ImageChops.multiply(fade, luminance))
    draw = ImageDraw.Draw(view)
    face = font(102)
    x = round(1370 - draw.textlength("BarrelRollPS64", font=face) / 2)
    draw.text((x, 372), "BarrelRoll", font=face, anchor="ls", fill=PAPER)
    draw.text((x + draw.textlength("BarrelRoll", font=face), 372), "PS64",
              font=face, anchor="ls", fill=GOLD)
    for i, color in enumerate(("#ffca83", "#b27945")):
        x = 120 + i * 18
        draw.polygon([(x, 199), (x + 10, 181), (x + 21, 181), (x + 11, 199)], fill=color)
    for x in range(170, 806):
        t = (x-170)/636
        draw.line((x, 189, x, 190), fill=(int(94-70*t), int(181-125*t), int(255-159*t)))
    draw.line((117, 874, 805, 874), fill="#3c5979", width=2)
    return view.convert("RGBA")


def focus():
    # Swept leading edge and two stripes, following the gold streak in the Home icon.
    w, h, scale = 710, 78, 3
    shape = Image.new("RGBA", (w*scale, h*scale))
    d = ImageDraw.Draw(shape)
    def poly(points, color):
        d.polygon([(int(x*scale), int(y*scale)) for x, y in points], fill=color)
    def strip(start, end, color):
        poly([(start+18,0), (end+18,0), (end,h), (start,h)], color)
    strip(0, 6, "#ffe5b2")
    strip(12, 664, "#ffcb84")
    strip(670, 679, "#ffce8b")
    strip(685, 689, "#fff0c4")
    poly([(30,0), (682,0), (681,2), (30,2)], "#fff4d2")
    poly([(34,24), (61,39), (34,54), (42,39)], "#1b3047")
    return shape.resize((w,h),Image.Resampling.LANCZOS)


def prompts(kind):
    strip = Image.new("RGBA", (748, 92))
    def button(x, kind, title):
        badge = Image.new("RGBA", (132,132))
        d = ImageDraw.Draw(badge)
        if kind == "pad":
            for i in range(4):
                d = ImageDraw.Draw(badge)
                d.polygon([(46,6),(86,6),(86,41),(66,57),(46,41)], fill=PAPER)
                badge = badge.transpose(Image.Transpose.ROTATE_90)
        else:
            d.ellipse((5,5,127,127), fill=PAPER)
            if kind == "cross":
                for a,b in [(41,91),(91,41)]:
                    d.line((a,41,b,91),fill="#071528",width=11)
            else:
                d.ellipse((32,32,100,100),outline="#071528",width=11)
        strip.alpha_composite(badge.resize((44,44),Image.Resampling.LANCZOS),(x,24))
        place(strip, lettering(title, font(36)), x+56, 46, PAPER)
    if kind == "cancel":
        button(0, "circle", "Hold 2s to cancel")
    elif kind == "retry":
        button(0, "cross", "Try again")
    elif kind in ("older", "fallback"):
        button(0, "cross", "Rebuild" if kind == "older" else "Try again")
        button(246, "circle", "Use previous controls")
    elif kind:
        place(strip, lettering("Couldn’t save", font(36)), 0, 46, GOLD)
        button(250, "cross", "Retry")
        button(458, "circle", "Use once")
    else:
        button(0, "pad", "Choose")
        button(225, "cross", "Confirm")
        button(467, "circle", "Reset")
    return strip


def write_language_art(path: Path):
    """Emit offsets, BGRA layers and single-channel type masks for language_screen.hpp."""
    code = (ASSETS.parent / "runtime/src/game_language.c").read_text(encoding="utf8")
    if re.findall(r'\{\s*"([^"]+)"\s*,\s*"', code) != [row[0] for row in LANGUAGES]:
        raise ValueError("Language artwork order differs from the game language table")
    sprites = []
    data = bytearray()
    def add(im, x=0, y=0):
        rect = im.getbbox()
        if not rect:
            sprites.append((0,0,0,0,0))
            return
        im = im.crop(rect)
        x, y = x+rect[0], y+rect[1]
        if not (0 <= x < x + im.width <= SIZE[0] and 0 <= y < y + im.height <= SIZE[1]):
            raise ValueError("Language artwork exceeds display bounds")
        sprites.append((len(data), x, y, im.width, im.height))
        data.extend(im.tobytes("raw","BGRA") if im.mode == "RGBA" else im.tobytes())
        data.extend(bytes(-len(data) % 4))

    add(background())
    add(focus(), 96, 221)
    add(prompts(False), 120, 897)
    add(prompts(True), 120, 897)
    for index, (code, main, detail, auto) in enumerate(LANGUAGES):
        if code in LOCAL_TYPE:
            with Image.open(LABELS / (code + ".png")) as pic:
                label = pic.convert("L")
        else:
            label = lettering(main, font(46))
        add(label, 174, 260-label.height//2)
        for is_system, name in enumerate((detail, auto)):
            if not name:
                add(Image.new("L", (1,1)))
                continue
            if is_system and code in LOCAL_TYPE:
                text = label.resize((round(label.width*.75),round(label.height*.75)), Image.Resampling.LANCZOS)
            else:
                text = lettering(name, font(33))
            if 740-text.width < 174 + max(label.width, 211) + 20:
                raise ValueError(f"Language labels overlap for {code}")
            add(text, 740-text.width, 260-text.height//2)
        counter = lettering(f"{index+1:02}", font(41))
        add(counter, 702-counter.width, 132-counter.height//2)
    suffix = lettering("/  17", font(33))
    add(suffix, 719, 132-suffix.height//2)
    # Shared setup and loading art. Keep the headings and controls as shaped
    # words. Only status lines, percentages and diagnostic text need glyphs.
    def centered(text, size, x, y):
        label = lettering(text, font(size))
        add(label, x, y - label.height//2)
    for title in ("Game Language", "Game Setup", "Loading Game", "Game Files",
                  "Setup Stopped", "Update Settings", "Launch Failed", "Build Paused"):
        label = lettering(title, font(73))
        if label.width > 534:
            raise ValueError(f"Title too wide for setup: {title}")
        add(label, 116, 128 - label.height//2)
    for label in ("Verify game files", "Build game code", "Compile shaders", "Link game",
                  "Read game code", "Index game files", "Load modules", "Start engine"):
        centered(label, 46, 174, 260)
    centered("/  04", 33, 719, 132)
    check = Image.new("L", (96, 96))
    ImageDraw.Draw(check).line([(8,46), (36,74), (89,19)], fill=255, width=13, joint="curve")
    add(check.resize((32,32), Image.Resampling.LANCZOS), 709, 244)
    for kind in ("cancel", "retry", "older", "fallback"):
        add(prompts(kind), 120, 897)

    # The glyph metrics use signed bearings and an advance in pixels.
    metrics = []
    face = font(36)
    for c in map(chr, range(32,127)):
        left, top, right, bottom = face.getbbox(c, anchor="ls")
        glyph = Image.new("L", (right-left, bottom-top))
        if glyph.height:
            ImageDraw.Draw(glyph).text((-left,-top), c, anchor="ls", font=face, fill=255)
        metrics.append((len(data), glyph.width, glyph.height, left, top, round(face.getlength(c))))
        data.extend(glyph.tobytes())
        data.extend(bytes(-len(data) % 4))
    with path.open("wb") as out:
        for entry in sprites:
            out.write(struct.pack("<I4H", *entry))
        for glyph in metrics:
            out.write(struct.pack("<IHHbbH", *glyph))
        out.write(data)
