import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from report import ctest_result, endpoint, event, summary
from run import CASES, execute, live_command, vaapi_paths
from seccomp_profile import profile


class RegressionTest(unittest.TestCase):
    def test_telemetry(self):
        text = ("[2026-01-01 00:00:00.100] WayDisplay [stats]: tile-stream/interval: "
                "fresh_kib=1.5 tile_sizes=128x64:3,16x16:9 encode_jobs=9/10 new_metric=-4")
        row = event(text)
        self.assertEqual(row["group"], "tile-stream/interval")
        self.assertEqual(row["fields"], dict(fresh_kib=1.5, tile_sizes={"128x64": 3, "16x16": 9},
                                             encode_jobs="9/10", new_metric=-4))
        self.assertEqual(event("wd_uring_perf owner=server prep.count=5")["fields"]["prep.count"], 5)
        self.assertEqual(event("wd-trace tid=4 site=0x88")["fields"]["site"], "0x88")
        self.assertNotIn("test-secret", str(event("WayDisplay [warn]: connection_token=test-secret")))

    def test_log_boundaries(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "client.log"
            data = b"WayDisplay [stats]: client-render/interval: frames=2\n"
            path.write_bytes(data * 3 + b"unparsed\n")
            result = endpoint(path, [1, 3 * len(data) - 1])
            self.assertEqual(result["interval_records_in_window"], 1)
            rows = [json.loads(line) for line in path.with_suffix(".jsonl").read_text().splitlines()]
            self.assertEqual([r["in_window"] for r in rows], [False, True, False, False])
            self.assertEqual(rows[-1]["message"], "unparsed")

    def test_summary_and_intervals(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "server.log"
            path.write_text("WayDisplay [info]: bandwidth plan: mode=tiles link_safe=512 KiB/s\n"
                            "WayDisplay [stats]: repair/interval: retx_req=7\n"
                            "WayDisplay [stats]: repair/interval: retx_req=3\n")
            result = endpoint(path, [0, path.stat().st_size])
            self.assertEqual(result["link_budgets_kib_per_sec"], [512])
            intervals = json.loads(path.with_suffix(".intervals.json").read_text())
            self.assertEqual(intervals["repair/interval"]["retx_req"], dict(count=2, min=3, max=7, last=3))
            step = dict(name="tiles", status="passed", metrics=dict(loopback_tx_kib_per_sec=501.3))
            self.assertEqual(summary(dict(steps=[step]))["steps"]["tiles"]["loopback_tx_kib_per_sec"], 501.3)

    def test_failed_and_skipped_steps(self):
        with tempfile.TemporaryDirectory() as tmp, patch("run.OUT", Path(tmp)), patch("builtins.print"):
            self.assertEqual(execute("transport-udp", ["sh", "-c", "exit 77"])["status"], "skipped")
            self.assertEqual(execute("transport-udp", ["sh", "-c", "exit 77"], True)["status"], "failed")
            self.assertEqual(execute("report-tests", ["sh", "-c", "exit 77"])["status"], "failed")
            self.assertEqual(execute("tiles", ["true"])["status"], "failed")

    def test_ctest_status(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "ctest.xml"
            path.write_text('<testsuite><testcase name="ok"/><testcase name="skip"><skipped/></testcase>'
                            '<testcase name="bad"><failure/></testcase></testsuite>')
            self.assertEqual(ctest_result(path)["counts"], dict(passed=1, skipped=1, failed=1))

    def test_native_support(self):
        paths = vaapi_paths("""
            VAProfileH264High : VAEntrypointVLD
            VAProfileH264High : VAEntrypointEncSliceLP
            VAProfileHEVCMain10 : VAEntrypointVLD
            VAProfileHEVCMain : VAEntrypointEncSlice
            VAProfileAV1Profile0 : VAEntrypointVLD
        """)
        self.assertEqual(paths, {"h264": "both", "h265": "encode", "av1": "decode"})
        for codec, direction in paths.items():
            command = live_command(codec, CASES[codec], 50, Path("/installed"), direction)
            self.assertNotIn("--software-video", command)
            self.assertEqual(command[command.index("--vaapi-video") + 1], direction)
        self.assertFalse(vaapi_paths("VAProfileHEVCMain10 : VAEntrypointVLD"))

    def test_uring_telemetry(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "server.log"
            path.write_text("wd_uring_perf owner=wd_async_udp completions=12\n"
                            "wd_uring_perf owner=wd_async_tcp completions=8\n"
                            "WayDisplay [warn]: server TCP sender: io_uring setup failed (Operation not permitted); "
                            "using nonblocking sockets\n")
            info = endpoint(path, None)
            self.assertEqual(info["uring_completions"], 20)
            self.assertEqual(info["socket_fallbacks"], 1)
        with self.assertRaises(ValueError):
            profile(b"{}")

    def test_transport_pairs(self):
        udp = dict(name="tiles", status="passed", metrics=dict(tile_transport="udp", loopback_tx_kib_per_sec=500))
        tcp = dict(name="tiles-tcp", status="passed", metrics=dict(tile_transport="tcp", loopback_tx_kib_per_sec=490))
        result = summary(dict(steps=[udp, tcp]))
        self.assertEqual(result["tcp_minus_udp"]["tiles"], {"loopback_tx_kib_per_sec": -10})
        tcp["status"] = "failed"
        self.assertFalse(summary(dict(steps=[udp, tcp]))["tcp_minus_udp"])

    def test_matrix(self):
        self.assertEqual(len(CASES) * 25, 300)
        for name, settings in CASES.items():
            command = live_command(name, settings, 50, Path("/installed"))
            self.assertEqual("--provision-security" in command, "--plaintext" not in command)
            self.assertIn("--measure-loopback", command)
            transport = command[command.index("--tile-transport") + 1]
            if name.endswith("-tcp"):
                self.assertEqual(transport, "tcp")
                self.assertEqual(settings, CASES[name.removesuffix("-tcp")])
            else:
                self.assertIn(transport, ("auto", "udp"))


if __name__ == "__main__":
    unittest.main()
