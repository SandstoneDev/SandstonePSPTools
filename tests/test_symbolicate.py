"""Check both kinds of linker-map address against a runtime crash report."""
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


SYMBOLICATE = Path(__file__).resolve().parents[1] / "tools" / "symbolicate.py"


class SymbolicateTests(unittest.TestCase):
    def check_map(self, text, function):
        with TemporaryDirectory() as temporary:
            folder = Path(temporary)
            report = folder / "CRASH.TXT"
            report.write_text(
                "textbase 08804000\nbuild 00000001\nepc-base 000004E0\n",
                encoding="ascii",
            )
            linker_map = folder / "demo.map"
            linker_map.write_text(
                f".text 0x{text:08x} 0x600\n 0x{function:08x} demo_test_fault\n",
                encoding="ascii",
            )
            result = subprocess.run(
                [sys.executable, str(SYMBOLICATE), str(report), str(linker_map)],
                check=True, text=True, capture_output=True,
            )
            self.assertIn("0x000004E0  demo_test_fault", result.stdout)

    def test_relocatable_prx(self):
        self.check_map(0, 0x4E0)

    def test_absolute_map(self):
        self.check_map(0x0880403C, 0x088044E0)