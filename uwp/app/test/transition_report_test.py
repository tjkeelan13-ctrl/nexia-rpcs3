"""Regression tests for optional LBP3 counters in local gameplay exports."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
from mk9_report import unpack


class TransitionReport(unittest.TestCase):
    def test_roundtrip(self):
        for layout in [0, 0x100, 0x300]:
            for uniforms in [False, True]:
                base = [0] * 568
                base[523] = 3
                base[351] = 0x4e320003 | layout
                base[412], base[438] = 0x9040, 0x0a1053
                row = base[:]
                if uniforms:
                    row[351] |= 0x800
                    row[216:220] = [40, 39, 500, 495]
                row[351] |= 0x1000
                row[390:392] = [0x04030201, 0x07060569]
                before = row[:]
                restored, measurement = unpack(row)
                self.assertEqual(before, row)
                self.assertEqual(base, restored)
                self.assertEqual(unpack(row[:392]), (base[:392], measurement))
                self.assertEqual(unpack(row[:391]), (row[:391], None))
                for count, name in enumerate(("armed", "selections", "timeouts", "returns",
                                              "observations", "other_post_observations",
                                              "selected_parked_observations"), 1):
                    self.assertEqual(measurement["sem_" + name], count)
                self.assertTrue(measurement["sem_untimed"] and measurement["sem_priority"])
                self.assertTrue(measurement["sem_selected_parked"] and measurement["sem_other_post"])
                self.assertFalse(measurement["sem_uncertain"] or measurement["sem_primary"])
                self.assertEqual(measurement.get("texture_param_reuses"), 495 if uniforms else None)

    def test_legacy(self):
        row = [0] * 568
        row[390:392] = [150, 46]
        for title in range(1, 7):
            row[351] = 0x4e320100 | title
            self.assertEqual(unpack(row), (row, None))
            if title != 3:
                row[351] |= 0x1000
                self.assertEqual(unpack(row), (row, None))


if __name__ == "__main__":
    unittest.main()
