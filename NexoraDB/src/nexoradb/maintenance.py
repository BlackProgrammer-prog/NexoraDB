"""Isolated packaging probes. Never discovers an interpreter or changes an app environment."""
from __future__ import annotations

import argparse
import hashlib
import importlib.metadata as metadata
import json
import os
from pathlib import Path
import platform
import sys
import subprocess
import tempfile


def inventory():
    import nexoradb
    distribution = metadata.distribution("NexoraDataBase")
    prefix = Path(sys.prefix).resolve()
    installer = (distribution.read_text("INSTALLER") or "unknown").strip()
    direct = json.loads(distribution.read_text("direct_url.json") or "{}")
    provider = "uv" if installer == "uv" else "pip" if installer == "pip" else "unknown"
    package = Path(nexoradb.__file__).resolve()
    result = dict(
        schema=1, version=distribution.version, python_executable=str(Path(sys.executable).absolute()),
        base_python=str(Path(getattr(sys, "_base_executable", sys.executable)).resolve()),
        python_version=platform.python_version(), environment_root=str(prefix),
        virtual_environment=sys.prefix != sys.base_prefix, package_location=str(package.parent),
        distribution_location=str(distribution.locate_file("")), installer=installer,
        native_extension=getattr(nexoradb, "__native_module_path__", None),
        provider=provider, scope=str(prefix), owned_by_nexoradb=False,
        application_managed=True, automatic_install=False, requires_elevation=False,
        service_uses_environment=False, editable=bool(direct.get("dir_info", {}).get("editable")),
        container=Path("/.dockerenv").exists() or Path("/run/.containerenv").exists(),
        reason="Application ownership has not been delegated; checks only",
    )
    # Ownership is an explicit file at the versioned root, never inferred from uv/Python.
    if len(prefix.parents) >= 3:
        root = prefix.parents[2]
        marker = root / "installation.json"
        if marker.is_file() and not marker.is_symlink():
            owner = json.loads(marker.read_text())
            bound = (root / "current/venv").resolve() == prefix.resolve()
            expected_python = Path(owner.get("python", "/missing")).resolve()
            # CPython 3.10 --copies can report the copied venv binary as
            # _base_executable. Validate pyvenv.cfg plus the binary bytes against
            # the explicitly delegated interpreter, rather than guessing from PATH.
            copied_base = False
            cfg = prefix / "pyvenv.cfg"
            if cfg.is_file() and expected_python.is_file():
                fields = dict(line.split("=", 1) for line in cfg.read_text().splitlines() if "=" in line)
                home = fields.get("home ", fields.get("home", "")).strip()
                venv_python = prefix / "bin/python"
                copied_base = (
                    Path(home).resolve() == expected_python.parent and venv_python.is_file()
                    and hashlib.sha256(venv_python.read_bytes()).digest() == hashlib.sha256(expected_python.read_bytes()).digest()
                )
            base_matches = str(expected_python) == result["base_python"] or copied_base
            owned = (
                owner.get("schema") == 1 and owner.get("owner") == "nexoradb"
                and owner.get("scope") == str(root) and owner.get("service") == "nexoradb.service"
                and owner.get("provider") in {"pip", "uv"} and bound
                and base_matches
                and package.is_relative_to(prefix.resolve()) and not result["editable"]
            )
            if owned:
                result["base_python"] = str(expected_python)
                result.update(provider=owner["provider"], scope=str(root), owned_by_nexoradb=True,
                              application_managed=False, service_uses_environment=True,
                              requires_elevation=root.stat().st_uid == 0,
                              automatic_install=not result["container"],
                              reason="Dedicated versioned server environment; OS service binding must also be verified")
    if result["container"] and not result["owned_by_nexoradb"]:
        result.update(provider="container", reason="Container deployment belongs to its image/orchestrator")
    if installer in {"deb", "rpm", "apt", "dnf"}:
        result.update(provider="system", automatic_install=False,
                      reason="System package manager owns this distribution")
    elif not result["virtual_environment"] and package.is_relative_to(Path("/usr")):
        for tool, arguments in (("/usr/bin/dpkg-query", ["--search", str(package)]),
                                ("/usr/bin/rpm", ["-qf", str(package)])):
            if Path(tool).is_file():
                try:
                    owner = subprocess.run([tool, *arguments], capture_output=True, text=True, timeout=5)
                    if owner.returncode == 0:
                        result.update(provider="system", automatic_install=False,
                                      system_package=owner.stdout.strip().split(": ", 1)[0],
                                      reason="OS package ownership confirmed; use that package manager")
                        break
                except (OSError, subprocess.TimeoutExpired):
                    pass
    return result


def probe(expected_version):
    import nexoradb
    version = metadata.version("NexoraDataBase")
    build = nexoradb.build_info()
    native = Path(getattr(nexoradb, "__native_module_path__", ""))
    if version != expected_version or build.get("project_version") != expected_version:
        raise RuntimeError("Distribution/native release version mismatch")
    if not native.is_file() or not native.resolve().is_relative_to(Path(sys.prefix).resolve()):
        raise RuntimeError("Native extension is outside the prepared Python environment")
    with tempfile.TemporaryDirectory(prefix="nexora-native-probe-") as directory:
        engine = nexoradb.DocEngine(str(Path(directory) / "database"))
        try:
            for result in (engine.create_collection("probe"),
                           engine.insert_one("probe", '{"_id":"verified","value":1}')):
                if not result.success:
                    raise RuntimeError(result.error_msg)
            found = engine.find_by_id("probe", "verified")
            if not found.success or json.loads(found.data)["value"] != 1:
                raise RuntimeError("Native CRUD probe failed")
        finally:
            closed = engine.prepare_shutdown()
            if not closed.success:
                raise RuntimeError(closed.error_msg)
            del engine
    return dict(schema=1, version=version, native_version=build["project_version"],
                python=platform.python_version(), native_extension=str(native),
                native_import=True, isolated_storage_probe=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("inventory")
    item = sub.add_parser("probe")
    item.add_argument("--expected-version", required=True)
    args = parser.parse_args(argv)
    try:
        result = inventory() if args.command == "inventory" else probe(args.expected_version)
        print(json.dumps(result, sort_keys=True))
    except Exception as error:
        print(json.dumps({"error": str(error)}), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
