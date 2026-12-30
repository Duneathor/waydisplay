import io
import json
import os
import subprocess
from pathlib import Path
import tempfile
import unittest

from unittest.mock import patch

import run
from windows_video import measure, input_metrics, pointer_offsets
from tile_latency import check_output_mode, measure as measure_tiles, measure_cadence
from report import ctest_result, endpoint, event, summary
from gpu_probe import probe_nvenc, probe_vaapi, vaapi_paths, vaapi_prime_codecs
from run import CASES, execute, live_command, nvenc_cases, step_environment, vaapi_prime_cases
from seccomp_profile import profile


class RegressionTest(unittest.TestCase):
    def test_desktop_results(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(run, "OUT", Path(folder)):
            for case, metrics in (("taskbar", {"windows": 3, "rendered_strip_checks": 6}),
                                  ("private-bus", {"distinct_buses": 3})):
                step = dict(name=case, log=case + ".log", status="passed", exit_code=0)
                (run.OUT / step["log"]).write_text(json.dumps(metrics))
                run.collect(step)
                self.assertEqual(summary(dict(steps=[step]))["steps"][case], dict(metrics, status="passed", exit_code=0))
                step["exit_code"] = 1
                with self.assertRaises(ValueError):
                    run.collect(step)

    def test_windows_video_metrics(self):
        log = "Video negotiation: codec=av1 decoder=software\n"
        with self.assertRaises(ValueError):
            measure(log + "Presented first tile update\n", "av1", 10)
        log += "".join(f"windows-video time_us={i * 1000000} frame={i + 1} decode_us={i * 1000} "
                       f"present_us=12000 skipped={i // 4} bytes={i * 1024}\n" for i in range(11))
        sample = measure(log, "av1", 10)
        self.assertEqual(sample["decode_p50_ms"], 5)
        self.assertEqual(sample["present_p95_ms"], 12)
        self.assertEqual(sample["video_payload_kib_s"], 1)
        self.assertEqual(sample["superseded"], 2)
        for codec, seconds in [("h265", 10), ("av1", 25)]:
            with self.assertRaises(ValueError):
                measure(log, codec, seconds)

    def test_windows_input_correlation(self):
        import tempfile
        from pathlib import Path
        with tempfile.TemporaryDirectory() as folder:
            viewer, server = Path(folder) / "viewer", Path(folder) / "server"
            viewer.write_text("perf-input: sequence=7 offered_ns=10000000 queued=1\n"
                              "perf-input: sequence=8 offered_ns=11000000 queued=1\n"
                              "perf-video-frame: presented_ns=15000000 epoch=1 frame=3\n"
                              "perf-video-frame: presented_ns=34000000 epoch=2 frame=3\n")
            server.write_text("perf-video-input: epoch=2 frame=3 sequence=7\n")
            metrics = input_metrics(viewer, server, "windows-video time_us=1\nwindows-video time_us=60000")
            self.assertEqual(metrics["inputs_correlated"], 1)
            self.assertEqual(metrics["inputs_without_correlation"], 1)
            self.assertEqual(metrics["input_p95_ms"], 24)

    def test_paired_input(self):
        samples = list(pointer_offsets(12, 8, 1234))
        self.assertEqual(samples, list(pointer_offsets(12, 8, 1234)))
        self.assertNotEqual(samples, list(pointer_offsets(12, 8, 1235)))
        self.assertEqual(len(samples), 96)
        self.assertTrue(all(i / 8 < v < (i + 1) / 8 for i, v in enumerate(samples)))

    def test_output_mode_window(self):
        default = b"updated headless output mode to 1920x1080 refresh=60.000Hz\n"
        active = b"updated headless output mode to 1920x1080 refresh=24.000Hz\n"
        log = default + active + b"frame\n" + default + active
        start = len(default + active)
        check_output_mode(log, start, start + 6, "1920x1080", 24)
        with self.assertRaises(ValueError):
            check_output_mode(log, start, len(log), "1920x1080", 24)
        with self.assertRaises(ValueError):
            check_output_mode(log, start, start + 6, "1920x1080", 120)

    def test_tile_cadence(self):
        source = (b"perf-workload-step=1 ts=100\n"
                  b"perf-capture: start_ns=110 worker_ns=120 read_ns=130 stream_ns=140 end_ns=1perf-workload-step=2 ts=200\n60 changed=8 processed=1 pending=3\n"
                  b"perf-capture: start_ns=210 worker_ns=220 read_ns=235 stream_ns=240 end_ns=270 changed=8 processed=1 pending=0\n"
                  b"perf-capture: start_ns=310 worker_ns=320 read_ns=330 stream_ns=340 end_ns=35 changed=8 processed=1 pending=0\n")
        viewer = b"perf-frame: presented_ns=155\nperf-frame: presented_ns=185\nperf-frame: presented_ns=280\n"
        samples = {}
        metrics = measure_cadence(source, viewer, 0.5, samples)
        self.assertEqual(metrics["drained_capture_fps"], 2)
        self.assertEqual(metrics["capture_fps"], 4)
        self.assertEqual(samples["encode_enqueue_ns"], [20, 30])
        self.assertEqual(samples["frame_interval_ns"], [30, 95])
        self.assertEqual(samples["source_interval_ns"], [100])
        self.assertIsNone(measure_cadence(b"", b"", 1, {})["frame_interval_p99_ms"])

    def test_tile_latency(self):
        window = ("perf-input: sequence=5 offered_ns=3000000 queued=1\n"
                  "perf-input: sequence=6 offered_ns=4000000 queued=1\n"
                  "perf-input: sequence=7 offered_ns=5000000 queued=0\n"
                  "perf-tile-receive: sequence=5 received_ns=5000000 processing_ns=6000000\n"
                  "perf-tile-receive: sequence=5 received_ns=8000000 processing_ns=9000000\n")
        viewer = window + "perf-present: sequence=5 presented_ns=3003000000\n"
        server = "perf-tile-input: sequence=5 injected_ns=9000000000 enqueue_ns=9004000000\n"
        metrics = measure_tiles(window, viewer, server)
        self.assertEqual(metrics["inputs_without_correlation"], 1)
        self.assertEqual(metrics["input_p95_ms"], 3000)
        self.assertEqual(metrics["input_receive_p95_ms"], 2)
        self.assertEqual(metrics["receive_processing_p95_ms"], 1)
        self.assertEqual(metrics["receive_present_p95_ms"], 2998)
        self.assertEqual(metrics["server_inject_enqueue_p95_ms"], 4)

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

    def test_nvenc_pairs(self):
        pairs = nvenc_cases(["h264", "h265"])
        self.assertEqual(len(pairs), 4)
        commands = []
        for name in ("nvenc-h264-prime", "nvenc-h264-upload"):
            cmd = live_command(name, pairs[name], 25, Path("/installed"))
            self.assertNotIn("--software-video", cmd)
            self.assertEqual(cmd[cmd.index("--compositor-renderer") + 1], "gles2")
            self.assertEqual(cmd[cmd.index("--nvenc-path") + 1], name.split("-")[-1])
            commands.append([x for x in cmd if x not in ("prime", "upload") and x != Path("/results") / name])
        self.assertEqual(commands[0], commands[1])
        steps = [dict(name="nvenc-h264-" + path, status="passed", metrics=dict(server_cpu_percent=cpu,
                      gpu_nvenc_prime_ok=count)) for path, cpu, count in (("prime", 24, 383), ("upload", 62, 0))]
        out = summary(dict(steps=steps))
        self.assertEqual(out["prime_minus_upload"]["h264"]["server_cpu_percent"], -38)
        self.assertEqual(out["steps"]["nvenc-h264-prime"]["gpu_nvenc_prime_ok"], 383)
        steps[0]["status"] = "failed"
        self.assertFalse(summary(dict(steps=steps))["prime_minus_upload"])

    def test_discovery(self):
        # Simulate sysfs and Docker, while exercising the launcher's selection
        # and device arguments without mknod, GPU access or a Docker daemon.
        script = r"""
            set -euo pipefail
            source ./gpu.sh
            out=$1
            shift
            image=arch
            node= nvnode= nvuuid=
            suite_args=() requested_codecs=() nvcodecs=()
            valid_render_node() { return 0; }
            stat() { echo 987; }
            render_vendor() {
                case $1 in
                    *128) echo 0x1002 ;;
                    *129|*132) echo 0x10de ;;
                    *) echo 0x8086 ;;
                esac
            }
            nvidia_uuid() { echo "$1" >> "$out/smi"; echo GPU-abcd; }
            docker() {
                [[ $* == *"--network none"* && $* == *"--group-add 987"* && $* == *"--device "* ]] || return 3
                case $* in
                    *"nvenc /dev/dri/renderD129"*)
                        [[ $* == *"--gpus device=GPU-abcd"* ]] || return 4
                        echo "2 h264 h265" ;;
                    *"vaapi /dev/dri/renderD128"*)
                        [[ $* != *"--gpus"* ]] || return 5
                        echo "52 h264:both h265:both av1:decode" ;;
                    *"vaapi /dev/dri/renderD130"*) echo "10 h264:decode" ;;
                    *) return 1 ;;
                esac
            }
            discover_gpus "$@"
            echo "$node|$nvnode|${nvcodecs[*]}"
        """
        for devices, expected in (
            ([], "||"),
            ([128], "/dev/dri/renderD128||"),
            ([129], "|/dev/dri/renderD129|h264 h265"),
            ([130, 131, 128, 129], "/dev/dri/renderD128|/dev/dri/renderD129|h264 h265"),
            ([128, 132], "/dev/dri/renderD128||"),
            ([131, 132], "||"),
        ):
            with self.subTest(devices=devices), tempfile.TemporaryDirectory() as tmp:
                result = subprocess.run(["bash", "-c", script, "test", tmp, *(f"/dev/dri/renderD{d}" for d in devices)],
                                        cwd=Path(__file__).resolve().parent, capture_output=True, text=True, check=True)
                self.assertEqual(result.stdout.splitlines()[-1], expected)
                if not {129, 132}.intersection(devices):
                    self.assertFalse((Path(tmp) / "smi").exists())

    def test_vaapi_prime_selection(self):
        text = ("VAProfileH264High : VAEntrypointEncSliceLP\n"
                "VAProfileH264High : VAEntrypointVLD\n"
                "VAProfileAV1Profile0 : VAEntrypointVLD\n")
        self.assertFalse(vaapi_prime_codecs(text, vaapi_paths(text)))
        result = subprocess.CompletedProcess([], 0, text + "VAProfileNone : VAEntrypointVideoProc\n")
        with patch("gpu_probe.subprocess.run", return_value=result) as probe:
            paths, prime = probe_vaapi("/dev/dri/renderD129", io.StringIO())
            self.assertIn("/dev/dri/renderD129", probe.call_args.args[0])
        self.assertEqual(paths, {"h264": "both", "av1": "decode"})
        self.assertEqual(prime, ["h264"])
        cases = vaapi_prime_cases(prime)
        self.assertEqual(list(cases), ["vaapi-h264-prime"])
        command = live_command("vaapi-h264-prime", cases["vaapi-h264-prime"], 25, Path("/installed"))
        self.assertIn("--require-gpu-encode", command)
        self.assertNotIn("--software-video", command)
        self.assertEqual(command[command.index("--compositor-renderer") + 1], "gles2")
        result.returncode = 1
        with patch("gpu_probe.subprocess.run", return_value=result), self.assertRaises(ValueError):
            probe_vaapi("/dev/dri/renderD129", io.StringIO())

    def test_nvenc_probe_requires_data(self):
        values = [subprocess.CompletedProcess([], 0, b"frame"), subprocess.CompletedProcess([], 0, b""),
                  subprocess.CompletedProcess([], 1, b"partial"), subprocess.TimeoutExpired("ffmpeg", 20)]
        with patch("gpu_probe.subprocess.run", side_effect=values):
            self.assertEqual(probe_nvenc(["h264", "h265", "av1"], io.StringIO()), ["h264"])
            self.assertEqual(probe_nvenc(["av1"], io.StringIO()), [])

    def test_distinct_renderers(self):
        with patch.dict(os.environ, {"LIBGL_ALWAYS_SOFTWARE": "1"}):
            for name, node in (("nvenc-h265-prime", "renderD128"), ("vaapi-h264-prime", "renderD129")):
                env = step_environment(name, "renderD128", "renderD129")
                self.assertEqual(env["WLR_RENDER_DRM_DEVICE"], node)
                self.assertNotIn("LIBGL_ALWAYS_SOFTWARE", env)
            self.assertIsNone(step_environment("tiles", "renderD128", "renderD129"))
            self.assertIn("LIBGL_ALWAYS_SOFTWARE", os.environ)

    def test_detected_matrix_report(self):
        # Drive the real argument parser, case planner and report writers.
        # Two VAAPI encoders and an AV1 decoder make 17 live cases. An
        # NVIDIA GPU with two encoders adds four more on a mixed system.
        for amd, nvidia, count in ((False, False, 15), (True, False, 17), (False, True, 19), (True, True, 21)):
            with self.subTest(amd=amd, nvidia=nvidia), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                out = root / "out"
                out.mkdir()
                (root / "packages.txt").touch()
                argv = ["run.py", "--gpu-mode", "auto"]
                if amd:
                    argv += ["--render-node", "/dev/dri/renderD129"]
                if nvidia:
                    argv += ["--nvenc-node", "/dev/dri/renderD128", "--nvenc-codec", "h264", "--nvenc-codec", "h265"]
                profiles = ({"h264": "both", "h265": "encode", "av1": "decode"}, ["h264", "h265"])
                with patch.object(run, "ROOT", root), patch.object(run, "OUT", out), patch("sys.argv", argv), \
                        patch.dict(os.environ, {"XDG_RUNTIME_DIR": tmp}), patch.object(run, "probe_vaapi", return_value=profiles), \
                        patch.object(run, "execute", side_effect=lambda name, *_: dict(name=name, status="passed")) as execute_step:
                    self.assertEqual(run.main(), 0)
                result = json.loads((out / "summary.json").read_text())
                self.assertEqual(result["planned_live_seconds"], 25 * count)
                self.assertEqual("vaapi-h265-prime" in result["steps"], amd)
                self.assertNotIn("vaapi-av1-prime", result["steps"])
                self.assertEqual("nvenc-h264-upload" in result["steps"], nvidia)
                self.assertNotIn("nvenc-av1-prime", result["steps"])
                commands = {call.args[0]: call.args[1] for call in execute_step.call_args_list}
                for codec in ("h264", "h265", "av1"):
                    self.assertIn(codec, commands["windows-video-" + codec])
                self.assertEqual("--software-video" in commands["h264"], not amd)
                self.assertEqual("--vaapi-video" in commands["av1"], amd)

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
