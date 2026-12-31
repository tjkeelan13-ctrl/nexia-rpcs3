"""Verify live LBP profile summaries without changing earlier fields."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
from mk9_report import level_work, rows, unpack


class ProfileActivity(unittest.TestCase):
    def test_profile(self):
        for title in (1, 2, 3):
            for old_flags in (0, 0x100, 0x800, 0x900, 0x2900, 0x3b00):
                if (title == 1 and old_flags >= 0x2000) or (title == 2 and old_flags > 0x2900):
                    continue
                row = [0] * 568
                row[351] = 0x4e320000 | old_flags | title
                row[523] = title
                row[216:220] = [2, 1, 4, 2]
                row[388:392] = [1280 | (720 << 12), 1024 | (576 << 12), 4, 5]
                expected, previous = unpack(row)
                row[351] |= 0x4000
                row[392:394] = [0x82000800, 0x20018200]
                before = row[:]
                base, values = unpack(row)
                self.assertEqual(row, before)
                self.assertEqual(base, expected)
                self.assertEqual(values["lbp_host"], ["little_write"])
                self.assertEqual(values["lbp_nonhost"], ["little_read", "transfer_error"])
                self.assertEqual(values["lbp_configured_p2"], values["lbp_nonhost"])
                self.assertEqual(values["lbp_flags"], ["p2_configured", "p2_savedata"])
                for k, v in (previous or {}).items():
                    self.assertEqual(values[k], v)
                self.assertEqual(unpack(row[:393]), (row[:393], None))
                self.assertEqual(unpack(row[:394]), (expected[:394], values))

    def test_polling(self):
        row = [0] * 568
        row[351] = 0x4e324901
        row[438], row[374] = (77 << 16) | 384, 0x01020304
        before = row[:]
        base, values = unpack(row)
        self.assertEqual(row, before)
        self.assertEqual(base[351], 0x4e320101)
        self.assertEqual(values["poll_groups"], 77)
        self.assertEqual(values["poll_lead_blocks"], 1.5)
        self.assertEqual([values["poll_" + n] for n in ("wraps", "learned", "probes", "returns")], [4, 3, 2, 1])
        self.assertNotIn("poll_groups", unpack(row[:438])[1])
        row[351] = 0x4e324801
        self.assertNotIn("poll_groups", unpack(row)[1])

    def test_level_work(self):
        row = [0] * 66
        row[50:52] = [0x574b2305, 90 | (3 << 16)]
        row[58:61] = [(300 << 4) | 13, 2, 8]
        self.assertEqual(list(rows(",".join(map(str, row)))), [row])
        info = level_work(row)
        self.assertEqual((info["spu_pending"], info["spu_active"], info["render_age_ms"], info["memory_waiters"]),
                         (90, 3, 300, 8))
        self.assertIsNone(level_work(row[:-1]))
        row[59] = 3
        self.assertIsNone(level_work(row))
        row[59], row[50] = 2, 0x50343001
        self.assertIsNone(level_work(row))

    def test_bad_data(self):
        row = [0] * 568
        row[351] = 0x4e324002
        row[393] = -1
        with self.assertRaises(ValueError):
            unpack(row)
        row[351] = 0x4e324004
        self.assertEqual(unpack(row), (row, None))


if __name__ == "__main__":
    unittest.main()
