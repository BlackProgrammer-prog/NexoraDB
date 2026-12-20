"""Terminal adapter for the C++ update controller. No installation logic lives here."""
from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys


def register(subparsers):
    parser = subparsers.add_parser("update", help="Check, stage and manage single-node updates")
    commands = parser.add_subparsers(dest="update_command", required=True)
    for name in ("check", "status", "download", "install", "history", "doctor", "recover"):
        item = commands.add_parser(name)
        item.add_argument("--json", action="store_true", help="Stable machine-readable output")
        item.add_argument("--config", default=os.getenv("NEXORADB_UPDATE_CONFIG", "/etc/nexoradb/updater.json"))
        if name == "check":
            item.add_argument("--source", choices=("github", "pypi"), default="pypi")
            item.add_argument("--prerelease", action="store_true")
            item.add_argument("--offline", action="store_true")
        if name in {"download", "install"}:
            item.add_argument("--version")
            item.add_argument("--id")
        if name == "download":
            item.add_argument("--envelope", type=Path)
            item.add_argument("--artifact")
        if name == "install":
            item.add_argument("--yes", action="store_true")
            item.add_argument("--allow-migrations", action="store_true")
        if name == "recover":
            action = item.add_mutually_exclusive_group(required=True)
            action.add_argument("--inspect", action="store_true")
            action.add_argument("--complete", action="store_true")
            item.add_argument("--id")


def _display(data, machine):
    if machine:
        print(json.dumps(data, sort_keys=True))
    elif isinstance(data, dict):
        for key, value in data.items():
            print(f"{key}: {json.dumps(value, ensure_ascii=False) if isinstance(value, (dict, list)) else value}")
    else:
        print(json.dumps(data, indent=2, ensure_ascii=False))


def run(args):
    executable = Path(os.getenv("NEXORADB_UPDATER_PATH", "/usr/local/bin/nexora-updater"))
    if not executable.is_absolute() or not executable.is_file():
        _display({"error": "C++ updater missing; install the lifecycle CMake component on this host", "exit_code": 20}, args.json)
        return 20
    from nexoradb.maintenance import inventory
    try:
        detected = inventory()
    except Exception as error:
        detected = {"schema": 1, "error": str(error), "python_executable": sys.executable}
    command = [str(executable), "update-" + args.update_command, "--config", str(Path(args.config).absolute()),
               "--inventory", json.dumps(detected)]
    for key in ("version", "id", "source", "artifact", "envelope"):
        value = getattr(args, key, None)
        if value is not None:
            command += ["--" + key, str(value)]
    for key in ("prerelease", "offline", "allow_migrations", "inspect", "complete"):
        if getattr(args, key, False):
            command += ["--" + key.replace("_", "-"), "true"]
    if args.update_command == "install":
        # The preview verifies metadata/compatibility before asking for confirmation.
        try:
            preview = subprocess.run(command + ["--preview", "true"], capture_output=True, text=True, timeout=180)
        except (OSError, subprocess.TimeoutExpired) as error:
            _display({"error": str(error), "exit_code": 27}, args.json)
            return 27
        try:
            data = json.loads(preview.stdout or preview.stderr)
        except ValueError:
            _display({"error": "Updater returned invalid preview", "exit_code": 27}, args.json)
            return 27
        if preview.returncode:
            _display(data, args.json)
            return preview.returncode
        if not args.yes:
            if not sys.stdin.isatty():
                _display({"error": "Explicit confirmation required; review with --json, then use --yes with OS authorization", "target": data}, args.json)
                return 21
            if args.json:
                print(json.dumps(data, sort_keys=True), file=sys.stderr)
                print("Approve this exact installation and restart? [y/N] ", end="", file=sys.stderr)
                answer = input("")
            else:
                _display(data, False)
                answer = input("Approve this exact installation and restart? [y/N] ")
            if answer.strip().lower() != "y":
                _display({"error": "Installation declined"}, args.json)
                return 21
        binding = data.get("approval_binding")
        if not isinstance(binding, str):
            _display({"error": "Exact approval binding missing", "exit_code": 24}, args.json)
            return 24
        command += ["--approval-binding", binding]
    try:
        completed = subprocess.run(command, stdout=subprocess.PIPE,
                                   stderr=None if args.update_command == "download" else subprocess.PIPE,
                                   text=True, timeout=1800)
        try:
            result = json.loads(completed.stdout or completed.stderr)
        except ValueError:
            _display({"error": "Updater returned invalid output", "exit_code": 27}, args.json)
            return 27
        _display(result, args.json)
        return completed.returncode
    except (OSError, subprocess.TimeoutExpired) as error:
        _display({"error": str(error), "exit_code": 27}, args.json)
        return 27
