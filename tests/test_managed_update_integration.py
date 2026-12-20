"""Disposable signed-wheel upgrade with real native storage and private fixture processes.

Public HTTP artifact delivery and SCM are fixture adapters. Environment creation,
pip/uv, native import/CRUD, signed staging, approval, backup, activation and restart
are the actual C++ implementations. No host service or installed user env changes.
"""
import base64
import csv
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time
import zipfile

import pytest

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.getenv("NEXORA_LIFECYCLE_BUILD", ROOT / "build/release"))
TOOLS = BUILD / "tools/nexora-updater"

SERVER = '''
from http.server import HTTPServer, BaseHTTPRequestHandler
import importlib.metadata, json, signal, sys
import nexoradb
db=nexoradb.DocEngine(sys.argv[1])
db.create_collection("integration")
if not db.find_by_id("integration","retained").success:
    assert db.insert_one("integration",'{"_id":"retained","value":42}').success
assert db.migrate_legacy_documents().success
assert db.upgrade_format_manifest().success
stopping=False
def stop(*args):
    global stopping
    stopping=True
signal.signal(signal.SIGTERM,stop)
class Handler(BaseHTTPRequestHandler):
    def log_message(self,*args): pass
    def do_GET(self):
        payload=json.dumps(dict(version=importlib.metadata.version("NexoraDataBase"),
            native_version=nexoradb.build_info()["project_version"],
            formats=json.loads(db.format_versions().data),
            found=db.find_by_id("integration","retained").success)).encode()
        self.send_response(200);self.send_header("Content-Length",str(len(payload)));self.end_headers();self.wfile.write(payload)
server=HTTPServer(("127.0.0.1",int(sys.argv[2])),Handler);server.timeout=.1
try:
    while not stopping:server.handle_request()
finally:
    server.server_close()
    assert db.prepare_shutdown().success
    del db
'''


def wheel(path, version, native):
    package = ROOT / "NexoraDB/src/nexoradb"
    info = f"NexoraDataBase-{version}.dist-info"
    contents = {
        "nexoradb/__init__.py": (package / "__init__.py").read_bytes(),
        "nexoradb/_version.py": f'__version__ = "{version}"\n'.encode(),
        "nexoradb/maintenance.py": (package / "maintenance.py").read_bytes(),
        "nexoradb/fixture_server.py": SERVER.encode(),
        "nexoradb/commands/__init__.py": b"def main(): pass\n",
        "nexoradb/native/nexoradb.cpython-310-x86_64-linux-gnu.so": native.read_bytes(),
        f"{info}/METADATA": f"Metadata-Version: 2.1\nName: NexoraDataBase\nVersion: {version}\nRequires-Python: >=3.10,<3.11\n".encode(),
        f"{info}/WHEEL": b"Wheel-Version: 1.0\nGenerator: isolated-native-update-test\nRoot-Is-Purelib: false\nTag: cp310-cp310-linux_x86_64\n",
    }
    record = io.StringIO()
    writer = csv.writer(record, lineterminator="\n")
    for name, data in contents.items():
        digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
        writer.writerow((name, "sha256=" + digest, len(data)))
    writer.writerow((f"{info}/RECORD", "", ""))
    contents[f"{info}/RECORD"] = record.getvalue().encode()
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, data in contents.items():
            archive.writestr(name, data)


@pytest.mark.parametrize("provider,fault", [("pip", None), ("uv", None), ("pip", "wrong-native"),
    ("pip", "dependency"), ("uv", "corrupt-artifact"), ("pip", "wrong-interpreter"),
    ("pip", "backup"), ("pip", "environment_created"), ("uv", "dependencies_installed"), ("pip", "restore-drill")])
