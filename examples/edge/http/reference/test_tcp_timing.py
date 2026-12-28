from array import array
from pathlib import Path
import tempfile
import unittest

from tcp_timing import timing_values


class TimingTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)

    def worker(self, name, count, slots):
        counts = array("Q", [0]) * (3 * 8192)
        for phase, slot in enumerate(slots):
            counts[phase * 8192 + slot] = count
        (self.root / ("tcp-times-" + name)).write_bytes(counts.tobytes())

    def test_merge_before_quantiles(self):
        self.worker("a", 99, [2, 0, 3])
        self.worker("b", 1, [32, 1, 15])
        self.assertEqual(timing_values(self.root, 100), ",0.75,8.25,0.25,0.50,1.00,4.00")

    def test_incomplete_worker(self):
        self.worker("a", 1, [1, 1])
        with self.assertRaisesRegex(ValueError, "expected 1"):
            timing_values(self.root, 1)

    def test_overflow(self):
        self.worker("a", 1, [0, 8191, 0])
        with self.assertRaisesRegex(ValueError, "histogram range"):
            timing_values(self.root, 1)

    def test_truncated(self):
        (self.root / "tcp-times-a").write_bytes(bytes(8))
        with self.assertRaisesRegex(ValueError, "histogram size"):
            timing_values(self.root, 1)


if __name__ == "__main__":
    unittest.main()
