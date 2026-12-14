"""Original DualSense prompt shapes for the supported game build's controller textures."""
import math
from pathlib import Path

# Fingerprints cover the full, unpadded top mip in linear BC7 order.
BUTTONS = (
    ("Cross",144,0x78e0b56065baf7bf), ("Circle",144,0x27b68bc73e3e0b5b),
    ("Square",144,0x3019bfbe7eb02af2), ("Triangle",144,0x244b7189fdd8ef98),
    ("L1",176,0xf0f2fd66bdc97365), ("R1",176,0x4b9ba6c8da2c718e),
    ("L2",176,0x4d8a60953abb7b54), ("R2",176,0x75d408d84946915b),
    ("L3",144,0xde033a7dc5b681fa), ("R3",144,0xa6ce123a0ca1790d),
    ("Options",144,0x43eab8206d0dad0f), ("Touchpad",144,0x5fccb6bb95108e1c),
)
# The game uses three directional-pad variants in its controller layouts.
D_PAD = (
    ("DpadUp", 144, 144, 0x703e093e4c983f07),
    ("DpadUp", 152, 152, 0xa81df1ec7d006bd5),
    ("DpadUp", 152, 152, 0xc51334e4dbf72856),
    ("DpadRight", 144, 144, 0x704689fe9f05f50),
    ("DpadRight", 152, 152, 0x1e5868655a39dfee),
    ("DpadRight", 152, 152, 0x4a2543851d4b1117),
    ("DpadDown", 144, 144, 0x8daeaf145a0c5219),
    ("DpadDown", 152, 152, 0x3bfe5fc7209f69c9),
    ("DpadDown", 152, 152, 0x506afbeba07a441b),
    ("DpadLeft", 144, 144, 0xe7107cdc1e876c5f),
    ("DpadLeft", 152, 152, 0x6163ad36b040c783),
    ("DpadLeft", 152, 152, 0x96bede9b53bbc474),
)
PROMPTS = tuple((name, width, 144, value) for name, width, value in BUTTONS) + D_PAD

LETTERS = {
    "L": ((0,0,0,1),(0,1,1,1)),
    "R": ((0,1,0,0),(0,0,.65,0),(.65,0,1,.2),(1,.2,1,.36),(1,.36,.65,.52),(.65,.52,0,.52),(.45,.52,1,1)),
    "1": ((.16,.23,.57,0),(.57,0,.57,1),(.12,1,.96,1)),
    "2": ((0,.20,.22,0),(.22,0,.75,0),(.75,0,1,.22),(1,.22,.93,.4),(.93,.4,0,1),(0,1,1,1)),
    "3": ((0,.08,.26,0),(.26,0,.75,0),(.75,0,1,.20),(1,.2,.75,.48),(.75,.48,.28,.48),(.75,.48,1,.72),(1,.72,.94,.88),(.94,.88,.72,1),(.72,1,.2,1),(.2,1,0,.91)),
}

def strokes(name):
    if name == "Cross":
        return [(-.19,-.19,.19,.19),(-.19,.19,.19,-.19)]
    if name == "Triangle":
        return [(0,-.235,-.235,.175),(-.235,.175,.235,.175),(.235,.175,0,-.235)]
    if name == "Options":
        return [(-.20,y,.20,y) for y in (-.125,0,.125)]
    if name in ("Circle","Square","Touchpad"):
        return []
    return [(start+x*.166,-.192+y*.384,start+xx*.166,-.192+yy*.384)
            for char,start in zip(name,(-.245,.075)) for x,y,xx,yy in LETTERS[char]]

def coverage(distance, pixel):
    return max(0.0,min(1.0,.5+distance/pixel))

def rounded_box(x,y,half_w,half_h,r):
    dx=abs(x)-half_w+r
    dy=abs(y)-half_h+r
    return math.hypot(max(dx,0),max(dy,0))+min(max(dx,dy),0)-r

def dpad_mask(name, size):
    direction = name.removeprefix("Dpad")
    edge = 1 / size
    pixels = bytearray()
    for iy in range(size):
        y = (iy + 0.5) / size - 0.5
        for ix in range(size):
            x = (ix + 0.5) / size - 0.5
            # Each of the four separate DualSense keys tapers toward the centre.
            # Fill the selected key and outline the other three.
            result = 0.0
            for key, sideways, outward in (("Up", x, -y), ("Right", y, x),
                                           ("Down", -x, y), ("Left", -y, -x)):
                body = max(rounded_box(sideways, outward - .26, .128, .205, .032),
                           (.045 + abs(sideways) * .58 - outward) / 1.156)
                if key == direction:
                    # Small arrow cut into the selected key, pointing outward.
                    cut = min(outward - .245, (.352 - outward) * .78 - abs(sideways))
                    ink = coverage(-body, edge) * (1 - coverage(cut, edge))
                else:
                    ink = coverage(min(-body, body + .034), edge)
                result = max(result, ink)
            pixels.append(round(255 * result))
    return pixels


