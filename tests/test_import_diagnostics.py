import io
from pathlib import Path
import runpy
from types import SimpleNamespace
import tempfile
import unittest

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts" / "import-diagnostics.py"))


class ImportTests(unittest.TestCase):
    def test_device_units_and_window(self):
        with tempfile.TemporaryDirectory() as root:
            file = Path(root) / "memory.csv"
            for platform, field, value in [("Android", "total_pss", 4096), ("Win64", "ws_mb", 4)]:
                file.write_text(f"utc,{field}\n10,1\n11,{value}\n12,2\n", encoding="utf-8")
                report = api["memory"](SimpleNamespace(input=file, platform=platform, start="11", end="12",
                    scenario="Garage", device="A", quality="low", warmup="60s"))
                self.assertEqual(report["samples"],[{"utc":"11","memoryMiB":4}])

    def test_world_and_clock(self):
        lines = b"""[EVENT 1] Tid=3 Uid=99 (Object.World) Size=20
\tId=0x100 PIEInstanceId=1
[EVENT 2] Tid=3 Uid=96 (Object.Object) Size=80
\tId=257 OuterId=256 Path="Car"
[EVENT 3] Tid=3 Uid=100 (Object.ObjectEvent) Size=72
\tCycle=69276444352(3.931930) Id=257 Event="Start"
[EVENT 4] Tid=3 Uid=100 (Object.ObjectEvent) Size=72
\tCycle=69276444352(3.931930) Id=258 Event="Skip"
END conv2text
"""
        data = api["parse_trace"](io.BytesIO(lines),"256","test")
        self.assertEqual(data["events"],[{"channel":"Object","timeMs":3931.93,"objectId":"0x101","event":"Start","detail":"Car"}])
        with self.assertRaises(ValueError):
            api["parse_trace"](io.BytesIO(b"END conv2text\n"),"256","test")
        with self.assertRaises(ValueError):
            api["parse_trace"](io.BytesIO(lines.split(b"END conv2text")[0]),"256","test")


if __name__ == "__main__":
    unittest.main()
