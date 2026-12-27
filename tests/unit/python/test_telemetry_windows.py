"""tools/telemetry/windows.py: holes stay holes, resets are not rates, log counts and the picking of entities."""
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "..", "..", "tools", "telemetry"))
import windows  # noqa: E402

APP = "app.service"


def sample(slot, usage, **more):
    r = {"k": "s", "t": slot * 1000, "cpu": [slot * 10, 0, 0, slot * 90, 0, 0, 0, 0], "mem_available_kb": 2048, "stall": [0, 0, None],
         "disk": {"d0": [slot * 2048, 0, 0]}, "net": {}, "tcp_resets": 5, "temp_mc": 50000, "processes": 3,
         "svc": {APP: [usage, 0, 1048576, 0, 0, 1, 0, 0, 0], "big.service": [0, 0, 9 * 1048576, 0, 0, 1, 0, 0, 0]}}
    return dict(r, **more)


class Windows(unittest.TestCase):
    def session(self, records, tail=""):
        with tempfile.NamedTemporaryFile("w", suffix=".jsonl", delete=False) as f:
            head = {"k": "h", "format": "edgeagent-telemetry/0", "boot": "b", "wall_ms": 0, "t": 0, "step_ms": 1000}
            f.write("".join(json.dumps(r) + "\n" for r in [head, *records]) + tail)
        self.addCleanup(os.unlink, f.name)
        return windows.load([f.name])[0]

    def test_rates_resets_and_holes(self):
        s = self.session([sample(10, 0), sample(11, 500000), sample(12, 100), sample(14, 200)], tail='{"k":"s","t":15')
        w = s.window(15000, APP, steps=5)
        self.assertEqual(w["entities"], [APP, windows.AGENT, "big.service"])
        cpu = [t[0][0] for t in w["entity"]]
        self.assertEqual(cpu[1], 0.5)
        self.assertEqual([cpu[0], cpu[2], cpu[3], cpu[4]], [None] * 4)  # first, restarted, not recorded, after a hole
        self.assertEqual([t[1][-1] for t in w["entity"]], [0, 0, 0, None, 0])  # agentd: absent is known, except in the hole
        self.assertAlmostEqual(w["system"][1][0], 0.1)
        self.assertEqual(w["system"][1][5], None)   # io stall: not measured
        self.assertEqual(w["system"][1][6], 1.0)    # disk MiB/s
        self.assertEqual(w["system"][1][9], None)   # no interface at all is not 0 KiB/s
        self.assertEqual(w["system"][3], [None] * len(windows.SYSTEM))

    def test_logs(self):
        s = self.session([sample(i, 0) for i in range(10, 14)] + [
            {"k": "u", "t": 0, "units": {APP: {"needs": ["big.service"], "after": []}}},
            {"k": "l", "t": 11000, "units": {APP: {"n": 3, "w": 1, "tmpl": {"a": 2, "b": 1}, "state": {"failed": 1, "stopping": 1}}}},
            {"k": "j", "from": 10000, "to": 13000}])
        w = s.window(14000, APP, known={APP: {"a"}}, steps=4)
        self.assertEqual([t[0] for t in w["log"]], [[0, 0, 0, 0], [3, 1, 1, 2], [0, 0, 0, 0], [None] * 4])
        self.assertEqual([t[0] for t in w["state"]], [[0, 0, 0, 0], [0, 0, 1, 0], [0, 0, 0, 0], [None] * 4])
        self.assertEqual(w["relation"][0][w["entities"].index("big.service")], [1, 0])
        self.assertIsNone(s.window(14000, APP, steps=4)["log"][1][0][2])  # nothing to compare with: not "0 new"

    def test_bad_line(self):
        with self.assertRaises(ValueError):
            self.session([sample(10, 0)], tail="garbage\n{}\n")


if __name__ == "__main__":
    unittest.main()
