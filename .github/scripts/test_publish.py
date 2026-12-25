import tempfile
import unittest
from pathlib import Path

import publish as p


def job(name, conclusion, steps=3):
    return {"name": name, "conclusion": conclusion, "steps": steps}


class PublishRules(unittest.TestCase):
    def test_states(self):
        jobs = [job("linux-x86_64", "success"), job("linux-aarch64", "failure"),
                job("macos-arm64", "failure", 0), job("windows-x86_64", "cancelled", 0)]
        self.assertEqual(p.platform_state(jobs, "linux-x86_64"), p.GREEN)
        self.assertEqual(p.platform_state(jobs, "linux-aarch64"), p.FAILED)
        self.assertEqual(p.platform_state(jobs, "macos-arm64"), p.NO_RUNNER)
        jobs.append(job("macos-arm64 (retry)", "success"))
        self.assertEqual(p.platform_state(jobs, "macos-arm64"), p.GREEN)

    def test_a_test_run_takes_no_real_name(self):
        self.assertEqual(p.pin_tag("test", "abcdef0123"), "qemu-test-abcdef0")
        self.assertEqual(p.pin_tag("rolling", "abcdef0123"), "qemu-abcdef0")

    def test_failure_blocks_everything(self):
        with self.assertRaises(SystemExit):
            p.plan({"linux-x86_64": p.GREEN, "macos-arm64": p.FAILED}, {}, Path("."),
                   "c", "d", None)

    def test_no_runner_keeps_the_last_archive(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / p.ARCHIVES["linux-x86_64"]).write_bytes(b"x")
            last = {"macos-arm64": {"archive": "m", "commit": "old", "date": "d0"}}
            states = {"linux-x86_64": p.GREEN, "macos-arm64": p.NO_RUNNER}
            got = p.plan(states, last, Path(tmp), "new", "d1", dict)
        self.assertEqual(got["linux-x86_64"]["commit"], "new")
        self.assertEqual(got["macos-arm64"]["commit"], "old")
        self.assertIn("OLDER", p.notes(got, states, "new"))


if __name__ == "__main__":
    unittest.main()