def test_signed_managed_environment_upgrade(tmp_path, provider, fault):
    restore_validation = fault == "restore-drill"
    if restore_validation:
        fault = None
    driver = TOOLS / "nexora-managed-integration"
    release = TOOLS / "nexora-release"
    old_native = BUILD / "core/lifecycle/tests/old-release/nexoradb.cpython-310-x86_64-linux-gnu.so"
    native = BUILD / "nexoradb.cpython-310-x86_64-linux-gnu.so"
    if not all(p.exists() for p in (driver, release, old_native, native)):
        pytest.skip("Build nexora-managed-integration, nexora-release, nexora_old_release_fixture and nexoradb_py")
    uv = shutil.which("uv") or "/home/parham/.local/bin/uv"
    if provider == "uv" and not Path(uv).is_file():
        pytest.skip("uv executable not installed")
    python = str(Path(getattr(sys, "_base_executable", sys.executable)).resolve())
    root = tmp_path / "server"
    for name in ("versions/0.5.2/bin", "state/staging", "graphs", "backups"):
        (root / name).mkdir(parents=True, exist_ok=True)
    marker = dict(schema=1, owner="nexoradb", scope=str(root), provider=provider,
                  service="nexoradb.service", python=python)
    (root / "installation.json").write_text(json.dumps(marker))
    os.symlink("versions/0.5.2", root / "current")
    (root / "versions/0.5.2/bin/nexoradb").write_text("fixture previous launcher\n")
    wheels = tmp_path / "wheels"
    wheels.mkdir()
    old_wheel = wheels / "NexoraDataBase-0.5.2-cp310-cp310-linux_x86_64.whl"
    new_wheel = wheels / "NexoraDataBase-0.5.3-cp310-cp310-linux_x86_64.whl"
    wheel(old_wheel, "0.5.2", old_native)
    wheel(new_wheel, "0.5.3", old_native if fault == "wrong-native" else native)
    venv = root / "versions/0.5.2/venv"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PYTHON", "NEXORADB_NATIVE", "PIP_", "UV_"))}
    env["PIP_CONFIG_FILE"] = "/dev/null"
    if provider == "pip":
        subprocess.run([python, "-I", "-m", "venv", "--copies", str(venv)], check=True, env=env)
        install = [str(venv / "bin/python"), "-I", "-m", "pip", "--isolated", "install"]
    else:
        subprocess.run([uv, "venv", "--python", python, "--no-python-downloads", str(venv)], check=True, env=env)
        install = [uv, "pip", "install", "--python", str(venv / "bin/python")]
    subprocess.run(install + ["--no-index", "--no-deps", str(old_wheel)], check=True, env=env, capture_output=True)
    now = int(time.time())
    trust, secret = tmp_path / "trust.json", tmp_path / "disposable.secret"
    subprocess.run([str(release), "keygen", "--key-id", "disposable-integration", "--secret", str(secret),
                    "--public", str(trust), "--expires-at", str(now + 3600)], check=True, capture_output=True)
    components = dict(manifest=1, min_reader=3, document_keys=1, document_envelope=1,
                      indexes=3, graph_storage=2, graph_wal=2)
    manifest = dict(schema_version=1, version="0.5.3", sequence=1, issued_at=now - 1, expires_at=now + 1800,
                    channel="stable", release_date="2026-11-07", release_type="patch", security_severity="none",
                    advisories=[], changelog="Disposable native wheel upgrade", status="published",
                    operating_systems=["linux"], architectures=["x86_64"], python_versions=["3.10"],
                    upgrade_from=["0.5.2"], intermediate_versions=[], migrations=[], restart_required=True,
                    backup_required=True, rollback_eligible=False, rollout_percent=100, minimum_free_bytes=1024,
                    formats={}, component_formats={k: dict(read=[v], write=v) for k, v in components.items()},
                    python_environment=dict(schema=1, python="3.10", wheels=[]),
                    artifacts=[dict(id="linux-wheel", provider=provider, os="linux", arch="x86_64",
                                    filename=new_wheel.name, url="https://github.com/fixture/" + new_wheel.name,
                                    sha256=hashlib.sha256(new_wheel.read_bytes()).hexdigest(), size=new_wheel.stat().st_size)])
    payload, envelope = tmp_path / "manifest.json", tmp_path / "release.envelope.json"
    if fault == "dependency":
        bad = wheels / "bad_dependency-1.0-py3-none-any.whl"
        bad.write_bytes(b"Invalid authenticated wheel fixture")
        manifest["python_environment"]["wheels"] = [dict(name="bad-dependency", version="1.0", filename=bad.name,
            url="https://github.com/fixture/" + bad.name, size=bad.stat().st_size, sha256=hashlib.sha256(bad.read_bytes()).hexdigest())]
    payload.write_text(json.dumps(manifest))
    subprocess.run([str(release), "sign", "--manifest", str(payload), "--secret", str(secret),
                    "--key-id", "disposable-integration", "--output", str(envelope)], check=True, capture_output=True)
    subprocess.run([str(release), "locks", "--envelope", str(envelope), "--trust", str(trust),
                    "--artifact", "linux-wheel", "--wheelhouse", str(wheels), "--output-dir", str(tmp_path / "verified-locks")], check=True, capture_output=True)
    with socket.socket() as port_socket:
        port_socket.bind(("127.0.0.1", 0))
        port = port_socket.getsockname()[1]
    config = tmp_path / "integration.json"
    if fault == "corrupt-artifact":
        new_wheel.write_bytes(new_wheel.read_bytes() + b"tampered")
    config.write_text(json.dumps(dict(root=str(root), managed=dict(provider=provider,
                                     python=str(Path("/usr/bin/false").resolve()) if fault == "wrong-interpreter" else python,
                                     uv=str(Path(uv).resolve())), envelope=str(envelope), trust=json.loads(trust.read_text()),
                                     port=port, wheelhouse=str(wheels), corrupt_backup=fault == "backup", restore_validation=restore_validation,
                                     failure_checkpoint=fault if fault in {"environment_created", "dependencies_installed"} else "",
                                     recover_previous=fault in {"backup", "environment_created", "dependencies_installed"})))
    result = subprocess.run([str(driver), str(config)], capture_output=True, text=True, timeout=180, env=env)
    if fault:
        assert result.returncode != 0, result.stdout + result.stderr
        assert os.readlink(root / "current") == "versions/0.5.2"
        journal_path = root / "state/journal.json"
        if journal_path.is_file():
            records = list(json.loads(journal_path.read_text())["records"].values())
            assert records[0]["state"] in {"failed", "recovery_required"}
            if fault in {"backup", "environment_created", "dependencies_installed"}:
                assert records[0]["state"] == "failed" and records[0]["recovered"] is True
        return
    assert result.returncode == 0, result.stdout + result.stderr
    report = json.loads(result.stdout.splitlines()[-1])
    assert report == dict(provider=provider, state="completed", version="0.5.3", native_version="0.5.3",
                          backup_verified=True, previous_retained=True)
    assert (root / "versions/0.5.2/venv").is_dir()
    journal = json.loads((root / "state/journal.json").read_text())
    assert list(journal["records"].values())[0]["backup"]["restore_validated"] is restore_validation
