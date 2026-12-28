"""Check the .38 terminal FIFO marker with numeric and queued input."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
from mk9_report import fifo_fault, rows


class FailureReport(unittest.TestCase):
    def test_terminal(self):
        sample = [0] * 66
        sample[0], sample[59] = 141000, 1
        sample[50:52] = [0x46333801, 0x85150e34]
        csv = ",".join(map(str, sample))
        queued = "3|" + "a" * 32 + "|1.4.0.38|0|0|" + ",".join(["0"] * 27) + ";" + csv
        for data in (csv, queued, {"last_sample": csv}, {"reports": [sample]}):
            self.assertEqual(list(rows(data)), [sample])
        detail = fifo_fault(sample)
        self.assertEqual(detail["first"], "first_argument")
        self.assertEqual(detail["last"], "malformed_control")
        self.assertEqual(detail["attempts"], 21)
        self.assertEqual(detail["seen"], ["header_mapping", "malformed_control", "first_argument"])
        self.assertTrue(detail["ordered"] and detail["at_restore"])
        self.assertFalse(detail["inside_packet"])
        self.assertIsNone(fifo_fault(sample[:-1]))
        self.assertIsNone(fifo_fault(sample + [0] * 502))
        for invalid in (0, 0x05150e34, 0x85150e3f, 0x85000e34, -1):
            sample[51] = invalid
            self.assertIsNone(fifo_fault(sample))
        sample[50:52] = [0, 0x85150e34]
        self.assertIsNone(fifo_fault(sample))


if __name__ == "__main__":
    unittest.main()
