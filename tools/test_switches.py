"""Regression tests for the PAL executable. Run from the repository root."""
import struct
import unittest
from pathlib import Path

import lift


class SwitchTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        xbe = Path("game/default.xbe")
        if not xbe.is_file():
            xbe = Path("Sega GT Online (Europe)/default.xbe")
        cls.base, cls.img, _, cls.text, _ = lift.load(str(xbe), "analysis/functions.json")

    def test_race_callback_after_table(self):
        self.assertTrue(lift.prologue_at(self.img, self.base, 0x1252B0))

    def test_career_callback_after_table(self):
        target = struct.unpack_from("<I", self.img, 0xC5E95 - self.base)[0]
        self.assertEqual(target, 0xC0FC0)
        self.assertTrue(lift.prologue_at(self.img, self.base, target))
        self.assertFalse(lift.prologue_at(self.img, self.base, target - 4))

    def test_guest_tables(self):
        # start of block, indirect jump, table address, number of slots
        cases = [
            (0x8B8BD, 0x8B8CC, 0x8CCD4, 11),     # cmp ecx, edx
            (0xA81E1, 0xA81F1, 0xA9368, 10),    # cmp eax, edi
            (0x1218CC, 0x1218D8, 0x12198C, 5),  # global byte, not an index table
            (0x2125A0, 0x2125D7, 0x212A78, 26), # unrelated cmp before jmp
            (0x2640EA, 0x2640FB, 0x2647DF, 12), # push immediate / pop ecx
        ]
        for start, jump, table, count in cases:
            with self.subTest(jump=hex(jump)):
                data = self.img[start-self.base:jump-self.base+7]
                code = {i.address: i for i in lift.md.disasm(data, start)}
                targets = lift.resolve_switch_local(code, code[jump], self.img,
                                                    self.base, self.text, start)
                expected = struct.unpack_from(f"<{count}I", self.img, table-self.base)
                self.assertEqual(targets, list(expected))


if __name__ == "__main__":
    unittest.main()
