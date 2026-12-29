"""Exercise the library switch resolver with synthetic x86 and no game data."""
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import lift


class SwitchBounds(unittest.TestCase):
    def resolve(self, prefix, count):
        # jmp [ecx*4+0x2000]. Data after the table is not a code address.
        code = bytes.fromhex(prefix + " ff 24 8d 00 20 00 00")
        instructions = {i.address: i for i in lift.md.disasm(code, 0x1000)}
        jump = instructions[max(instructions)]
        targets = [0x1100 + 4 * i for i in range(count)]
        image = struct.pack(f"<{count + 1}I", *targets, 0)
        with patch.object(lift, "LIFT_RANGES", [(0x1000, 0x1800)]):
            return lift.resolve_switch_local(instructions, jump, image, 0x2000,
                                             (0x1000, 0x1800), 0x1000)

    def test_flag_comparison_is_not_a_table_bound(self):
        # cmp [eax],5 / setne dl / dec edx / lea ecx,[eax-1]
        result = self.resolve("83 38 05 0f 95 c2 4a 8d 48 ff", 26)
        self.assertEqual(len(result), 26)
        self.assertEqual(result[11], 0x112c)

    def test_unsigned_bounds_before_adjacent_table(self):
        # cmp ecx,2 / ja or jae default
        self.assertEqual(len(self.resolve("83 f9 02 77 07", 8)), 3)
        self.assertEqual(len(self.resolve("83 f9 02 73 07", 8)), 2)


if __name__ == "__main__":
    unittest.main()
