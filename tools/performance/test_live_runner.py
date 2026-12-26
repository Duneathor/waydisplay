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

    def test_private_login_prompt(self):
        program = self.binary("login", """#!/usr/bin/env python3
import getpass
import time
if getpass.getpass("WayDisplay password: ") != "test-value":
    raise SystemExit(2)
print("ready", flush=True)
time.sleep(10)
""")
        log = self.directory / "client.log"
        client = live_runner.Endpoint([program], log, password=b"test-value")
        self.addCleanup(client.stop)

        def ready():
            client.check()
            return "ready" in client.lines()

        live_runner.wait_until(ready, 3, "login")
        self.assertNotIn(b"test-value", log.read_bytes())

    def test_refuses_echoing_prompt(self):
        program = self.binary("login", """#!/bin/sh
printf 'WayDisplay password: ' >/dev/tty
read -r line
""")
        client = live_runner.Endpoint([program], self.directory / "client.log", password=b"test-value")
        self.addCleanup(client.stop)
        with self.assertRaisesRegex(live_runner.RunFailure, "echo enabled"):
            live_runner.wait_until(client.check, 3, "login")

    def test_loopback_ports(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        base = ["live_runner", "--plaintext", str(self.directory), "--workload", workload,
                "--out", str(self.directory / "output")]
        with unittest.mock.patch("sys.argv", base):
            specs, _ = live_runner.profiles(live_runner.options())
        self.assertEqual(specs["plaintext"]["client"][1:4], ["127.0.0.1", "5000", "-v"])
        self.assertNotIn("--udp-port", specs["plaintext"]["server"])
        client = specs["plaintext"]["client"]
        self.assertEqual(client[client.index("--audio") + 1], "none")
        with unittest.mock.patch("sys.argv", base + ["--audio"]):
            specs, _ = live_runner.profiles(live_runner.options())
        client = specs["plaintext"]["client"]
        self.assertEqual(client[client.index("--audio") + 1], "on")
        with unittest.mock.patch("sys.argv", base + ["--tcp-port", "5500", "--server-udp-port", "5501", "--udp-port", "6500"]):
            specs, _ = live_runner.profiles(live_runner.options())
        self.assertEqual(specs["plaintext"]["client"][1:4], ["127.0.0.1", "5500", "6500"])
        server = specs["plaintext"]["server"]
        self.assertEqual(server[server.index("--udp-port") + 1], "5501")

    def test_force_nvenc_with_software_decoder(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        with unittest.mock.patch("sys.argv", [
            "live_runner", "--plaintext", str(self.directory), "--workload", workload,
            "--out", str(self.directory / "output"), "--video-mode", "force", "--nvenc-video",
        ]):
            specs, _ = live_runner.profiles(live_runner.options())
        server, client = (specs["plaintext"][key] for key in ("server", "client"))
        self.assertEqual(server[server.index("--video-encoder") + 1], "nvenc")
        self.assertEqual(client[client.index("--video-decoder") + 1], "software")
        actual = "video encoder configured: backend=hevc_nvenc codec=h265"
        self.assertEqual(live_runner.nvenc_encoders(actual), ["hevc_nvenc"])
        for log in ("video_encoder_policy=nvenc", actual + "\nvideo encoder configured: backend=libx265"):
            with self.assertRaises(live_runner.RunFailure):
                live_runner.nvenc_encoders(log)

    def test_nvenc_path_requires_measured_packets(self):
        args = unittest.mock.Mock(compositor_renderer="gles2", display_size="800x600", nvenc_path="prime")
        fields = dict(capture_attempts="6", export_ok="6", eligible="6", encode_attempts="6", encode_ok="6",
                      nvenc_prime_ok="6", nvenc_upload_ok="2", nvenc_prime_failed="0", nvenc_convert_ns="600000")
        reports = [dict(group="video-gpu", fields=fields)] * 3
        run = dict(active_renderer="gles2", initial_output="800x600", encoder_policy="nvenc", video_presents=12,
                   **live_runner.gpu_metrics(reports))
        live_runner.check_nvenc_path(args, run)
        self.assertEqual(run["gpu_nvenc_prime_ok"], 12)
        self.assertEqual(run["nvenc_convert_avg_us"], 100)
        self.assertEqual(run["nvenc_prime_pct"], 75)
        for key, val in (("gpu_nvenc_prime_ok", 0), ("gpu_nvenc_prime_failed", 1), ("gpu_nvenc_convert_ns", 0),
                         ("gpu_intervals", 0), ("video_presents", 0), ("encoder_policy", "nvenc-upload")):
            with self.subTest(key=key), self.assertRaises(live_runner.RunFailure):
                live_runner.check_nvenc_path(args, dict(run, **{key: val}))
        args.nvenc_path = "upload"
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_nvenc_path(args, run)
        run.update(encoder_policy="nvenc-upload", gpu_nvenc_prime_ok=0, gpu_nvenc_convert_ns=0)
        live_runner.check_nvenc_path(args, run)
        self.assertEqual(run["nvenc_prime_pct"], 0)
        del run["gpu_nvenc_upload_ok"]
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_nvenc_path(args, run)

    def test_nvenc_path_commands(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        for path, policy in (("prime", "nvenc"), ("upload", "nvenc-upload")):
            with unittest.mock.patch("sys.argv", [
                "live_runner", "--plaintext", str(self.directory), "--workload", workload,
                "--out", str(self.directory / "output"), "--video-mode", "force", "--nvenc-path", path,
            ]):
                specs, _ = live_runner.profiles(live_runner.options())
            server, client = (specs["plaintext"][key] for key in ("server", "client"))
            self.assertEqual(server[server.index("--video-encoder") + 1], policy)
            self.assertEqual(client[client.index("--video-decoder") + 1], "software")

    def test_force_vaapi_per_endpoint(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        for direction, encoder, decoder in (("both", "vaapi", "vaapi"), ("encode", "vaapi", "software"),
                                             ("decode", "software", "vaapi")):
            with unittest.mock.patch("sys.argv", [
                "live_runner", "--plaintext", str(self.directory), "--workload", workload,
                "--out", str(self.directory / "output"), "--video-mode", "force",
                "--compositor-renderer", "pixman", "--vaapi-video", direction,
            ]):
                specs, _ = live_runner.profiles(live_runner.options())
            server, client = (specs["plaintext"][key] for key in ("server", "client"))
            self.assertEqual(server[server.index("--video-encoder") + 1], encoder)
            self.assertEqual(client[client.index("--video-decoder") + 1], decoder)

    def test_lite_provisions_only_a_password(self):
        tool = self.binary("waydisplay-security", "#!/bin/sh\nexit 1\n")
        args = unittest.mock.Mock(lite=self.directory, provision_security=True)
        with unittest.mock.patch("live_runner.provision_password") as setup, unittest.mock.patch("live_runner.measure_session") as measure:
            live_runner.run_profile(args, {}, "lite", self.directory, {})
        setup.assert_called_once()
        self.assertEqual(str(setup.call_args.args[0]), tool)
        self.assertTrue(setup.call_args.args[2])
        self.assertEqual(measure.call_args.args[-1], setup.call_args.args[2])

    def test_hidden_password_setup(self):
        tool = self.binary("tool", """#!/usr/bin/env python3
import getpass
import sys
if sys.argv[1:] != ["set-password"]:
    raise SystemExit(2)
first = getpass.getpass("New password: ")
second = getpass.getpass("Confirm password: ")
if first != "sample" or first != second:
    raise SystemExit(3)
""")
        log = self.directory / "provision.log"
        live_runner.provision_password(tool, None, b"sample", log)
        self.assertNotIn(b"sample", log.read_bytes())

    def test_refuses_echoing_confirmation(self):
        tool = self.binary("tool", """#!/usr/bin/env python3
import getpass
getpass.getpass("New password: ")
with open("/dev/tty", "w") as tty:
    print("Confirm password: ", end="", file=tty, flush=True)
input()
""")
        with self.assertRaisesRegex(live_runner.RunFailure, "echo enabled"):
            live_runner.provision_password(tool, None, b"sample", self.directory / "setup.log")

    def test_setup_requires_confirmation(self):
        tool = self.binary("tool", """#!/usr/bin/env python3
import getpass
getpass.getpass("New password: ")
""")
        with self.assertRaisesRegex(live_runner.RunFailure, "skipped confirmation"):
            live_runner.provision_password(tool, None, b"sample", self.directory / "setup.log")

    def test_launch_order_and_result_modes(self):
        self.binary("waydisplay-server", SERVER)
        self.binary("waydisplay-client", CLIENT)
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        out = self.directory / "results"
        with unittest.mock.patch("live_runner.open", unittest.mock.mock_open(), create=True), unittest.mock.patch("sys.argv", [
            "live_runner", "--plaintext", str(self.directory), "--full", str(self.directory),
            "--workload", workload, "--out", str(out), "--warmup", "0", "--duration", ".12",
            "--input-timeout", ".01", "--startup-timeout", "3", "--repeats", "2",
            "--link", "512",
        ]):
            self.assertEqual(live_runner.main(), 0)
        manifest = json.loads((out / "manifest.json").read_text())
        self.assertEqual([run["profile"] for run in manifest["runs"]],
                         ["plaintext", "full", "full", "plaintext"])
        self.assertEqual([run["status"] for run in manifest["runs"]], ["passed"] * 4)
        for profile, policy in (("plaintext", "off"), ("full", "full")):
            for endpoint in ("server", "client"):
                self.assertEqual(manifest["profiles"][profile][endpoint][-2:], ["--security", policy])
            argv = manifest["profiles"][profile]["client"]
            self.assertEqual(argv[argv.index("--link") + 1], "512")
        for run in manifest["runs"]:
            self.assertGreater(run["remote_presents"], 0)
            self.assertEqual(set(run["log_window_bytes"]), {"client.log", "server.log"})
            for name, (start, end) in run["log_window_bytes"].items():
                self.assertLessEqual(start, end)
                self.assertLessEqual(end, (out / run["logs"] / name).stat().st_size)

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

    def test_gpu_acceptance_uses_complete_intervals(self):
        server = self.directory / "server.log"
        client = self.directory / "client.log"
        client.touch()
        report = ("[time] WayDisplay [stats]: video-gpu/interval: capture_attempts=7 export_ok=6 eligible=5 "
                  "encode_attempts=4 encode_ok=3 encode_failed=1 zero_copy_pct=75.0\n")
        server.write_text(report * 5)
        reports = live_runner.write_intervals(self.directory, client, server, 0, 100, 1, server.stat().st_size - 1)
        self.assertEqual(len(reports), 3)
        args = unittest.mock.Mock(compositor_renderer="gles2", display_size="1920x1022")
        run = dict(active_renderer="gles2", encoder_policy="vaapi", initial_output=args.display_size)
        with self.assertRaises(live_runner.RunFailure):
            live_runner.check_gpu_encode(args, dict(run, **live_runner.gpu_metrics(reports[:1])))
        reports[0]["fields"]["encode_ok"] = "1000"
        run.update(live_runner.gpu_metrics(reports))
        self.assertEqual(run["gpu_intervals"], 2)
        self.assertEqual(run["gpu_encode_ok"], 6)
        self.assertEqual(run["gpu_encode_failed"], 2)
        live_runner.check_gpu_encode(args, run)
        for key, value in (("active_renderer", "pixman"), ("active_renderer", "vulkan"),
                           ("encoder_policy", "software"), ("initial_output", "800x600"),
                           ("gpu_export_ok", 0), ("gpu_eligible", 0), ("gpu_encode_ok", 0)):
            with self.subTest(key=key), self.assertRaises(live_runner.RunFailure):
                live_runner.check_gpu_encode(args, {**run, key: value})
        reports[-1]["fields"]["encode_ok"] = "truncated"
        incomplete = live_runner.gpu_metrics(reports)
        with self.assertRaisesRegex(live_runner.RunFailure, "malformed"):
            live_runner.check_gpu_encode(args, dict(incomplete, active_renderer="gles2", encoder_policy="vaapi",
                                                    initial_output=args.display_size))

    def test_gpu_request_does_not_accept_policy_alone(self):
        server = SERVER.replace("tcp=127.0.0.1:5000", "tcp=127.0.0.1:5000 output=1280x720 renderer=gles2 video_encoder_policy=vaapi")
        self.binary("waydisplay-server", server)
        self.binary("waydisplay-client", CLIENT +
                    '        print("video stream negotiation: enabled codec=h265 transport=tcp", flush=True)\n'
                    '        print(f"perf-video-frame: presented_ns={time.monotonic_ns()} epoch=2 frame=3", flush=True)\n')
        workload = self.binary("workload", "#!/bin/sh\nexit 0\n")
        out = self.directory / "gpu"
        with unittest.mock.patch("sys.argv", [
            "live_runner", "--plaintext", str(self.directory), "--workload", workload, "--out", str(out),
            "--duration", ".12", "--warmup", "0", "--repeats", "1", "--input-timeout", ".01",
            "--require-gpu-encode", "--video-mode", "force", "--compositor-renderer", "gles2",
        ]):
            self.assertEqual(live_runner.main(), 1)
        report = json.loads((out / "manifest.json").read_text())
        argv = report["profiles"]["plaintext"]["server"]
        self.assertEqual(argv[argv.index("--video-encoder") + 1], "vaapi")
        run = report["runs"][0]
        self.assertGreater(run["video_presents"], 0)
        self.assertEqual(run["active_renderer"], "gles2")
        self.assertEqual(run["status"], "insufficient")

    def test_comparison_requires_matched_workload_and_uses_successes(self):
        build = {"CMAKE_BUILD_TYPE": "Release", "CMAKE_C_COMPILER": "gcc", "CMAKE_CXX_COMPILER": "g++",
                 "CMAKE_C_FLAGS": "", "CMAKE_CXX_FLAGS": "", "CMAKE_C_FLAGS_RELEASE": "-O3",
                 "WAYDISPLAY_ENABLE_SANITIZERS": "OFF", "WAYDISPLAY_INSTRUMENT_IO_URING": "OFF",
                 "WAYDISPLAY_LOG_LEVEL": "STATS", "WAYDISPLAY_ENABLE_AUDIO": "ON"}
        baseline = {"schema": 2, "profiles": {"full": {"cmake": build}}, "options": {"duration": 5}, "runs": [
            {"profile": "full", "status": "passed", "remote_present_fps": 10},
            {"profile": "full", "status": "failed", "remote_present_fps": 100}]}
        current = dict(baseline, runs=[{"profile": "full", "status": "passed", "remote_present_fps": 15}])
        self.assertEqual(live_runner.compare_results(current, baseline)[0]["delta"], 5)
        with self.assertRaises(live_runner.RunFailure):
            live_runner.compare_results(dict(current, options={"duration": 6}), baseline)

        with self.assertRaisesRegex(live_runner.RunFailure, "require_gpu_encode"):
            live_runner.compare_results(dict(current, options={"duration": 5, "require_gpu_encode": True}), baseline)
        for key, value in (("CMAKE_BUILD_TYPE", "Debug"), ("CMAKE_C_COMPILER", "clang"),
                           ("CMAKE_C_FLAGS_RELEASE", "-O1"), ("WAYDISPLAY_ENABLE_SANITIZERS", "ON"),
                           ("WAYDISPLAY_INSTRUMENT_IO_URING", "ON"), ("WAYDISPLAY_ENABLE_AUDIO", "OFF")):
            with self.subTest(setting=key), self.assertRaisesRegex(live_runner.RunFailure, key):
                live_runner.compare_results(dict(current, profiles={"full": {"cmake": {**build, key: value}}}), baseline)
        for bad in (dict(baseline, schema=1), dict(baseline, profiles={"full": {}})):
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
