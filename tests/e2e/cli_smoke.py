#!/usr/bin/env python3
"""Hydrocap CLI end-to-end smoke & acceptance verification script.

Covers:
  - AC-01: `--devices` and `--devices --json` schema and monitor discovery
  - AC-02: `--record --duration 2` produces a playable MP4 file
  - AC-04/05/06: N rounds (default 20) of `--start` -> `--status` -> `--stop` -> idle check
  - AC-07/08: Exit codes (2 for invalid args, 5 for idle --stop and concurrent --start)
  - AC-22: Crash recovery (kill active worker PID -> `.part` present -> `--recover --rename`)
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any


EXIT_OK = 0
EXIT_USAGE = 2
EXIT_STATE_CONFLICT = 5

REQUIRED_STATUS_KEYS = {
    "state",
    "duration_sec",
    "frames_written",
    "avg_fps",
    "mem_mb",
    "cpu_pct",
    "paused",
    "dropped_frames",
}

REQUIRED_DEVICE_KEYS = {
    "type",
    "id",
    "name",
    "default",
    "width",
    "height",
    "sampleRate",
    "channels",
}


class SmokeError(RuntimeError):
    """Raised when an E2E acceptance assertion fails."""


def session_file_path() -> Path:
    local_app_data = os.environ.get("LOCALAPPDATA", "")
    if local_app_data:
        return Path(local_app_data) / "hydrocap" / "session.json"
    return Path("hydrocap_session.json")


def run_cli(
    cli: Path,
    args: list[str],
    timeout: float = 30.0,
) -> subprocess.CompletedProcess[str]:
    cmd = [str(cli), *args]
    return subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        raise SmokeError(msg)


def parse_single_line_json(stdout: str, label: str) -> Any:
    lines = [line for line in stdout.splitlines() if line.strip()]
    assert_true(
        len(lines) == 1,
        f"{label}: expected single-line JSON on stdout, got {len(lines)} lines: {stdout!r}",
    )
    try:
        return json.loads(lines[0])
    except json.JSONDecodeError as exc:
        raise SmokeError(f"{label}: invalid JSON {lines[0]!r}: {exc}") from exc


def validate_status_schema(data: Any, expected_state: str | None = None) -> dict[str, Any]:
    assert_true(isinstance(data, dict), f"--status output is not a JSON object: {data!r}")
    missing = REQUIRED_STATUS_KEYS - set(data.keys())
    assert_true(not missing, f"--status missing keys {sorted(missing)}: {data!r}")
    assert_true(
        data["state"] in ("recording", "idle"),
        f"--status invalid state {data['state']!r}",
    )
    assert_true(isinstance(data["duration_sec"], int), f"duration_sec not int: {data!r}")
    assert_true(isinstance(data["frames_written"], int), f"frames_written not int: {data!r}")
    assert_true(
        isinstance(data["avg_fps"], (int, float)),
        f"avg_fps not number: {data!r}",
    )
    assert_true(isinstance(data["mem_mb"], int), f"mem_mb not int: {data!r}")
    assert_true(isinstance(data["cpu_pct"], int), f"cpu_pct not int: {data!r}")
    assert_true(isinstance(data["paused"], bool), f"paused not bool: {data!r}")
    assert_true(isinstance(data["dropped_frames"], int), f"dropped_frames not int: {data!r}")
    if expected_state is not None:
        assert_true(
            data["state"] == expected_state,
            f"expected state={expected_state!r}, got {data['state']!r} ({data!r})",
        )
    if data["state"] == "recording":
        assert_true(
            isinstance(data.get("output"), str) and bool(data["output"]),
            f"recording status missing non-empty output path: {data!r}",
        )
    return data


def probe_media(ffprobe: Path | None, media_path: Path, min_duration: float = 0.05) -> None:
    assert_true(media_path.is_file(), f"output file does not exist: {media_path}")
    size = media_path.stat().st_size
    assert_true(size > 0, f"output file is empty: {media_path}")
    if ffprobe is None:
        return
    proc = subprocess.run(
        [
            str(ffprobe),
            "-v",
            "error",
            "-print_format",
            "json",
            "-show_format",
            "-show_streams",
            str(media_path),
        ],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=20.0,
    )
    assert_true(
        proc.returncode == 0,
        f"ffprobe failed on {media_path} (rc={proc.returncode}): {proc.stderr}",
    )
    info = json.loads(proc.stdout)
    streams = info.get("streams", [])
    video_streams = [s for s in streams if s.get("codec_type") == "video"]
    assert_true(bool(video_streams), f"no video stream found in {media_path}: {info!r}")
    fmt = info.get("format", {})
    duration_raw = fmt.get("duration") or video_streams[0].get("duration")
    if duration_raw is not None:
        duration = float(duration_raw)
        assert_true(
            duration >= min_duration,
            f"media duration too short ({duration:.3f}s < {min_duration:.3f}s): {media_path}",
        )


def wait_for_recording_frames(
    cli: Path,
    min_frames: int,
    timeout: float = 10.0,
) -> dict[str, Any]:
    deadline = time.monotonic() + timeout
    last_status: dict[str, Any] = {}
    while time.monotonic() < deadline:
        res = run_cli(cli, ["--status"])
        assert_true(
            res.returncode == EXIT_OK,
            f"--status failed while recording (rc={res.returncode}): {res.stderr}",
        )
        last_status = validate_status_schema(parse_single_line_json(res.stdout, "--status"))
        if last_status["state"] == "recording" and last_status["frames_written"] >= min_frames:
            return last_status
        time.sleep(0.15)
    raise SmokeError(
        f"timed out waiting for state=recording and frames_written>={min_frames}; last={last_status!r}"
    )


def ensure_idle(cli: Path, label: str) -> None:
    res = run_cli(cli, ["--status"])
    assert_true(res.returncode == EXIT_OK, f"{label}: --status failed: {res.stderr}")
    validate_status_schema(parse_single_line_json(res.stdout, f"{label} --status"), "idle")


def force_kill_pid(pid: int) -> None:
    if os.name == "nt":
        proc = subprocess.run(
            ["taskkill", "/F", "/PID", str(pid)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=15.0,
        )
        assert_true(
            proc.returncode == 0,
            f"taskkill /F /PID {pid} failed (rc={proc.returncode}): {proc.stdout} {proc.stderr}",
        )
    else:
        os.kill(pid, 9)


def read_session_pid() -> int:
    path = session_file_path()
    assert_true(path.is_file(), f"session.json not found at {path}")
    data = json.loads(path.read_text(encoding="utf-8"))
    pid = data.get("pid")
    assert_true(isinstance(pid, int) and pid > 0, f"invalid pid in session.json: {data!r}")
    return pid


def check_ac01_devices(cli: Path) -> None:
    print("[AC-01] Checking --devices and --devices --json...")
    plain = run_cli(cli, ["--devices"])
    assert_true(plain.returncode == EXIT_OK, f"--devices failed (rc={plain.returncode}): {plain.stderr}")
    assert_true(bool(plain.stdout.strip()), "--devices returned empty stdout")

    as_json = run_cli(cli, ["--devices", "--json"])
    assert_true(
        as_json.returncode == EXIT_OK,
        f"--devices --json failed (rc={as_json.returncode}): {as_json.stderr}",
    )
    devices = parse_single_line_json(as_json.stdout, "--devices --json")
    assert_true(isinstance(devices, list) and len(devices) > 0, f"expected non-empty list: {devices!r}")
    monitors = [d for d in devices if isinstance(d, dict) and d.get("type") == "monitor"]
    assert_true(bool(monitors), f"no monitor device reported: {devices!r}")
    for dev in devices:
        missing = REQUIRED_DEVICE_KEYS - set(dev.keys())
        assert_true(not missing, f"device missing keys {sorted(missing)}: {dev!r}")
    print(f"  PASS ({len(devices)} devices, {len(monitors)} monitor(s))")


def check_ac02_foreground_record(cli: Path, ffprobe: Path | None, workdir: Path, audio: str) -> None:
    print("[AC-02] Checking --record --duration 2...")
    out_path = workdir / "ac02_record.mp4"
    res = run_cli(
        cli,
        ["--record", "--duration", "2", "--audio", audio, "--output", str(out_path)],
        timeout=45.0,
    )
    assert_true(
        res.returncode == EXIT_OK,
        f"--record failed (rc={res.returncode}): stdout={res.stdout!r} stderr={res.stderr!r}",
    )
    reported = res.stdout.strip().splitlines()[-1] if res.stdout.strip() else ""
    assert_true(bool(reported), "--record did not print output path to stdout")
    probe_media(ffprobe, Path(reported), min_duration=0.8)
    ensure_idle(cli, "after AC-02")
    print(f"  PASS ({Path(reported).name}, {Path(reported).stat().st_size} bytes)")


def check_ac04_05_06_rounds(
    cli: Path,
    ffprobe: Path | None,
    workdir: Path,
    rounds: int,
    hold_sec: float,
    audio: str,
    probe_all: bool,
) -> None:
    print(f"[AC-04/05/06] Running {rounds} start/status/stop round(s)...")
    for idx in range(1, rounds + 1):
        out_path = workdir / f"round_{idx:02d}.mp4"
        started = run_cli(
            cli,
            ["--start", "--audio", audio, "--output", str(out_path)],
            timeout=30.0,
        )
        assert_true(
            started.returncode == EXIT_OK,
            f"round {idx}: --start failed (rc={started.returncode}): {started.stderr}",
        )
        status = wait_for_recording_frames(cli, min_frames=1, timeout=10.0)
        if hold_sec > 0:
            time.sleep(hold_sec)
            mid = run_cli(cli, ["--status"])
            assert_true(mid.returncode == EXIT_OK, f"round {idx}: --status failed: {mid.stderr}")
            status = validate_status_schema(parse_single_line_json(mid.stdout, f"round {idx} --status"), "recording")

        stopped = run_cli(cli, ["--stop"], timeout=30.0)
        assert_true(
            stopped.returncode == EXIT_OK,
            f"round {idx}: --stop failed (rc={stopped.returncode}): {stopped.stderr}",
        )
        reported = stopped.stdout.strip().splitlines()[-1] if stopped.stdout.strip() else ""
        assert_true(bool(reported), f"round {idx}: --stop printed empty stdout")
        should_probe = probe_all or idx in (1, rounds)
        probe_media(ffprobe if should_probe else None, Path(reported), min_duration=0.05)
        ensure_idle(cli, f"round {idx}")
        if idx in (1, rounds) or idx % 5 == 0:
            print(
                f"  round {idx}/{rounds}: frames={status['frames_written']} "
                f"fps={status['avg_fps']} mem={status['mem_mb']}MB size={Path(reported).stat().st_size}B"
            )
    print(f"  PASS ({rounds}/{rounds} rounds clean)")


def check_ac07_08_exit_codes(cli: Path, workdir: Path, audio: str) -> None:
    print("[AC-07/08] Checking exit codes (idle --stop, invalid args, concurrent --start)...")
    ensure_idle(cli, "before AC-07/08")

    idle_stop = run_cli(cli, ["--stop"])
    assert_true(
        idle_stop.returncode == EXIT_STATE_CONFLICT,
        f"idle --stop expected rc={EXIT_STATE_CONFLICT}, got {idle_stop.returncode}: {idle_stop.stderr}",
    )

    bad_flag = run_cli(cli, ["--unknown-nonexistent-flag"])
    assert_true(
        bad_flag.returncode == EXIT_USAGE,
        f"invalid flag expected rc={EXIT_USAGE}, got {bad_flag.returncode}: {bad_flag.stderr}",
    )

    missing_dur = run_cli(cli, ["--record", "--output", str(workdir / "bad.mp4")])
    assert_true(
        missing_dur.returncode == EXIT_USAGE,
        f"--record without --duration expected rc={EXIT_USAGE}, got {missing_dur.returncode}: {missing_dur.stderr}",
    )

    out_path = workdir / "ac08_concurrent.mp4"
    first = run_cli(cli, ["--start", "--audio", audio, "--output", str(out_path)], timeout=30.0)
    assert_true(first.returncode == EXIT_OK, f"first --start failed: {first.stderr}")
    stop_res: subprocess.CompletedProcess[str] | None = None
    body_failed = False
    try:
        second = run_cli(
            cli,
            ["--start", "--audio", audio, "--output", str(workdir / "ac08_second.mp4")],
            timeout=20.0,
        )
        assert_true(
            second.returncode == EXIT_STATE_CONFLICT,
            f"concurrent --start expected rc={EXIT_STATE_CONFLICT}, got {second.returncode}: {second.stderr}",
        )
    except BaseException:
        body_failed = True
        raise
    finally:
        stop_res = run_cli(cli, ["--stop"], timeout=30.0)
        if not body_failed:
            assert_true(stop_res.returncode == EXIT_OK, f"cleanup --stop failed: {stop_res.stderr}")
    ensure_idle(cli, "after AC-07/08")
    print("  PASS (exit codes 2 and 5 verified)")


def check_ac22_crash_recovery(cli: Path, ffprobe: Path | None, workdir: Path, audio: str) -> None:
    print("[AC-22] Checking crash recovery (kill worker -> .part -> --recover --rename)...")
    recover_dir = workdir / "ac22_recover"
    recover_dir.mkdir(parents=True, exist_ok=True)
    target = recover_dir / "crashed.mp4"

    started = run_cli(cli, ["--start", "--audio", audio, "--output", str(target)], timeout=30.0)
    assert_true(started.returncode == EXIT_OK, f"AC-22 --start failed: {started.stderr}")

    wait_for_recording_frames(cli, min_frames=5, timeout=12.0)
    time.sleep(0.6)
    pid = read_session_pid()
    force_kill_pid(pid)

    # Wait briefly for OS process cleanup & handle closure
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        st = run_cli(cli, ["--status"])
        if st.returncode == EXIT_OK:
            parsed = parse_single_line_json(st.stdout, "AC-22 post-kill --status")
            if parsed.get("state") == "idle":
                break
        time.sleep(0.2)
    ensure_idle(cli, "AC-22 post-kill")

    parts = list(recover_dir.glob("*.part"))
    assert_true(bool(parts), f"AC-22: expected .part file in {recover_dir}, found {list(recover_dir.iterdir())}")

    rec = run_cli(cli, ["--recover", "--rename", "--dir", str(recover_dir)], timeout=30.0)
    assert_true(
        rec.returncode == EXIT_OK,
        f"AC-22 --recover failed (rc={rec.returncode}): stdout={rec.stdout!r} stderr={rec.stderr!r}",
    )
    report = parse_single_line_json(rec.stdout, "AC-22 --recover")
    assert_true(
        isinstance(report, dict) and report.get("recovered", 0) >= 1 and report.get("failed", 0) == 0,
        f"AC-22 unexpected recovery report: {report!r}",
    )

    mp4s = [p for p in recover_dir.glob("*.mp4") if p.is_file()]
    assert_true(bool(mp4s), f"AC-22: no recovered .mp4 found in {recover_dir}: {list(recover_dir.iterdir())}")
    probe_media(ffprobe, mp4s[0], min_duration=0.05)
    print(f"  PASS (killed pid={pid}, recovered={report['recovered']}, file={mp4s[0].name})")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Hydrocap CLI E2E smoke & acceptance runner.")
    parser.add_argument("--cli", required=True, type=Path, help="Path to hydrocap_cli executable.")
    parser.add_argument("--ffprobe", type=Path, default=None, help="Optional path to ffprobe executable.")
    parser.add_argument("--rounds", type=int, default=20, help="Number of start/status/stop rounds (default: 20).")
    parser.add_argument(
        "--round-hold",
        type=float,
        default=0.25,
        help="Seconds to hold each background recording round after first frame (default: 0.25).",
    )
    parser.add_argument(
        "--soak",
        action="store_true",
        help="Soak mode: hold each round for 5s and probe every output file.",
    )
    parser.add_argument(
        "--audio",
        choices=("none", "mic", "system", "mix"),
        default="none",
        help="Audio mode for smoke recordings (default: none).",
    )
    parser.add_argument(
        "--keep-temp",
        action="store_true",
        help="Keep temporary recordings directory after completion.",
    )
    args = parser.parse_args(argv)

    cli = args.cli.resolve()
    if not cli.is_file():
        print(f"ERROR: hydrocap_cli not found at {cli}", file=sys.stderr)
        return 2

    ffprobe: Path | None = None
    if args.ffprobe is not None:
        ffprobe = args.ffprobe.resolve()
        if not ffprobe.is_file():
            print(f"ERROR: ffprobe not found at {ffprobe}", file=sys.stderr)
            return 2

    hold_sec = 5.0 if args.soak else max(0.0, args.round_hold)
    probe_all = args.soak

    workdir = Path(tempfile.mkdtemp(prefix="hydrocap_e2e_"))
    started_at = time.monotonic()
    try:
        ensure_idle(cli, "pre-check")
        check_ac01_devices(cli)
        check_ac02_foreground_record(cli, ffprobe, workdir, args.audio)
        check_ac04_05_06_rounds(cli, ffprobe, workdir, args.rounds, hold_sec, args.audio, probe_all)
        check_ac07_08_exit_codes(cli, workdir, args.audio)
        check_ac22_crash_recovery(cli, ffprobe, workdir, args.audio)
        elapsed = time.monotonic() - started_at
        print(f"\nALL E2E CHECKS PASSED in {elapsed:.1f}s (rounds={args.rounds}).")
        return 0
    except SmokeError as exc:
        print(f"\nE2E FAILURE: {exc}", file=sys.stderr)
        try:
            run_cli(cli, ["--stop"], timeout=15.0)
        except Exception:
            pass
        return 1
    except BaseException as exc:
        print(f"\nE2E UNEXPECTED ERROR ({type(exc).__name__}): {exc}", file=sys.stderr)
        try:
            run_cli(cli, ["--stop"], timeout=15.0)
        except Exception:
            pass
        if isinstance(exc, KeyboardInterrupt):
            return 130
        return 1
    finally:
        if not args.keep_temp:
            shutil.rmtree(workdir, ignore_errors=True)
        else:
            print(f"Temporary files kept at: {workdir}")


if __name__ == "__main__":
    raise SystemExit(main())
