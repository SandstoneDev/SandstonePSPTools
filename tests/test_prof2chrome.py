import json
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


CONVERTER = Path(__file__).resolve().parents[1] / "tools" / "prof2chrome.py"


class ProfilerTraceTests(unittest.TestCase):
    def test_capture_spanning_clock_wrap(self):
        events = (
            (0xFFFFFFF3, 4, 0, 0, 0),  # CPU zone across wrap
            (5, 12, 0, 0, 1),            # GE pass
            (0xFFFFFFF0, 16, 0, 0, 2),   # whole frame
            (4, 4, 0, 0, 3),             # list built
            (3, 0, 0, 0, 4),             # draw count
        )
        capture = struct.pack("<8I", 0x46525057, 1, 17, 0, 1, 1, len(events), 1)
        capture += b"\x06update\x05scene"
        capture += b"".join(struct.pack("<IIHBB", *event) for event in events)
        with TemporaryDirectory() as directory:
            source = Path(directory) / "prof000.bin"
            source.write_bytes(capture)
            result = subprocess.run(
                [sys.executable, str(CONVERTER), str(source)],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("build 17, 1 frames", result.stdout)
            trace = json.loads(source.with_suffix(".json").read_text())
            by_name = {event["name"]: event for event in trace["traceEvents"]}
            self.assertEqual(by_name["update"]["ts"], 3)
            self.assertEqual(by_name["update"]["dur"], 17)
            self.assertEqual(by_name["scene"]["dur"], 7)
            self.assertEqual(by_name["frame 0"]["dur"], 32)
            self.assertEqual(by_name["draws"]["args"]["draws"], 3)

    def test_rejects_truncated_capture(self):
        with TemporaryDirectory() as directory:
            source = Path(directory) / "prof000.bin"
            source.write_bytes(struct.pack("<8I", 0x46525057, 1, 0, 0, 1, 0, 0, 0))
            result = subprocess.run(
                [sys.executable, str(CONVERTER), str(source)],
                capture_output=True, text=True,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("truncated name table", result.stderr)
            self.assertFalse(source.with_suffix(".json").exists())
