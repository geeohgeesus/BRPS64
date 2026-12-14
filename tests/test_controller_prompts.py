import unittest

from builder.controller_prompts import BUTTONS, D_PAD, PROMPTS, SRGB_COVERAGE, bc7_mask, encode_chain, make_mask


def decode_mask(block):
    bits = int.from_bytes(block, "little")
    if bits & 0xff != 0x20:
        raise ValueError("Expected BC7 mode 5 with no channel rotation")
    planes = []
    for channel in range(4):
        if channel < 3:
            endpoints = [(bits >> (8 + 14 * channel + 7 * i)) & 127 for i in (0, 1)]
            endpoints = [(x << 1) | (x >> 6) for x in endpoints]
            offset = 66
        else:
            endpoints = [(bits >> (50 + 8 * i)) & 255 for i in (0, 1)]
            offset = 97
        lo, hi = endpoints
        palette = [((64 - w) * lo + w * hi + 32) >> 6 for w in (0, 21, 43, 64)]
        indices = [(bits >> offset) & 1]
        indices.extend((bits >> (offset + 1 + 2 * i)) & 3 for i in range(15))
        planes.append([palette[i] for i in indices])
    return list(zip(*planes))


class ControllerPromptTests(unittest.TestCase):
    def test_color_and_alpha_coverage_with_either_anchor(self):
        for values in (list(range(0, 256, 17)), list(range(255, -1, -17)),
                       [0, 44, 200, 255] * 4, [200, 130, 44, 255] * 4):
            decoded = decode_mask(bc7_mask(values))
            for value, (red, green, blue, alpha) in zip(values, decoded):
                self.assertEqual((green, blue), (red, red))
                self.assertLessEqual(abs(red - SRGB_COVERAGE[value]), 45)
                self.assertLessEqual(abs(alpha - value), 43)
                if value in (0, 255):
                    self.assertEqual((red, alpha), (value, value))

    def test_game_tint_sees_each_button_silhouette_at_menu_size(self):
        self.assertEqual(len(BUTTONS), 12)
        self.assertEqual(len({entry[2] for entry in BUTTONS}), len(BUTTONS))
        masks = set()
        for name, width, _ in BUTTONS:
            with self.subTest(name=name):
                chain = encode_chain(name, width)
                offset = 0
                for level in range(8):
                    w, h = max(1, width >> level), max(1, 144 >> level)
                    row = (w + 3) // 4
                    size = row * ((h + 3) // 4) * 16
                    if level == 3:  # Title prompts are roughly 18 pixels high.
                        def sample(x, y):
                            at = offset + ((y // 4) * row + x // 4) * 16
                            return decode_mask(chain[at:at + 16])[(y % 4) * 4 + x % 4]
                        self.assertEqual(sample(0, 0), (0, 0, 0, 0))
                        red = bytes(sample(x, y)[0] for y in range(h) for x in range(w))
                        self.assertGreater(red.count(255), 20)
                        self.assertGreater(red.count(0), 15)
                        if name == "Cross":
                            self.assertLess(sample(w // 2, h // 2)[0], 100)
                        masks.add(red)
                    offset += size
                self.assertEqual(len(chain), offset)
        self.assertEqual(len(masks), len(BUTTONS))


    def test_directional_pad_points_to_each_physical_button(self):
        self.assertEqual(len({key for _, _, _, key in PROMPTS}), len(PROMPTS))
        directions = dict(Up=(0, -1), Right=(1, 0), Down=(0, 1), Left=(-1, 0))
        for name, size, height in {(n, w, h) for n, w, h, _ in D_PAD}:
            with self.subTest(name=name, size=size):
                self.assertEqual(size, height)
                mask = make_mask(name, size, height)
                for direction, (dx, dy) in directions.items():
                    # Centre of each key, below its arrow cutout.
                    x = int(size * (.5 + .205 * dx))
                    y = int(size * (.5 + .205 * dy))
                    self.assertEqual(mask[y * size + x], 255 if name == "Dpad" + direction else 0)
                self.assertEqual(mask[(size // 2) * size + size // 2], 0)
