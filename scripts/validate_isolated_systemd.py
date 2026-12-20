#!/usr/bin/env python3
"""Explicitly opt-in fixture validation on a disposable GitHub-hosted VM/container."""
import argparse
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--authorize-disposable-fixture", action="store_true", required=True)
    args = parser.parse_args()
    if os.geteuid() != 0 or Path("/proc/1/comm").read_text().strip() != "systemd":
        parser.error("Requires root inside an explicitly disposable systemd VM/container")
    hosted = os.getenv("GITHUB_ACTIONS") == "true" and os.getenv("RUNNER_ENVIRONMENT") == "github-hosted"
    container = Path("/run/systemd/container").is_file()
    if not hosted and not container:
        parser.error("Only disposable GitHub-hosted VMs or systemd containers are accepted")
    binary = args.binary.resolve(strict=True)
    source = Path(__file__).resolve().parents[1] / "core/platform/service_manager/tests/nexoradb-lifecycle-test.service"
    unit = "nexoradb-lifecycle-test.service"
    target = Path("/etc/systemd/system") / unit
    existing = subprocess.run(["/usr/bin/systemctl", "show", unit, "--property=LoadState", "--value"], capture_output=True, text=True, check=True)
    if existing.stdout.strip() != "not-found" or target.exists() or target.is_symlink():
        parser.error("Fixture already exists; refusing to replace or operate it")
    # Exclusive creation proves this invocation owns the disposable fixture.
    with target.open("x") as output:
        output.write(source.read_text())
    try:
        subprocess.run(["/usr/bin/systemctl", "daemon-reload"], check=True)
        env = dict(os.environ, NEXORA_SYSTEMD_TEST_AUTHORIZED=unit)
        subprocess.run([str(binary)], check=True, timeout=60, env=env)
    finally:
        subprocess.run(["/usr/bin/systemctl", "stop", unit], check=False)
        subprocess.run(["/usr/bin/systemctl", "disable", unit], check=False)
        target.unlink()
        subprocess.run(["/usr/bin/systemctl", "daemon-reload"], check=False)


if __name__ == "__main__":
    main()