def make_mask(name,width,height=144):
    if name.startswith("Dpad"):
        return dpad_mask(name, height)
    lines=[(x,y,xx-x,yy-y,(xx-x)**2+(yy-y)**2) for x,y,xx,yy in strokes(name)]
    rounded=name in ("L1","R1","L2","R2","Touchpad")
    pixels=bytearray()
    for iy in range(height):
        y=(iy+.5-height/2)/height
        for ix in range(width):
            x=(ix+.5-width/2)/height
            outer=rounded_box(x,y,width/height*.475,.408,.144) if rounded else math.hypot(x,y)-.478
            fill=coverage(-outer,1/height)
            if fill:
                if name=="Circle":
                    void=.040-abs(math.hypot(x,y)-.195)
                elif name=="Square":
                    void=.039-abs(max(abs(x),abs(y))-.187)
                elif name=="Touchpad":
                    void=.020-abs(rounded_box(x,y,.301,.155,.034))
                    if abs(y-.093)<.015 and abs(x)<.22: void=max(void,.015-abs(y-.093))
                else:
                    distance=1.0
                    for ax,ay,dx,dy,length2 in lines:
                        t=min(1,max(0,((x-ax)*dx+(y-ay)*dy)/length2))
                        distance=min(distance,math.hypot(x-ax-t*dx,y-ay-t*dy))
                    stroke = .042 if name in ("Cross","Triangle","Options") else .034
                    void=stroke-distance
                fill*=1-coverage(void,1/height)
            pixels.append(round(255*fill))
    return pixels

# The game tints the RGB coverage, and other UI passes also use alpha.
# The texture is sRGB, so the two masks need independent interpolation.
BC7_WEIGHTS = (0, 21, 43, 64)


def srgb_coverage(value):
    linear = value / 255
    encoded = 12.92 * linear if linear <= 0.0031308 else 1.055 * linear ** (1 / 2.4) - 0.055
    return round(encoded * 255)


SRGB_COVERAGE = tuple(srgb_coverage(value) for value in range(256))


def mask_plane(values, rgb):
    low, high = min(values), max(values)
    if rgb:
        low, high = round(low * 127 / 255), round(high * 127 / 255)
        first, last = (low << 1) | (low >> 6), (high << 1) | (high >> 6)
    else:
        first, last = low, high
    levels = [(first * (64 - w) + last * w + 32) >> 6 for w in BC7_WEIGHTS]
    indices = [min(range(4), key=lambda i: abs(levels[i] - value)) for value in values]
    # Mode 5 omits the high bit of the first index in each plane.
    if indices[0] >= 2:
        low, high = high, low
        indices = [3 - index for index in indices]
    selectors = indices[0]
    for i, index in enumerate(indices[1:]):
        selectors |= index << (1 + 2 * i)
    return low, high, selectors


def bc7_mask(block):
    color_low, color_high, colors = mask_plane([SRGB_COVERAGE[v] for v in block], rgb=True)
    alpha_low, alpha_high, alphas = mask_plane(block, rgb=False)
    bits = 1 << 5
    for channel in range(3):
        bits |= color_low << (8 + 14 * channel)
        bits |= color_high << (15 + 14 * channel)
    bits |= alpha_low << 50
    bits |= alpha_high << 58
    bits |= colors << 66
    bits |= alphas << 97
    return bits.to_bytes(16, "little")


def encode_chain(name,width,height=144):
    src=make_mask(name,width,height)
    out=bytearray()
    cache={}
    for level in range(8):
        w,h=max(1,width>>level),max(1,height>>level)
        mask=src
        if level:
            mask=bytearray()
            for y in range(h):
                y0,y1=y*height//h,(y+1)*height//h
                for x in range(w):
                    x0,x1=x*width//w,(x+1)*width//w
                    total=sum(sum(src[yy*width+x0:yy*width+x1]) for yy in range(y0,y1))
                    mask.append(round(total/((x1-x0)*(y1-y0))))
        for y in range(0,h,4):
            for x in range(0,w,4):
                block=bytes(mask[min(y+iy,h-1)*w+min(x+ix,w-1)] for iy in range(4) for ix in range(4))
                if block not in cache:cache[block]=bc7_mask(block)
                out+=cache[block]
    return out

def write_prompt_header(dest: Path):
    if dest.exists() and dest.stat().st_mtime_ns>=Path(__file__).stat().st_mtime_ns:
        return
    output = [
        "#pragma once", "#include <cstddef>", "#include <cstdint>",
        "struct SarPromptImage { const char* label; unsigned width, height; uint64_t hash; const uint8_t* pixels; size_t bytes; };",
    ]
    for name, width, height in dict.fromkeys((n, w, h) for n, w, h, _ in PROMPTS):
        pixels = encode_chain(name, width, height)
        symbol = f"prompt_{name}_{width}x{height}"
        output.append(f"static constexpr uint8_t {symbol}[] = {{")
        for i in range(0, len(pixels), 32):
            output.append(",".join(map(str, pixels[i:i + 32])) + ",")
        output.append("};")
    output.append("static constexpr SarPromptImage sar_prompt_images[] = {")
    for name, width, height, fingerprint in PROMPTS:
        symbol = f"prompt_{name}_{width}x{height}"
        output.append(f'{{"{name}",{width},{height},0x{fingerprint:016x}ull,{symbol},sizeof({symbol})}},')
    output.append("};")
    dest.write_text("\n".join(output) + "\n")
