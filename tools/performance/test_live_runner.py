import json
from pathlib import Path
import tempfile
import unittest
import unittest.mock

import live_runner


SERVER = """#!/usr/bin/env python3
import time
import signal
import sys
def stop(*_):
    print("server stopped", flush=True)
    sys.exit(0)
signal.signal(signal.SIGTERM, stop)
print("server ready: tcp=127.0.0.1:5000", flush=True)
print("perf-workload-ready", flush=True)
while True:
    time.sleep(.02)
"""

CLIENT = """#!/usr/bin/env python3
import sys
import time
import signal
signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
while True:
    time.sleep(.01)
    if "--security" in sys.argv:
        print(f"perf-frame: presented_ns={time.monotonic_ns()}", flush=True)
"""


class LiveRunnerTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)

    def binary(self, name, contents):
        path = self.directory / name
        path.write_text(contents)
        path.chmod(0o700)
        return str(path)

    def test_launch_order_and_result_modes(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        out = self.directory / "results"
        with unittest.mock.patch("live_runner.open", unittest.mock.mock_open(), create=True), unittest.mock.patch("sys.argv", [
            "live_runner", "--plaintext", str(self.directory), "--required", str(self.directory),
            "--workload", workload, "--out", str(out), "--warmup", "0", "--duration", ".12",
            "--input-timeout", ".01", "--startup-timeout", "3", "--repeats", "2",
        ]):
            self.assertEqual(live_runner.main(), 0)
        manifest = json.loads((out / "manifest.json").read_text())
        self.assertEqual([run["profile"] for run in manifest["runs"]],
                         ["plaintext", "required", "required", "plaintext"])
        self.assertEqual([run["status"] for run in manifest["runs"]], ["passed"] * 4)
        for profile, policy in (("plaintext", "off"), ("required", "required")):
            for endpoint in ("server", "client"):
                self.assertEqual(manifest["profiles"][profile][endpoint][-2:], ["--security", policy])
        for run in manifest["runs"]:
            self.assertGreater(run["remote_presents"], 0)

    def test_diagnostics_check_both_endpoints_without_enabling_tile_encoder(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        (self.directory / "CMakeCache.txt").write_text("WAYDISPLAY_ENABLE_SANITIZERS:BOOL=ON\n")
        out = self.directory / "results"
        with unittest.mock.patch("live_runner.check_diagnostic_exit", side_effect=live_runner.RunFailure("diagnostic report")) as check:
            with unittest.mock.patch("sys.argv", [
                "live_runner", "--plaintext", str(self.directory), "--workload", workload,
                "--out", str(out), "--duration", ".06", "--warmup", "0", "--input-timeout", ".01",
                "--repeats", "1", "--diagnostics", "sanitizers", "--compositor-renderer", "pixman",
            ]):
                self.assertEqual(live_runner.main(), 1)
        self.assertEqual([call.args[1].log.stem for call in check.call_args_list], ["client", "server"])
        manifest = json.loads((out / "manifest.json").read_text())
        server = manifest["profiles"]["plaintext"]["server"]
        self.assertEqual(server[server.index("--compositor-renderer") + 1], "pixman")
        self.assertEqual(server[server.index("--video-encoder") + 1], "off")
        self.assertIn("client: diagnostic report", manifest["runs"][0]["error"])
        self.assertIn("server: diagnostic report", manifest["runs"][0]["error"])

    def test_memcheck_shutdown_validation(self):
        args = unittest.mock.Mock(diagnostics="memcheck")
        endpoint = unittest.mock.Mock()
        endpoint.log = self.directory / "server.log"
        endpoint.process.returncode = 0
        report = endpoint.log.with_suffix(".memcheck.log")
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_diagnostic_exit(args, endpoint)
        report.write_text("==42== ERROR SUMMARY: 0 errors from 0 contexts (suppressed: 0 from 0)\n")
        live_runner.check_diagnostic_exit(args, endpoint)
        report.write_text("==43== ERROR SUMMARY: 0 errors from 0 contexts\n"
                          "==42== ERROR SUMMARY: 1 errors from 1 contexts\n")
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_diagnostic_exit(args, endpoint)
        report.write_text("==42== ERROR SUMMARY: 1 errors from 1 contexts\n")
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_diagnostic_exit(args, endpoint)

    def test_diagnostic_launch_arguments(self):
        args = unittest.mock.Mock(diagnostics="memcheck")
        log = self.directory / "client.log"
        with unittest.mock.patch("live_runner.Endpoint") as endpoint:
            live_runner.diagnostic_endpoint(args, ["viewer", "127.0.0.1"], log, env={})
            argv = endpoint.call_args.args[0]
            self.assertEqual(argv[-2:], ["viewer", "127.0.0.1"])
            self.assertIn("--vex-guest-max-insns=16", argv)
            self.assertNotIn("--vex-iropt-level=0", argv)
            self.assertIn("--error-exitcode=99", argv)
            self.assertIn("--keep-debuginfo=yes", argv)
            self.assertIn(f"--log-file={log.with_suffix('.memcheck.log')}", argv)
        args.diagnostics = "sanitizers"
        with unittest.mock.patch("live_runner.Endpoint") as endpoint:
            live_runner.diagnostic_endpoint(args, ["viewer"], log, env={})
            self.assertEqual(endpoint.call_args.args[0], ["viewer"])
            env = endpoint.call_args.kwargs["env"]
            self.assertIn("halt_on_error=1", env["ASAN_OPTIONS"])
            self.assertEqual(env["LD_DEBUG"], "files")
            self.assertEqual(env["LD_DEBUG_OUTPUT"], str(log.with_suffix(".loader").resolve()))

    def test_sanitizer_shutdown_validation(self):
        args = unittest.mock.Mock(diagnostics="sanitizers")
        endpoint = unittest.mock.Mock()
        endpoint.log = self.directory / "client.log"
        endpoint.process.returncode = 0
        endpoint.failure.side_effect = live_runner.RunFailure("sanitizer report")
        endpoint.log.write_text("clean shutdown\n")
        live_runner.check_diagnostic_exit(args, endpoint)
        endpoint.log.write_text("runtime error: signed integer overflow\n")
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_diagnostic_exit(args, endpoint)
        endpoint.log.write_text("clean shutdown\n")
        endpoint.process.returncode = 99
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_diagnostic_exit(args, endpoint)

    def test_latency_deadlines_and_missing_samples(self):
        log = self.directory / "client.log"
        log.write_text(
            "perf-frame: presented_ns=15000000\n"
            "perf-frame: presented_ns=20000000\n"
            "perf-input: sequence=1 offered_ns=10000000 queued=1\n"
            "perf-input: sequence=2 offered_ns=12000000 queued=1\n"
            "perf-input: sequence=3 offered_ns=15000000 queued=0\n"
            "perf-input: sequence=4 offered_ns=19000000 queued=1\n"
            "perf-input: sequence=5 offered_ns=20000000 queued=1\n"
            "perf-tile-receive: sequence=1 received_ns=10500000\n"
            "perf-tile-receive: sequence=1 received_ns=10600000\n"
            "perf-tile-receive: sequence=5 received_ns=21000000\n"
            "perf-present: sequence=1 presented_ns=11000000\n"
            "perf-present: sequence=1 presented_ns=13000000\n"
            "perf-present: sequence=2 presented_ns=17000001\n"
            "perf-present: sequence=4 presented_ns=24000000\n"
        )
        metrics = live_runner.current_metrics(log, 10000000, 20000000, 5000000)
        self.assertEqual(metrics["remote_presents"], 1)
        self.assertEqual(metrics["inputs_offered"], 4)
        self.assertEqual(metrics["inputs_rejected"], 1)
        self.assertEqual(metrics["inputs_without_correlation"], 1)
        self.assertEqual(metrics["inputs_presented_late"], 1)
        self.assertEqual(metrics["inputs_received_on_tiles"], 1)
        self.assertEqual(metrics["input_tile_receive_p50_ms"], .5)
        self.assertEqual(metrics["input_p50_ms"], 1)
        self.assertEqual(metrics["input_p99_ms"], 5)

    def test_resize_requires_acknowledged_tiles_and_new_video_epoch(self):
        frames = [(100, 4), (300, 6)]
        tiles = [(200, 5, 70)]
        ack = b"perf-recovery: expected=5 presented=5 reports=1"
        self.assertEqual(live_runner.video_resize_recovery_ms(tiles, frames, ack), .0001)
        for bad_tiles, bad_frames, bad_ack in (
            (tiles, frames, b"perf-recovery: expected=5 presented=3"),
            ([(200, 0, 0)], frames, ack),
            (tiles, frames[1:], ack),
            (tiles, [(100, 4), (300, 4)], ack),
        ):
            with self.assertRaises(live_runner.RunFailure):
                live_runner.video_resize_recovery_ms(bad_tiles, bad_frames, bad_ack)

    def test_video_epoch_match_audio_and_interval_boundaries(self):
        server = self.directory / "server.log"
        client = self.directory / "client.log"
        server.write_text("perf-video-input: epoch=3 frame=1 sequence=9\n"
                          "perf-video-input: epoch=4 frame=1 sequence=10\n"
                          "[time] WayDisplay [stats]: video-cadence/interval: encoded_fps=12.5\n")
        client.write_text("perf-input: sequence=9 offered_ns=100 queued=1\n"
                          "perf-input: sequence=10 offered_ns=200 queued=1\n"
                          "perf-video-frame: presented_ns=300 epoch=4 frame=1\n"
                          "perf-frame: presented_ns=300 size=800x600\n"
                          "perf-audio: queued_ns=600 playhead=1 signal=1\n"
                          "perf-audio: queued_ns=700 playhead=2 signal=0\n"
                          "perf-audio: queued_ns=800 playhead=3 signal=1\n"
                          "perf-frame: presented_ns=1000000100 size=800x600\n")
        metrics = live_runner.current_metrics(client, 100, 1000000100, 500, server)
        self.assertEqual(metrics["inputs_correlated"], 1)
        self.assertEqual(metrics["input_p50_ms"], .0001)
        self.assertTrue(metrics["audio_playhead_advanced"])
        self.assertFalse(live_runner.current_metrics(client, 100, 800, 500)["audio_playhead_advanced"])
        live_runner.write_intervals(self.directory, client, server, 100, 1000000101, 0, server.stat().st_size)
        data = json.loads((self.directory / "intervals.json").read_text())
        self.assertEqual([row["remote"] for row in data["client_windows"]], [1, 1])
        self.assertEqual(data["client_windows"][0]["audio_signal"], 2)
        self.assertEqual(data["server_reports"][0]["fields"]["encoded_fps"], "12.5")

    def test_comparison_requires_matched_workload_and_uses_successes(self):
        build = {"CMAKE_BUILD_TYPE": "Release", "CMAKE_C_COMPILER": "gcc", "CMAKE_CXX_COMPILER": "g++",
                 "CMAKE_C_FLAGS": "", "CMAKE_CXX_FLAGS": "", "CMAKE_C_FLAGS_RELEASE": "-O3",
                 "WAYDISPLAY_ENABLE_SANITIZERS": "OFF", "WAYDISPLAY_INSTRUMENT_IO_URING": "OFF",
                 "WAYDISPLAY_LOG_LEVEL": "STATS", "WAYDISPLAY_ENABLE_AUDIO": "ON"}
        baseline = {"schema": 2, "profiles": {"required": {"cmake": build}}, "options": {"duration": 5}, "runs": [
            {"profile": "required", "status": "passed", "remote_present_fps": 10},
            {"profile": "required", "status": "failed", "remote_present_fps": 100}]}
        current = dict(baseline, runs=[{"profile": "required", "status": "passed", "remote_present_fps": 15}])
        self.assertEqual(live_runner.compare_results(current, baseline)[0]["delta"], 5)
        with self.assertRaises(live_runner.RunFailure):
            live_runner.compare_results(dict(current, options={"duration": 6}), baseline)

        for key, value in (("CMAKE_BUILD_TYPE", "Debug"), ("CMAKE_C_COMPILER", "clang"),
                           ("CMAKE_C_FLAGS_RELEASE", "-O1"), ("WAYDISPLAY_ENABLE_SANITIZERS", "ON"),
                           ("WAYDISPLAY_INSTRUMENT_IO_URING", "ON"), ("WAYDISPLAY_ENABLE_AUDIO", "OFF")):
            with self.subTest(setting=key), self.assertRaisesRegex(live_runner.RunFailure, key):
                live_runner.compare_results(dict(current, profiles={"required": {"cmake": {**build, key: value}}}), baseline)
        for bad in (dict(baseline, schema=1), dict(baseline, profiles={"required": {}})):
            with self.assertRaises(live_runner.RunFailure):
                live_runner.compare_results(current, bad)

    def test_measurement_and_shutdown_failures(self):
        self.binary("waydisplay-server", SERVER)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        for case, client, scenario, status in (
            ("shutdown", CLIENT.replace("sys.exit(0)", "sys.exit(23)"), "motion", "failed"),
            ("idle", CLIENT, "input", "insufficient"),
            ("unmatched", CLIENT + '        print(f"perf-input: sequence=1 offered_ns={time.monotonic_ns()} queued=1", flush=True)\n',
             "input", "failed"),
        ):
            with self.subTest(case=case):
                self.binary("waydisplay-client", client)
                out = self.directory / case
                with unittest.mock.patch("sys.argv", [
                    "live_runner", "--plaintext", str(self.directory), "--workload", workload,
                    "--out", str(out), "--scenario", scenario, "--warmup", "0", "--duration", ".12",
                    "--input-timeout", ".01", "--startup-timeout", "3", "--repeats", "1",
                ]):
                    self.assertEqual(live_runner.main(), 1)
                run = json.loads((out / "manifest.json").read_text())["runs"][0]
                self.assertEqual(run["status"], status)
                self.assertEqual(run["exit_codes"]["client"], 23 if case == "shutdown" else 0)

    def test_premature_endpoint_exit_retains_failure(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", "#!/bin/sh\necho diagnostic line >&2\nexit 23\n")
        out = self.directory / "failure"
        with unittest.mock.patch("sys.argv", [
            "live_runner", "--plaintext", str(self.directory), "--workload",
            str(self.directory / "waydisplay-server"), "--out", str(out), "--startup-timeout", "3",
        ]):
            self.assertEqual(live_runner.main(), 1)
        run = json.loads((out / "manifest.json").read_text())["runs"][0]
        self.assertEqual(run["status"], "failed")
        self.assertIn("status 23", run["error"])
        self.assertIn("diagnostic line", run["error"])


if __name__ == "__main__":
    unittest.main()
