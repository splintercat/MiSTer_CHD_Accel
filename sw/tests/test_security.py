#!/usr/bin/env python3
"""Security regression tests for chd_lookup.py and launcher shell scripts."""

import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
LOOKUP_PY = os.path.join(REPO_ROOT, "sw", "scripts", "chd_lookup.py")
CONVERTER_SH = os.path.join(REPO_ROOT, "sw", "scripts", "chd_converter.sh")
HOST_BUILD_DIR = os.path.join(REPO_ROOT, "sw", "build_host")
HOST_BIN = os.path.join(HOST_BUILD_DIR, "mister-chd-accel")

sys.path.insert(0, os.path.join(REPO_ROOT, "sw", "scripts"))
import chd_lookup  # noqa: E402


def test_lookup_system_allowlist():
    with tempfile.TemporaryDirectory() as td:
        for bad_sys in ("../../tmp/pwn", "../PSX", "PSX/../../x", "InvalidSys"):
            res = subprocess.run(
                [sys.executable, LOOKUP_PY, f"--system={bad_sys}", "--offline", f"--cache-dir={td}"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            assert res.returncode == 2, f"Expected exit 2 for system={bad_sys!r}, got {res.returncode}"
    print("[PASS] chd_lookup.py rejects path traversal & unknown --system values")


def test_lookup_https_only_and_no_insecure_curl():
    # fetch_text must refuse cleartext HTTP URLs outright
    assert chd_lookup.fetch_text("http://example.com/test") == ""
    assert chd_lookup.fetch_text("file:///etc/passwd") == ""

    with open(LOOKUP_PY, "r", encoding="utf-8") as f:
        src = f.read()
    assert "-fsSLk" not in src and '"-k"' not in src, "Insecure curl -k flag must not exist"
    assert "http://gnudb" not in src, "Cleartext HTTP GnuDB URL must not exist"
    print("[PASS] chd_lookup.py enforces HTTPS-only and strict TLS verification")


def test_lookup_leading_dash_arguments():
    with tempfile.TemporaryDirectory() as td:
        # Passing --title=--offline or --serial=-x in = form must not break argparse
        res = subprocess.run(
            [
                sys.executable, LOOKUP_PY,
                "--system=PSX",
                "--serial=-EVIL-FLAG",
                "--title=--help",
                "--offline",
                f"--cache-dir={td}",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        # Should exit 1 (cache miss) rather than 0 (--help triggered) or 2 (argparse error)
        assert res.returncode == 1, f"Expected cache-miss exit 1, got {res.returncode}: {res.stderr}"
    print("[PASS] chd_lookup.py safely accepts leading-dash metadata via --opt=val")


def test_shell_scripts_syntax():
    scripts = [
        os.path.join(REPO_ROOT, "sw", "scripts", "chd_converter.sh"),
        os.path.join(REPO_ROOT, "sw", "scripts", "chd_ripper.sh"),
        os.path.join(REPO_ROOT, "sw", "scripts", "chd_watcher.sh"),
        os.path.join(REPO_ROOT, "scripts", "build.sh"),
    ]
    for s in scripts:
        res = subprocess.run(["bash", "-n", s], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert res.returncode == 0, f"bash -n failed on {s}: {res.stderr.decode()}"
    print("[PASS] All shell scripts pass bash -n syntax check")


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _make_synthetic_cue_bin(folder, name="TestGame"):
    bin_name = f"{name}.bin"
    cue_name = f"{name}.cue"
    bin_path = os.path.join(folder, bin_name)
    cue_path = os.path.join(folder, cue_name)
    # 16 MODE1/2352 frames (2 full 8-frame hunks) with deterministic compressible content
    sync = bytes([0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00])
    with open(bin_path, "wb") as f:
        for i in range(16):
            # BCD MSF starting at 00:02:00 + i
            hdr = bytes([0x00, 0x02, ((i // 10) << 4) | (i % 10), 0x01])
            payload = bytes([(i + j) & 0xFF for j in range(64)]) * 32  # 2048 bytes
            edc_ecc = bytes(288)
            f.write(sync + hdr + payload + edc_ecc)
    with open(cue_path, "w", encoding="utf-8") as f:
        f.write(f'FILE "{bin_name}" BINARY\n')
        f.write("  TRACK 01 MODE1/2352\n")
        f.write("    INDEX 01 00:00:00\n")
    return cue_path, bin_path


def test_chd_test_wrapper():
    # 1. Verify POSIX awk telemetry parser works under BusyBox awk & mawk (if installed)
    sample_log = (
        "--------------------------------------------------------------------\n"
        "  Telemetry: Disc 1\n"
        "--------------------------------------------------------------------\n"
        "  Size         : 500.00 MiB -> 250.00 MiB (50.0% of raw)\n"
        "  Hunks        : 20000 total (cdzs=20000, cdfl=0, self=0, raw=0)\n"
        "  Throughput   : 10.00 MiB/s (conv 50.0s, ver 20.0s, wall 75.0s)\n"
        "  Bottleneck   : FPGA ZSTD (49.0% of conversion time)\n"
        "--------------------------------------------------------------------\n"
        "  Telemetry: Disc 2\n"
        "--------------------------------------------------------------------\n"
        "  Size         : 300.00 MiB -> 150.00 MiB (50.0% of raw)\n"
        "  Throughput   : 10.00 MiB/s (conv 30.0s, ver 10.0s, wall 45.0s)\n"
        "  Bottleneck   : ARM CPU (40.0% of conversion time)\n"
        "--------------------------------------------------------------------\n"
        "  Telemetry: Batch Overall\n"
        "--------------------------------------------------------------------\n"
        "  Size         : 800.00 MiB -> 400.00 MiB (50.0% of raw)\n"
        "  Throughput   : 10.00 MiB/s (conv 80.0s, ver 30.0s, wall 120.0s)\n"
        "  Bottleneck   : FPGA ZSTD (49.0% of conversion time)\n"
    )
    with tempfile.TemporaryDirectory() as td:
        log_path = os.path.join(td, "sample.log")
        with open(log_path, "w", encoding="utf-8") as f:
            f.write(sample_log)
        # Extract the parse_telemetry_log function and run it with BusyBox awk if available
        awk_bins = []
        if shutil.which("busybox"):
            bb_dir = os.path.join(td, "bb_bin")
            os.makedirs(bb_dir)
            bb_awk = os.path.join(bb_dir, "awk")
            with open(bb_awk, "w", encoding="utf-8") as f:
                f.write("#!/bin/sh\nexec busybox awk \"$@\"\n")
            os.chmod(bb_awk, 0o755)
            awk_bins.append(("busybox awk", bb_dir + ":" + os.environ.get("PATH", "")))
        if shutil.which("mawk"):
            mw_dir = os.path.join(td, "mw_bin")
            os.makedirs(mw_dir)
            os.symlink(shutil.which("mawk"), os.path.join(mw_dir, "awk"))
            awk_bins.append(("mawk", mw_dir + ":" + os.environ.get("PATH", "")))
        awk_bins.append(("default awk", os.environ.get("PATH", "")))

        for name, test_path in awk_bins:
            env = os.environ.copy()
            env["PATH"] = test_path
            cmd = (
                f'eval "$(awk \'/^parse_telemetry_log\\(\\) /{{f=1}} f{{print}} /^\\}}$/ && f{{exit}}\' '
                f'"{CONVERTER_SH}")"; parse_telemetry_log "{log_path}"'
            )
            res = subprocess.run(["bash", "-c", cmd], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            assert res.returncode == 0, f"{name} failed: {res.stderr.decode()}"
            cols = res.stdout.decode().strip().split("\t")
            assert cols == ["800.00", "400.00", "50.0%", "10.00 MiB/s", "80.0s", "30.0s", "120.0s", "FPGA ZSTD (49.0%)"], (
                f"{name} parsed unexpected columns: {cols}"
            )
    print("[PASS] chd_converter.sh parse_telemetry_log() passes BusyBox/mawk/default POSIX awk")

    if not os.path.isfile(HOST_BIN) or not os.access(HOST_BIN, os.X_OK):
        print("[SKIP] Host binary sw/build_host/mister-chd-accel not built; skipping live --chd-test E2E")
        return

    with tempfile.TemporaryDirectory() as td:
        lock_dir = os.path.join(td, "locks")
        os.makedirs(lock_dir)
        env = os.environ.copy()
        env["CHD_ACCEL_ASSET_DIR"] = HOST_BUILD_DIR
        env["CHD_ACCEL_LOCK_DIR"] = lock_dir

        # 2. Case A: Start from .chd only -> extract, benchmark sw + l3, restore exact .chd, clean up extracted files
        game_dir = os.path.join(td, "GameChdOnly")
        os.makedirs(game_dir)
        cue_p, bin_p = _make_synthetic_cue_bin(game_dir, "TestGame")
        res = subprocess.run(
            [HOST_BIN, "--cli", game_dir, "--sw"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        assert res.returncode == 0, f"Setup conversion failed: {res.stdout.decode()} {res.stderr.decode()}"
        chd_p = os.path.join(game_dir, "TestGame.chd")
        assert os.path.isfile(chd_p)
        orig_sha = _sha256_file(chd_p)
        os.remove(cue_p)
        os.remove(bin_p)

        res = subprocess.run(
            ["bash", CONVERTER_SH, "--test", game_dir, "--test-modes", "sw,l3", "--sw"],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        out = res.stdout.decode()
        assert res.returncode == 0, f"--test (chd-only) failed ({res.returncode}):\n{out}\n{res.stderr.decode()}"
        assert "**Orig `.chd`**" in out, f"Missing Orig .chd baseline row:\n{out}"
        assert "| `extract` |" in out, f"Missing extract row:\n{out}"
        assert "| `sw` |" in out and "| `l3` |" in out, f"Missing mode rows:\n{out}"
        assert "| ERR |" not in out and "FAILED" not in out, f"Unexpected parse error in table:\n{out}"
        assert sorted(os.listdir(game_dir)) == ["TestGame.chd"], f"Leftover files in {game_dir}: {os.listdir(game_dir)}"
        assert _sha256_file(chd_p) == orig_sha, "Original .chd was modified instead of restored untouched!"
        print("[PASS] --test on .chd-only folder extracts, benchmarks, restores exact .chd, and cleans up")

        # 3. Case B: Start from single .chd file path directly (also exercises --chd-test alias)
        res = subprocess.run(
            ["bash", CONVERTER_SH, "--chd-test", chd_p, "--test-modes=sw"],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        out = res.stdout.decode()
        assert res.returncode == 0, f"--chd-test alias (single .chd) failed:\n{out}\n{res.stderr.decode()}"
        assert sorted(os.listdir(game_dir)) == ["TestGame.chd"], f"Leftover files after single-chd test: {os.listdir(game_dir)}"
        assert _sha256_file(chd_p) == orig_sha
        print("[PASS] --test/--chd-test on single .chd file restores exact .chd and cleans up")

        # 4. Case C: Start from pre-existing .cue/.bin (no .chd) -> non-destructive
        src_dir = os.path.join(td, "GameCueOnly")
        os.makedirs(src_dir)
        cue2, bin2 = _make_synthetic_cue_bin(src_dir, "SourceGame")
        cue2_sha = _sha256_file(cue2)
        bin2_sha = _sha256_file(bin2)
        res = subprocess.run(
            ["bash", CONVERTER_SH, "--test", src_dir, "--test-modes", "sw"],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        out = res.stdout.decode()
        assert res.returncode == 0, f"--test (cue-only) failed:\n{out}\n{res.stderr.decode()}"
        assert "| `sw` |" in out and "| `extract` |" not in out
        assert sorted(os.listdir(src_dir)) == ["SourceGame.bin", "SourceGame.cue"], (
            f"Unexpected files left in {src_dir}: {os.listdir(src_dir)}"
        )
        assert _sha256_file(cue2) == cue2_sha and _sha256_file(bin2) == bin2_sha
        print("[PASS] --test on .cue/.bin folder preserves originals and removes temp .chd")

        # 5. Case D: Invalid mode & symlink rejection
        res = subprocess.run(
            ["bash", CONVERTER_SH, "--test", src_dir, "--test-modes", "bogus_mode"],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        assert res.returncode != 0, "Invalid --test-modes should fail"
        sym_path = os.path.join(td, "sym_target")
        os.symlink(src_dir, sym_path)
        res = subprocess.run(
            ["bash", CONVERTER_SH, "--test", sym_path, "--test-modes", "sw"],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        assert res.returncode != 0, "Symlink target should be rejected"
        print("[PASS] --test rejects invalid --test-modes and symlink targets")


if __name__ == "__main__":
    test_lookup_system_allowlist()
    test_lookup_https_only_and_no_insecure_curl()
    test_lookup_leading_dash_arguments()
    test_shell_scripts_syntax()
    test_chd_test_wrapper()
    print("\nALL PYTHON & SCRIPT SECURITY REGRESSION TESTS PASSED!")
