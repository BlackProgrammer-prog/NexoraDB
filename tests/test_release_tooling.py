import hashlib
import json
import os
from pathlib import Path
import subprocess
import time

import pytest

ROOT = Path(__file__).resolve().parents[1]


@pytest.mark.parametrize("current,available", [("1.0.0", True), ("2.0.0", False)])
def test_discovery_availability_uses_native_semver_without_authorizing_install(tmp_path, current, available):
    tool = Path(os.getenv("NEXORA_LIFECYCLE_BUILD", ROOT / "build/release")) / "tools/nexora-updater/nexora-updater"
    if not tool.is_file():
        pytest.skip("Build nexora-updater")
    (tmp_path / "pypi.json").write_text(json.dumps(dict(source="pypi:NexoraDataBase", checked_at=1,
        include_prerelease=False, releases=[dict(version="1.0.0+different", trusted_for_installation=False),
                                          dict(version="1.0.1", trusted_for_installation=False)])))
    result = subprocess.run([str(tool), "discover", "--source", "pypi", "--cache-dir", str(tmp_path),
                             "--offline", "true", "--prerelease", "false", "--current-version", current],
                            capture_output=True, text=True, check=True, timeout=10)
    report = json.loads(result.stdout)
    assert report["update_available"] is available
    assert report["releases"][0]["newer_than_installed"] is False
    assert all(not item["trusted_for_installation"] for item in report["releases"])


def test_offline_signing_hash_generation_and_rejection(tmp_path):
    tool = Path(os.getenv("NEXORA_LIFECYCLE_BUILD", ROOT / "build/release")) / "tools/nexora-updater/nexora-release"
    if not tool.is_file():
        pytest.skip("Build nexora-release")
    now = int(time.time())
    public, secret = tmp_path / "trust.json", tmp_path / "test-only.secret"
    def run(*args, ok=True):
        result = subprocess.run([str(tool), *map(str, args)], text=True, capture_output=True)
        assert (result.returncode == 0) is ok, result.stdout + result.stderr
        return result
    run("keygen", "--secret", secret, "--public", public, "--key-id", "disposable-test", "--expires-at", now + 3600)
    assert secret.stat().st_mode & 0o077 == 0
    ledger = tmp_path / "publisher-sequence.json"
    assert json.loads(run("sequence", "--ledger", ledger).stdout)["sequence"] == 1
    assert json.loads(run("sequence", "--ledger", ledger).stdout)["sequence"] == 2
    artifact = tmp_path / "fixture-server"
    artifact.write_bytes(b"Disposable artifact; never activated")
    manifest = dict(schema_version=1, version="0.5.4", sequence=1, issued_at=now - 1, expires_at=now + 1800,
        channel="stable", release_date="2026-11-07", release_type="patch", security_severity="none", advisories=[],
        changelog="Fixture", status="published", operating_systems=["linux"], architectures=["x86_64"], python_versions=[],
        upgrade_from=["0.5.3"], intermediate_versions=[], migrations=[], restart_required=True, backup_required=True,
        rollback_eligible=False, rollout_percent=100, minimum_free_bytes=1,
        formats={k: dict(read=[1], write=1) for k in ("storage", "wal", "catalog", "index", "protocol")},
        artifacts=[dict(id="fixture", filename=artifact.name, url="https://github.com/fixture/server", os="linux", arch="x86_64", provider="standalone")])
    template, payload, envelope = tmp_path / "template.json", tmp_path / "manifest.json", tmp_path / "envelope.json"
    template.write_text(json.dumps(manifest))
    run("manifest", "--template", template, "--artifact-dir", tmp_path, "--output", payload,
        "--sequence-ledger", ledger)
    generated = json.loads(payload.read_text())
    assert generated["sequence"] == 3
    assert generated["artifacts"][0]["sha256"] == hashlib.sha256(artifact.read_bytes()).hexdigest()
    run("validate", "--manifest", payload)
    run("sign", "--manifest", payload, "--secret", secret, "--key-id", "disposable-test", "--output", envelope)
    run("verify", "--trust", public, "--envelope", envelope)
    signed = json.loads(envelope.read_text())
    signed["signed"] += " "
    envelope.write_text(json.dumps(signed))
    run("verify", "--trust", public, "--envelope", envelope, ok=False)
    os.chmod(secret, 0o644)
    run("sign", "--manifest", payload, "--secret", secret, "--key-id", "disposable-test", "--output", envelope, ok=False)
