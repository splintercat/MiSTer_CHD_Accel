#!/usr/bin/env python3
"""Security regression tests for chd_lookup.py and launcher shell scripts."""

import os
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
LOOKUP_PY = os.path.join(REPO_ROOT, "sw", "scripts", "chd_lookup.py")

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


if __name__ == "__main__":
    test_lookup_system_allowlist()
    test_lookup_https_only_and_no_insecure_curl()
    test_lookup_leading_dash_arguments()
    test_shell_scripts_syntax()
    print("\nALL PYTHON & SCRIPT SECURITY REGRESSION TESTS PASSED!")
