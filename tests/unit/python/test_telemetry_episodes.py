"""Episode plans (tools/telemetry/episodes.py) and the visibility rule (visible.py)."""
import collections
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "telemetry"))
import episodes  # noqa: E402
import visible  # noqa: E402


class Plan(unittest.TestCase):
    def test_same_seed_same_plan(self):
        self.assertEqual(episodes.make_plan(3, "full", 40, "a"), episodes.make_plan(3, "full", 40, "a"))
        self.assertNotEqual(episodes.make_plan(3, "full", 40, "a"), episodes.make_plan(4, "full", 40, "a"))

    def test_the_frame_does_not_depend_on_the_label(self):
        plan = episodes.make_plan(1, "full", 400, "")
        n = collections.Counter(e["label"] for e in plan)
        self.assertEqual(n, {"fault": 300, "fine": 100})
        self.assertEqual({e["family"] for e in plan}, set(episodes.FAMILIES))
        for e in plan:
            self.assertIn(len(e["units"]), (2, 3))
            self.assertLess(e["actor"], len(e["units"]))
            self.assertEqual(e["post_s"], episodes.POST_S)
            self.assertEqual(episodes.culprit(e) is None, e["label"] == "fine")

    def test_every_night_has_every_family_and_the_model_goes_with_none(self):
        plan = episodes.make_plan(1, "full", 400, "")
        for b in range(0, 400, episodes.BLOCK):
            self.assertEqual({e["family"] for e in plan[b:b + episodes.BLOCK]}, set(episodes.FAMILIES))
        for k in episodes.FAMILIES:
            on = [e["agentd_model"] for e in plan if e["family"] == k]
            self.assertLessEqual(abs(2 * sum(on) - len(on)), 1)

    def test_pilot_has_ten_different_families(self):
        self.assertEqual(len({e["family"] for e in episodes.make_plan(20261227, "pilot", 0, "p")}), 10)


class Score(unittest.TestCase):
    def test_level(self):
        before = [0.05, 0.06, 0.05, 0.04] * 12
        self.assertLess(abs(visible.score(before, before, "cpu_cores", 12)), 1)
        self.assertGreater(visible.score(before, [0.25] * 48, "cpu_cores", 12), 5)

    def test_count_and_holes(self):
        self.assertEqual(visible.score([0] * 48, [0] * 48, "failures", 12), 0)
        self.assertGreaterEqual(visible.score([0] * 48, [1, 0] * 24, "failures", 12), 5)
        self.assertIsNone(visible.score([None] * 48, [1] * 48, "failures", 12))


if __name__ == "__main__":
    unittest.main()
