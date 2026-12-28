"""Round-trip the optional LBP view measurements, including transition rows."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
from mk9_report import unpack


class LbpViews(unittest.TestCase):
    def test_roundtrip(self):
        for title in (2, 3):
            for tag in (0, 0x100, 0x800, 0x900, 0x1300, 0x1b00):
                if title == 2 and tag & 0x1000:
                    continue
                old = [0] * 568
                old[523] = title
                old[351] = 0x4e320000 | title | tag
                if tag & 0x800:
                    old[216:220] = [30, 20, 10, 0]
                if tag & 0x1000:
                    old[390:392] = [0x04030201, 0x07060569]
                base, extra = unpack(old)
                row = old[:]
                row[351] |= 0x2000
                row[388] = 1920 | (1080 << 12) | 0xfb000000
                row[389] = 1024 | (576 << 12) | 0xb2000000
                before = row[:]
                restored, detail = unpack(row)
                self.assertEqual(before, row)
                self.assertEqual(restored, base)
                self.assertEqual(detail["source_width"], 1920)
                self.assertEqual(detail["source_height"], 1080)
                self.assertEqual(detail["peak_majority_width"], 1024)
                self.assertEqual(detail["peak_majority_height"], 576)
                self.assertEqual(detail["smaller_frame_percent"], 50)
                self.assertTrue(detail["majority_varied"] and detail["source_varied"])
                self.assertTrue(detail["guest_multi_host_single"] and detail["host_msaa"])
                self.assertTrue(detail["auto_aa"] and detail["limited_rgb"] and detail["gamma_adjusted"])
                self.assertFalse(detail["stereo"])
                for key, value in (extra or {}).items():
                    self.assertEqual(detail[key], value)
                n = 392 if tag & 0x1000 else 390
                self.assertEqual(unpack(row[:n]), (base[:n], detail))
                self.assertEqual(unpack(row[:n-1]), (row[:n-1], None))

    def test_no_majority(self):
        row = [0] * 568
        row[351] = 0x4e322003
        row[388:390] = [1280 | (720 << 12), 0x7f000000]
        _, detail = unpack(row)
        for key in ("smaller_frame_percent", "peak_majority_width", "peak_majority_height"):
            self.assertIsNone(detail[key])
        row[351] = 0x4e320003
        self.assertEqual(unpack(row), (row, None))


if __name__ == "__main__":
    unittest.main()
