"""Prepare the original BRPS64 artwork for Home and the in-game loading screen."""

from __future__ import annotations

import struct
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from PIL import Image

ASSETS = Path(__file__).resolve().parents[1] / "artwork"


def write_icon(path: Path, size: int = 512) -> None:
    from PIL import Image, ImageOps

    with Image.open(ASSETS / "barrel-roll-stars.png") as source:
        icon = ImageOps.fit(source.convert("RGB"), (size, size), Image.Resampling.LANCZOS)
        icon.save(path, format="PNG")


def orbital_background(size: tuple[int, int]) -> Image.Image:
    from PIL import Image, ImageOps

    with Image.open(ASSETS / "orbital-dawn.png") as source:
        return ImageOps.fit(source.convert("RGB"), size, Image.Resampling.LANCZOS)


def write_home_backgrounds(directory: Path, width: int, height: int) -> None:
    from ispc_texcomp import BC7EncSettings, RGBASurface, compress_blocks_bc7

    header = dds_header(width, height)
    rgba = orbital_background((width, height)).convert("RGBA")
    surface = RGBASurface(rgba.tobytes(), width, height)
    blocks = compress_blocks_bc7(surface, BC7EncSettings.from_profile("basic"))
    if len(blocks) != width * height:
        raise ValueError("The BC7 cover has an unexpected byte count")
    for name in ("pic0.dds", "pic1.dds"):
        with (directory / name).open("wb") as output:
            output.write(header)
            output.write(blocks)


def write_boot_image(path: Path) -> None:
    """Rasterize the wordmark once, at build time, on the same orbital artwork."""
    from PIL import Image, ImageDraw, ImageFont

    image = orbital_background((1920, 1080))
    draw = ImageDraw.Draw(image)
    font = ImageFont.truetype(str(ASSETS / "type/BarlowSemiCondensed-BoldItalic.ttf"), 148)
    name, suffix = "BarrelRoll", "PS64"
    name_width = draw.textlength(name, font=font)
    width = draw.textlength(name + suffix, font=font)
    start = round((image.width - width) / 2)
    draw.text((start, 292), name, anchor="ls", font=font, fill="#eef6ff")
    draw.text((start + name_width, 292), suffix, anchor="ls", font=font, fill="#ffcf90")
    canvas = image.resize((640, 360), Image.Resampling.LANCZOS).convert("RGBA")
    path.write_bytes(canvas.tobytes("raw", "BGRA"))


def bc7_solid(r: int, g: int, b: int) -> bytes:
    """One opaque BC7 mode-5 block. Alpha is independent of RGB."""
    bits = 1 << 5
    for channel, value in enumerate((r, g, b)):
        endpoint = value >> 1
        shift = 8 + 14 * channel
        bits |= endpoint << shift
        bits |= endpoint << (shift + 7)
    bits |= 255 << 50
    bits |= 255 << 58
    return bits.to_bytes(16, "little")


def dds_header(width: int, height: int) -> bytes:
    if width % 4 or height % 4 or width <= 0 or height <= 0:
        raise ValueError("BC7 dimensions must be positive multiples of 4")
    hdr = bytearray(148)
    hdr[0:4] = b"DDS "
    struct.pack_into("<7I", hdr, 4, 124, 0x00081007, height, width, width * height, 1, 1)
    struct.pack_into("<I", hdr, 4 + 18 * 4, 32)
    struct.pack_into("<I", hdr, 4 + 19 * 4, 4)
    hdr[4 + 20 * 4 : 4 + 21 * 4] = b"DX10"
    struct.pack_into("<I", hdr, 4 + 26 * 4, 0x1000)
    struct.pack_into("<5I", hdr, 128, 98, 3, 0, 1, 0)
    return bytes(hdr)


def write_solid_dds(path: Path, width: int, height: int, rgb: tuple[int, int, int]) -> None:
    block = bc7_solid(*rgb)
    blocks = (width // 4) * (height // 4)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as out:
        out.write(dds_header(width, height))
        chunk = block * 1024
        left = blocks
        while left:
            n = min(1024, left)
            out.write(chunk[: n * 16])
            left -= n
