import unittest

import ai_worker
from ai_worker.__main__ import main


class VersionTest(unittest.TestCase):
    def test_protocol_version_matches_agentd(self) -> None:
        self.assertEqual(ai_worker.IPC_PROTOCOL_VERSION, 1)

    def test_version_flag(self) -> None:
        self.assertEqual(main(["--version"]), 0)


if __name__ == "__main__":
    unittest.main()
